// SPDX-License-Identifier: BSD-2-Clause-Patent
// libGunyahVZ — In-process Apple Virtualization.framework (VZ*) translation layer
// backed by Qualcomm SM7675 Gunyah EL2 via UniXNU UkeGunyahService.
#import "GunyahVZ.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../vmm/uke_hv.h"
#include "../vmm/virtio_blk.h"
#include "../vmm/virtio_net.h"
#include "../vmm/virtio_9p.h"
#include "../vmm/virtio_vsock.h"
#include "../vmm/virtio_gpu.h"
#include "../vmm/uke_fdt.h"

#define GVZ_UART_BASE       0x09000000ULL
#define GVZ_UART8250_BASE   0x09001000ULL
#define GVZ_UART8250_SIZE   0x100ULL
#define GVZ_RX_BUF_SZ       4096u
#define GVZ_RX_MASK         (GVZ_RX_BUF_SZ - 1u)

NSErrorDomain const VZErrorDomain = @"VZErrorDomain";

static NSError *gvz_error(VZErrorCode code, NSString *msg) {
    return [NSError errorWithDomain:VZErrorDomain
                               code:code
                           userInfo:@{NSLocalizedDescriptionKey: msg ?: @"GunyahVZ error"}];
}

// ---------------------------------------------------------------------------
// Minimal NS16550A bridge attached to caller's NSFileHandle fds
// (never closes caller-owned file descriptors or mutates O_NONBLOCK).
// ---------------------------------------------------------------------------
typedef struct {
    int      in_fd;
    int      out_fd;
    uint8_t  u8_ier;
    uint8_t  u8_fcr;
    uint8_t  u8_lcr;
    uint8_t  u8_mcr;
    uint8_t  u8_scr;
    uint8_t  u8_dll;
    uint8_t  u8_dlm;
    uint8_t  rx_buf[GVZ_RX_BUF_SZ];
    unsigned rx_head;
    unsigned rx_tail;
    uint64_t tx_bytes;
    uint64_t rx_bytes;
} gvz_uart_t;

static void gvz_uart_poll_rx(gvz_uart_t *u) {
    if (!u || u->in_fd < 0) return;
    struct pollfd pfd = {u->in_fd, POLLIN, 0};
    if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) return;
    uint8_t tmp[128];
    ssize_t n = read(u->in_fd, tmp, sizeof(tmp));
    if (n <= 0) return;
    for (ssize_t i = 0; i < n; ++i) {
        unsigned next = (u->rx_head + 1u) & GVZ_RX_MASK;
        if (next != u->rx_tail) {
            u->rx_buf[u->rx_head] = tmp[i];
            u->rx_head = next;
        }
    }
}

static inline void gvz_uart_emit_tx(gvz_uart_t *u, uint8_t c) {
    if (u->out_fd >= 0) {
        ssize_t w = write(u->out_fd, &c, 1);
        (void)w;
    }
    u->tx_bytes++;
}

static uint64_t gvz_uart8250_read(gvz_uart_t *u, uint64_t off) {
    gvz_uart_poll_rx(u);
    switch (off & 7ULL) {
    case 0:
        if (u->u8_lcr & 0x80u) return u->u8_dll;
        if (u->rx_head != u->rx_tail) {
            uint8_t c = u->rx_buf[u->rx_tail];
            u->rx_tail = (u->rx_tail + 1u) & GVZ_RX_MASK;
            u->rx_bytes++;
            return c;
        }
        return 0;
    case 1: return (u->u8_lcr & 0x80u) ? u->u8_dlm : u->u8_ier;
    case 2: {
        uint8_t fifo = (u->u8_fcr & 1u) ? 0xc0u : 0x00u;
        if (u->rx_head != u->rx_tail && (u->u8_ier & 1u)) return fifo | 0x04u;
        return fifo | 0x01u;
    }
    case 3: return u->u8_lcr;
    case 4: return u->u8_mcr;
    case 5: {
        uint8_t lsr = 0x60u;
        if (u->rx_head != u->rx_tail) lsr |= 0x01u;
        return lsr;
    }
    case 6: return 0xb0u;
    case 7: return u->u8_scr;
    default: return 0;
    }
}

static void gvz_uart8250_write(gvz_uart_t *u, uint64_t off, uint64_t val) {
    uint8_t v = (uint8_t)(val & 0xffu);
    switch (off & 7ULL) {
    case 0:
        if (u->u8_lcr & 0x80u) u->u8_dll = v;
        else gvz_uart_emit_tx(u, v);
        break;
    case 1:
        if (u->u8_lcr & 0x80u) u->u8_dlm = v;
        else u->u8_ier = v;
        break;
    case 2: u->u8_fcr = v; break;
    case 3: u->u8_lcr = v; break;
    case 4: u->u8_mcr = v; break;
    case 7: u->u8_scr = v; break;
    default: break;
    }
}

// ---------------------------------------------------------------------------
// In-process VMM runtime context (pure C, shared across vCPU worker threads)
// ---------------------------------------------------------------------------
typedef struct {
    uke_hv_vm_t            vm;
    int                    vm_created;
    gvz_uart_t             uart;
    uke_virtio_blk_dev_t   blk;
    uke_virtio_net_dev_t   net;
    uke_virtio_9p_dev_t   *p9;
    uke_virtio_vsock_dev_t vsock;
    uke_virtio_gpu_dev_t   gpu;
    pthread_mutex_t        mmio_lock;
    uint32_t               ncpus;
    int                    has_doorbell;
    volatile int           stop_all;
    volatile int           host_stopped;
    pthread_t              vcpu_tids[UKE_GUNYAH_MAX_VCPUS];
    pthread_t              net_tid;
    int                    net_thread_started;
    pthread_t              vsock_tid;
    int                    vsock_thread_started;
    uint32_t               started_vcpus;
    kern_return_t          exit_kr;
    int64_t                exit_hyp_err;
    uint64_t               exit_state;
    uint64_t               bell_irqs;
    uint64_t               bell_errs;
} gvz_runtime_t;

typedef struct {
    gvz_runtime_t *rt;
    uint32_t       vcpu_idx;
} gvz_vcpu_arg_t;

static void gvz_raise_irq(void *ctx) {
    gvz_runtime_t *rt = (gvz_runtime_t *)ctx;
    if (!rt || !rt->has_doorbell) return;
    int64_t herr = 0;
    kern_return_t kr = uke_hv_doorbell_ring(
        &rt->vm, UKE_GUNYAH_BELL_BY_LABEL_BIT | UKE_VIRTIO_BLK_BELL_LABEL, 1ULL, &herr);
    if (kr == KERN_SUCCESS && herr == 0) rt->bell_irqs++;
    else rt->bell_errs++;
}

static void *gvz_net_rx_main(void *arg) {
    gvz_runtime_t *rt = (gvz_runtime_t *)arg;
    while (!rt->stop_all) {
        if (!rt->net.active || rt->net.utun_fd < 0) {
            usleep(20000);
            continue;
        }
        struct pollfd pfd = {rt->net.utun_fd, POLLIN, 0};
        if (poll(&pfd, 1, 20) > 0 && (pfd.revents & POLLIN)) {
            pthread_mutex_lock(&rt->mmio_lock);
            (void)uke_vnet_poll_rx(&rt->net);
            pthread_mutex_unlock(&rt->mmio_lock);
        }
    }
    return NULL;
}

static void *gvz_vsock_rx_main(void *arg) {
    gvz_runtime_t *rt = (gvz_runtime_t *)arg;
    while (!rt->stop_all) {
        if (!rt->vsock.active) {
            usleep(10000);
            continue;
        }
        pthread_mutex_lock(&rt->mmio_lock);
        int n = uke_vsock_poll_rx(&rt->vsock);
        pthread_mutex_unlock(&rt->mmio_lock);
        if (n == 0) usleep(2000);
    }
    return NULL;
}

static void *gvz_vcpu_main(void *arg) {
    gvz_vcpu_arg_t *wa = (gvz_vcpu_arg_t *)arg;
    gvz_runtime_t *rt = wa->rt;
    uint32_t idx = wa->vcpu_idx;
    free(wa);

    uint64_t in_d0 = 0, in_d1 = 0, in_d2 = 0;
    uke_hv_vcpu_exit_t ex = {0};
    kern_return_t kr = KERN_SUCCESS;

    while (!rt->stop_all) {
        if (rt->ncpus > 1u) {
            kr = uke_hv_vcpu_run_ex(&rt->vm, idx, in_d0, in_d1, in_d2, &ex);
        } else {
            kr = uke_hv_vcpu_run(&rt->vm, in_d0, in_d1, in_d2, &ex);
        }
        in_d0 = in_d1 = in_d2 = 0;
        if (kr != KERN_SUCCESS || ex.hyp_err != 0) break;

        if (ex.state == UKE_GUNYAH_VCPU_READY) {
            continue;
        } else if (ex.state == UKE_GUNYAH_VCPU_MMIO_WRITE) {
            uint64_t addr = ex.d0, sz = ex.d1, val = ex.d2;
            pthread_mutex_lock(&rt->mmio_lock);
            if (rt->blk.active && addr >= UKE_VIRTIO_BLK_BASE &&
                addr < UKE_VIRTIO_BLK_BASE + UKE_VIRTIO_BLK_SIZE) {
                uke_vblk_mmio_write(&rt->blk, addr - UKE_VIRTIO_BLK_BASE, sz, val);
            } else if (rt->net.active && addr >= UKE_VIRTIO_NET_BASE &&
                       addr < UKE_VIRTIO_NET_BASE + UKE_VIRTIO_NET_SIZE) {
                uke_vnet_mmio_write(&rt->net, addr - UKE_VIRTIO_NET_BASE, sz, val);
            } else if (rt->p9 && rt->p9->active && addr >= UKE_VIRTIO_9P_BASE &&
                       addr < UKE_VIRTIO_9P_BASE + UKE_VIRTIO_9P_SIZE) {
                uke_v9p_mmio_write(rt->p9, addr - UKE_VIRTIO_9P_BASE, sz, val);
            } else if (rt->vsock.active && addr >= UKE_VIRTIO_VSOCK_BASE &&
                       addr < UKE_VIRTIO_VSOCK_BASE + UKE_VIRTIO_VSOCK_SIZE) {
                uke_vsock_mmio_write(&rt->vsock, addr - UKE_VIRTIO_VSOCK_BASE, sz, val);
            } else if (rt->gpu.active && addr >= UKE_VIRTIO_GPU_BASE &&
                       addr < UKE_VIRTIO_GPU_BASE + UKE_VIRTIO_GPU_SIZE) {
                uke_vgpu_mmio_write(&rt->gpu, addr - UKE_VIRTIO_GPU_BASE, sz, val);
            } else if (addr >= GVZ_UART_BASE && addr < GVZ_UART_BASE + 0x100ULL) {
                gvz_uart8250_write(&rt->uart, (addr - GVZ_UART_BASE) >> 2, val);
            } else if (addr >= GVZ_UART8250_BASE && addr < GVZ_UART8250_BASE + GVZ_UART8250_SIZE) {
                gvz_uart8250_write(&rt->uart, addr - GVZ_UART8250_BASE, val);
            }
            pthread_mutex_unlock(&rt->mmio_lock);
        } else if (ex.state == UKE_GUNYAH_VCPU_MMIO_READ) {
            uint64_t addr = ex.d0, sz = ex.d1, rval = 0;
            pthread_mutex_lock(&rt->mmio_lock);
            if (rt->blk.active && addr >= UKE_VIRTIO_BLK_BASE &&
                addr < UKE_VIRTIO_BLK_BASE + UKE_VIRTIO_BLK_SIZE) {
                rval = uke_vblk_mmio_read(&rt->blk, addr - UKE_VIRTIO_BLK_BASE, sz);
            } else if (rt->net.active && addr >= UKE_VIRTIO_NET_BASE &&
                       addr < UKE_VIRTIO_NET_BASE + UKE_VIRTIO_NET_SIZE) {
                rval = uke_vnet_mmio_read(&rt->net, addr - UKE_VIRTIO_NET_BASE, sz);
            } else if (rt->p9 && rt->p9->active && addr >= UKE_VIRTIO_9P_BASE &&
                       addr < UKE_VIRTIO_9P_BASE + UKE_VIRTIO_9P_SIZE) {
                rval = uke_v9p_mmio_read(rt->p9, addr - UKE_VIRTIO_9P_BASE, sz);
            } else if (rt->vsock.active && addr >= UKE_VIRTIO_VSOCK_BASE &&
                       addr < UKE_VIRTIO_VSOCK_BASE + UKE_VIRTIO_VSOCK_SIZE) {
                rval = uke_vsock_mmio_read(&rt->vsock, addr - UKE_VIRTIO_VSOCK_BASE, sz);
            } else if (rt->gpu.active && addr >= UKE_VIRTIO_GPU_BASE &&
                       addr < UKE_VIRTIO_GPU_BASE + UKE_VIRTIO_GPU_SIZE) {
                rval = uke_vgpu_mmio_read(&rt->gpu, addr - UKE_VIRTIO_GPU_BASE, sz);
            } else if (addr >= GVZ_UART_BASE && addr < GVZ_UART_BASE + 0x100ULL) {
                rval = gvz_uart8250_read(&rt->uart, (addr - GVZ_UART_BASE) >> 2);
            } else if (addr >= GVZ_UART8250_BASE && addr < GVZ_UART8250_BASE + GVZ_UART8250_SIZE) {
                rval = gvz_uart8250_read(&rt->uart, addr - GVZ_UART8250_BASE);
            }
            pthread_mutex_unlock(&rt->mmio_lock);
            in_d0 = rval;
        } else if (ex.state == UKE_GUNYAH_VCPU_SLEEPING || ex.state == UKE_GUNYAH_VCPU_BLOCKED) {
            if (idx == 0) {
                pthread_mutex_lock(&rt->mmio_lock);
                gvz_uart_poll_rx(&rt->uart);
                pthread_mutex_unlock(&rt->mmio_lock);
            }
            usleep(1000);
        } else if (ex.state == UKE_GUNYAH_VCPU_POWERED_OFF) {
            if (idx > 0) {
                // Secondary vCPUs start powered off until CPU0 invokes PSCI CPU_ON
                usleep(2000);
                continue;
            }
            break;
        } else {
            break;
        }
    }

    if (idx == 0) {
        rt->exit_kr = kr;
        rt->exit_hyp_err = ex.hyp_err;
        rt->exit_state = ex.state;
        rt->stop_all = 1;
    }
    return NULL;
}

static void gvz_teardown_runtime(gvz_runtime_t *rt) {
    if (!rt) return;
    rt->stop_all = 1;
    for (uint32_t i = 0; i < rt->started_vcpus; ++i) {
        pthread_join(rt->vcpu_tids[i], NULL);
    }
    rt->started_vcpus = 0;
    if (rt->net_thread_started) {
        pthread_join(rt->net_tid, NULL);
        rt->net_thread_started = 0;
    }
    if (rt->vsock_thread_started) {
        pthread_join(rt->vsock_tid, NULL);
        rt->vsock_thread_started = 0;
    }
    if (rt->blk.active) uke_vblk_close(&rt->blk);
    if (rt->net.active) uke_vnet_close(&rt->net);
    if (rt->vsock.active) uke_vsock_close(&rt->vsock);
    if (rt->gpu.active) uke_vgpu_close(&rt->gpu);
    if (rt->p9) {
        if (rt->p9->active) uke_v9p_close(rt->p9);
        free(rt->p9);
        rt->p9 = NULL;
    }
    if (rt->vm_created) {
        uint64_t mask = 0;
        int64_t last_err = 0;
        (void)uke_hv_vm_destroy(&rt->vm, &mask, &last_err);
        rt->vm_created = 0;
    }
    pthread_mutex_destroy(&rt->mmio_lock);
    free(rt);
}

// ---------------------------------------------------------------------------
// VZMACAddress
// ---------------------------------------------------------------------------
@implementation VZMACAddress {
    struct ether_addr _eth;
}

- (instancetype)initWithEthernetAddress:(struct ether_addr)ethernetAddress {
    self = [super init];
    if (self) {
        _eth = ethernetAddress;
    }
    return self;
}

- (nullable instancetype)initWithString:(NSString *)string {
    unsigned int b[6] = {0};
    if (!string || sscanf(string.UTF8String, "%2x:%2x:%2x:%2x:%2x:%2x",
                          &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return nil;
    }
    struct ether_addr ea;
    for (int i = 0; i < 6; ++i) ea.octet[i] = (u_char)(b[i] & 0xffu);
    return [self initWithEthernetAddress:ea];
}

+ (instancetype)randomLocallyAdministeredAddress {
    struct ether_addr ea = {{0x02, 0x55, 0x4b, 0x45, 0x00, 0x01}};
    uint32_t r = arc4random();
    ea.octet[3] = (u_char)((r >> 16) & 0xffu);
    ea.octet[4] = (u_char)((r >> 8) & 0xffu);
    ea.octet[5] = (u_char)(r & 0xffu);
    return [[self alloc] initWithEthernetAddress:ea];
}

- (struct ether_addr)ethernetAddress { return _eth; }

- (NSString *)string {
    return [NSString stringWithFormat:@"%02x:%02x:%02x:%02x:%02x:%02x",
            _eth.octet[0], _eth.octet[1], _eth.octet[2],
            _eth.octet[3], _eth.octet[4], _eth.octet[5]];
}

- (BOOL)isBroadcastAddress {
    for (int i = 0; i < 6; ++i) if (_eth.octet[i] != 0xffu) return NO;
    return YES;
}
- (BOOL)isMulticastAddress { return (_eth.octet[0] & 0x01u) != 0; }
- (BOOL)isUnicastAddress { return (_eth.octet[0] & 0x01u) == 0; }
- (BOOL)isLocallyAdministeredAddress { return (_eth.octet[0] & 0x02u) != 0; }
- (BOOL)isUniversallyAdministeredAddress { return (_eth.octet[0] & 0x02u) == 0; }

- (id)copyWithZone:(NSZone *)zone {
    return [[[self class] allocWithZone:zone] initWithEthernetAddress:_eth];
}
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-designated-initializers"

// ---------------------------------------------------------------------------
// VZBootLoader & VZLinuxBootLoader
// ---------------------------------------------------------------------------
@interface VZBootLoader ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZBootLoader
- (instancetype)_initInternal { return [super init]; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

@implementation VZLinuxBootLoader
- (instancetype)initWithKernelURL:(NSURL *)kernelURL {
    self = [super _initInternal];
    if (self) {
        _kernelURL = [kernelURL copy];
        _commandLine = @"";
        _initialRamdiskURL = nil;
    }
    return self;
}

- (id)copyWithZone:(NSZone *)zone {
    VZLinuxBootLoader *c = [[[self class] allocWithZone:zone] initWithKernelURL:self.kernelURL];
    c.commandLine = self.commandLine;
    c.initialRamdiskURL = self.initialRamdiskURL;
    return c;
}
@end

// ---------------------------------------------------------------------------
// Storage devices
// ---------------------------------------------------------------------------
@interface VZStorageDeviceAttachment ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZStorageDeviceAttachment
- (instancetype)_initInternal { return [super init]; }
@end

@implementation VZDiskImageStorageDeviceAttachment
- (nullable instancetype)initWithURL:(NSURL *)url
                            readOnly:(BOOL)readOnly
                               error:(NSError **)error {
    return [self initWithURL:url
                    readOnly:readOnly
                 cachingMode:VZDiskImageCachingModeAutomatic
         synchronizationMode:VZDiskImageSynchronizationModeFull
                       error:error];
}

- (nullable instancetype)initWithURL:(NSURL *)url
                            readOnly:(BOOL)readOnly
                         cachingMode:(VZDiskImageCachingMode)cachingMode
                 synchronizationMode:(VZDiskImageSynchronizationMode)synchronizationMode
                               error:(NSError **)error {
    if (!url || !url.isFileURL || ![[NSFileManager defaultManager] fileExistsAtPath:url.path]) {
        if (error) {
            *error = gvz_error(VZErrorInvalidDiskImage,
                               [NSString stringWithFormat:@"Disk image not found: %@", url.path ?: @"(nil)"]);
        }
        return nil;
    }
    self = [super _initInternal];
    if (self) {
        _URL = [url copy];
        _readOnly = readOnly;
        _cachingMode = cachingMode;
        _synchronizationMode = synchronizationMode;
    }
    return self;
}
@end

@interface VZStorageDeviceConfiguration ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZStorageDeviceConfiguration {
@protected
    VZStorageDeviceAttachment *_attachment;
}
- (instancetype)_initInternal { return [super init]; }
- (VZStorageDeviceAttachment *)attachment { return _attachment; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

@implementation VZVirtioBlockDeviceConfiguration
- (instancetype)initWithAttachment:(VZStorageDeviceAttachment *)attachment {
    self = [super _initInternal];
    if (self) {
        _attachment = attachment;
        _blockDeviceIdentifier = @"";
    }
    return self;
}

+ (BOOL)validateBlockDeviceIdentifier:(NSString *)blockDeviceIdentifier error:(NSError **)error {
    if (!blockDeviceIdentifier || blockDeviceIdentifier.length > 20) {
        if (error) *error = gvz_error(VZErrorInvalidVirtualMachineConfiguration, @"Invalid blockDeviceIdentifier");
        return NO;
    }
    return YES;
}

- (id)copyWithZone:(NSZone *)zone {
    VZVirtioBlockDeviceConfiguration *c =
        [[[self class] allocWithZone:zone] initWithAttachment:_attachment];
    c.blockDeviceIdentifier = self.blockDeviceIdentifier;
    return c;
}
@end

// ---------------------------------------------------------------------------
// Network devices
// ---------------------------------------------------------------------------
@interface VZNetworkDeviceAttachment ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZNetworkDeviceAttachment
- (instancetype)_initInternal { return [super init]; }
@end

@implementation VZNATNetworkDeviceAttachment
- (instancetype)init { return [super _initInternal]; }
@end

@interface VZNetworkDeviceConfiguration ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZNetworkDeviceConfiguration
- (instancetype)_initInternal { return [super init]; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

@implementation VZVirtioNetworkDeviceConfiguration
- (instancetype)init {
    self = [super _initInternal];
    if (self) {
        self.MACAddress = [VZMACAddress randomLocallyAdministeredAddress];
        self.attachment = nil;
    }
    return self;
}

- (id)copyWithZone:(NSZone *)zone {
    VZVirtioNetworkDeviceConfiguration *c = [[[self class] allocWithZone:zone] init];
    c.MACAddress = self.MACAddress;
    c.attachment = self.attachment;
    return c;
}
@end

// ---------------------------------------------------------------------------
// Directory sharing (9P2000.L)
// ---------------------------------------------------------------------------
@interface VZDirectoryShare ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZDirectoryShare
- (instancetype)_initInternal { return [super init]; }
@end

@implementation VZSharedDirectory
- (instancetype)initWithURL:(NSURL *)url readOnly:(BOOL)readOnly {
    self = [super init];
    if (self) {
        _URL = [url copy];
        _readOnly = readOnly;
    }
    return self;
}
@end

@implementation VZSingleDirectoryShare
- (instancetype)initWithDirectory:(VZSharedDirectory *)directory {
    self = [super _initInternal];
    if (self) {
        _directory = directory;
    }
    return self;
}
@end

@interface VZDirectorySharingDeviceConfiguration ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZDirectorySharingDeviceConfiguration
- (instancetype)_initInternal { return [super init]; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

@implementation VZVirtioFileSystemDeviceConfiguration
- (instancetype)initWithTag:(NSString *)tag {
    self = [super _initInternal];
    if (self) {
        _tag = [tag copy];
        _share = nil;
    }
    return self;
}

+ (BOOL)validateTag:(NSString *)tag error:(NSError **)error {
    if (!tag || tag.length == 0 || tag.length > 36) {
        if (error) *error = gvz_error(VZErrorInvalidVirtualMachineConfiguration, @"Invalid VirtIO filesystem tag");
        return NO;
    }
    return YES;
}

+ (NSString *)macOSGuestAutomountTag {
    return @"com.apple.virtio-fs.automount";
}

- (id)copyWithZone:(NSZone *)zone {
    VZVirtioFileSystemDeviceConfiguration *c =
        [[[self class] allocWithZone:zone] initWithTag:self.tag];
    c.share = self.share;
    return c;
}
@end

// ---------------------------------------------------------------------------
// Serial console ports
// ---------------------------------------------------------------------------
@interface VZSerialPortAttachment ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZSerialPortAttachment
- (instancetype)_initInternal { return [super init]; }
@end

@implementation VZFileHandleSerialPortAttachment
- (instancetype)initWithFileHandleForReading:(nullable NSFileHandle *)fileHandleForReading
                        fileHandleForWriting:(nullable NSFileHandle *)fileHandleForWriting {
    self = [super _initInternal];
    if (self) {
        _fileHandleForReading = fileHandleForReading;
        _fileHandleForWriting = fileHandleForWriting;
    }
    return self;
}
@end

@interface VZSerialPortConfiguration ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZSerialPortConfiguration
- (instancetype)_initInternal { return [super init]; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

@implementation VZVirtioConsoleDeviceSerialPortConfiguration
- (instancetype)init {
    self = [super _initInternal];
    if (self) {
        self.attachment = nil;
    }
    return self;
}

- (id)copyWithZone:(NSZone *)zone {
    VZVirtioConsoleDeviceSerialPortConfiguration *c = [[[self class] allocWithZone:zone] init];
    c.attachment = self.attachment;
    return c;
}
@end

// ---------------------------------------------------------------------------
// Socket devices (VirtIO-VSOCK)
// ---------------------------------------------------------------------------
@interface VZSocketDeviceConfiguration ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZSocketDeviceConfiguration
- (instancetype)_initInternal { return [super init]; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

@implementation VZVirtioSocketDeviceConfiguration
- (instancetype)init { return [super _initInternal]; }
- (id)copyWithZone:(NSZone *)zone {
    return [[[self class] allocWithZone:zone] init];
}
@end

@interface VZSocketDevice ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZSocketDevice
- (instancetype)_initInternal { return [super init]; }
@end

@interface VZVirtioSocketConnection ()
- (instancetype)_initWithDestinationPort:(uint32_t)dstPort
                              sourcePort:(uint32_t)srcPort
                          fileDescriptor:(int)fd;
@end

@implementation VZVirtioSocketConnection {
    uint32_t _dstPort;
    uint32_t _srcPort;
    int      _fd;
}

- (instancetype)_initWithDestinationPort:(uint32_t)dstPort
                              sourcePort:(uint32_t)srcPort
                          fileDescriptor:(int)fd {
    self = [super init];
    if (self) {
        _dstPort = dstPort;
        _srcPort = srcPort;
        _fd = fd;
    }
    return self;
}

- (void)dealloc {
    [self close];
}

- (uint32_t)destinationPort { return _dstPort; }
- (uint32_t)sourcePort { return _srcPort; }
- (int)fileDescriptor { return _fd; }

- (void)close {
    if (_fd >= 0) {
        close(_fd);
        _fd = -1;
    }
}
@end

@implementation VZVirtioSocketListener
@end

@interface VZVirtioSocketDevice ()
- (instancetype)_initWithQueue:(dispatch_queue_t)queue;
- (void)_attachRuntime:(gvz_runtime_t *)rt;
- (int)_handleGuestConnectToPort:(uint32_t)dstPort fromPort:(uint32_t)srcPort appFd:(int)appFd;
- (void)_handleHostConnectDone:(void *)connectCtx
                       dstPort:(uint32_t)dstPort
                       srcPort:(uint32_t)srcPort
                         appFd:(int)appFd
                           err:(int)err;
@end

@implementation VZVirtioSocketDevice {
    dispatch_queue_t _queue;
    NSMutableDictionary<NSNumber *, VZVirtioSocketListener *> *_listeners;
    gvz_runtime_t *_rt;
}

- (instancetype)_initWithQueue:(dispatch_queue_t)queue {
    self = [super _initInternal];
    if (self) {
        _queue = queue ?: dispatch_get_main_queue();
        _listeners = [NSMutableDictionary dictionary];
        _rt = NULL;
    }
    return self;
}

- (void)_attachRuntime:(gvz_runtime_t *)rt {
    @synchronized (self) {
        _rt = rt;
    }
}

- (void)setSocketListener:(VZVirtioSocketListener *)listener forPort:(uint32_t)port {
    @synchronized (_listeners) {
        if (listener) _listeners[@(port)] = listener;
        else [_listeners removeObjectForKey:@(port)];
    }
}

- (void)removeSocketListenerForPort:(uint32_t)port {
    @synchronized (_listeners) {
        [_listeners removeObjectForKey:@(port)];
    }
}

- (int)_handleGuestConnectToPort:(uint32_t)dstPort fromPort:(uint32_t)srcPort appFd:(int)appFd {
    VZVirtioSocketListener *listener = nil;
    @synchronized (_listeners) {
        listener = _listeners[@(dstPort)];
    }
    if (!listener) return -1;

    VZVirtioSocketConnection *conn =
        [[VZVirtioSocketConnection alloc] _initWithDestinationPort:dstPort
                                                        sourcePort:srcPort
                                                    fileDescriptor:appFd];
    dispatch_async(_queue, ^{
        id<VZVirtioSocketListenerDelegate> del = listener.delegate;
        BOOL accepted = NO;
        if ([del respondsToSelector:@selector(listener:shouldAcceptNewConnection:fromSocketDevice:)]) {
            accepted = [del listener:listener shouldAcceptNewConnection:conn fromSocketDevice:self];
        }
        if (!accepted) {
            [conn close];
        }
    });
    return 0;
}

- (void)_handleHostConnectDone:(void *)connectCtx
                       dstPort:(uint32_t)dstPort
                       srcPort:(uint32_t)srcPort
                         appFd:(int)appFd
                           err:(int)err {
    void (^cb)(VZVirtioSocketConnection *, NSError *) =
        (__bridge_transfer void (^)(VZVirtioSocketConnection *, NSError *))connectCtx;
    if (!cb) {
        if (appFd >= 0) close(appFd);
        return;
    }
    if (err == 0 && appFd >= 0) {
        VZVirtioSocketConnection *conn =
            [[VZVirtioSocketConnection alloc] _initWithDestinationPort:dstPort
                                                            sourcePort:srcPort
                                                        fileDescriptor:appFd];
        dispatch_async(_queue, ^{ cb(conn, nil); });
    } else {
        if (appFd >= 0) close(appFd);
        NSError *e = gvz_error(VZErrorInternal,
                               [NSString stringWithFormat:@"vsock connect to port %u failed (errno=%d)",
                                dstPort, err]);
        dispatch_async(_queue, ^{ cb(nil, e); });
    }
}

- (void)connectToPort:(uint32_t)port
    completionHandler:(void (^)(VZVirtioSocketConnection *_Nullable connection,
                                NSError *_Nullable error))completionHandler {
    gvz_runtime_t *rt = NULL;
    @synchronized (self) { rt = _rt; }
    if (!rt || !rt->vsock.active) {
        NSError *e = gvz_error(VZErrorInvalidVirtualMachineState, @"VirtIO socket device not running");
        dispatch_async(_queue, ^{ if (completionHandler) completionHandler(nil, e); });
        return;
    }
    void *ctx = completionHandler ? (__bridge_retained void *)[completionHandler copy] : NULL;
    uint32_t sport = 0;
    pthread_mutex_lock(&rt->mmio_lock);
    int rc = uke_vsock_connect(&rt->vsock, port, ctx, &sport);
    pthread_mutex_unlock(&rt->mmio_lock);
    if (rc != 0) {
        if (ctx) {
            id dropped = (__bridge_transfer id)ctx;
            (void)dropped;
        }
        NSError *e = gvz_error(VZErrorInternal, @"vsock connect failed (queue not ready or full)");
        dispatch_async(_queue, ^{ if (completionHandler) completionHandler(nil, e); });
    }
}
@end

static int gvz_vsock_accept_trampoline(void *ctx, uint32_t dst_port, uint32_t src_port, int app_fd) {
    VZVirtioSocketDevice *dev = (__bridge VZVirtioSocketDevice *)ctx;
    return dev ? [dev _handleGuestConnectToPort:dst_port fromPort:src_port appFd:app_fd] : -1;
}

static void gvz_vsock_connect_trampoline(void *ctx, void *connect_ctx, uint32_t dst_port,
                                         uint32_t src_port, int app_fd, int err) {
    VZVirtioSocketDevice *dev = (__bridge VZVirtioSocketDevice *)ctx;
    if (dev) {
        [dev _handleHostConnectDone:connect_ctx dstPort:dst_port srcPort:src_port appFd:app_fd err:err];
    } else if (app_fd >= 0) {
        close(app_fd);
    }
}

// ---------------------------------------------------------------------------
// Graphics devices (VirtIO-GPU 2D)
// ---------------------------------------------------------------------------
@interface VZGraphicsDisplayConfiguration ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZGraphicsDisplayConfiguration
- (instancetype)_initInternal { return [super init]; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

@implementation VZVirtioGraphicsScanoutConfiguration
- (instancetype)initWithWidthInPixels:(NSInteger)widthInPixels
                       heightInPixels:(NSInteger)heightInPixels {
    self = [super _initInternal];
    if (self) {
        _widthInPixels = widthInPixels;
        _heightInPixels = heightInPixels;
    }
    return self;
}

- (id)copyWithZone:(NSZone *)zone {
    return [[[self class] allocWithZone:zone] initWithWidthInPixels:self.widthInPixels
                                                     heightInPixels:self.heightInPixels];
}
@end

@interface VZGraphicsDeviceConfiguration ()
- (instancetype)_initInternal NS_DESIGNATED_INITIALIZER;
@end
@implementation VZGraphicsDeviceConfiguration
- (instancetype)_initInternal { return [super init]; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

@implementation VZVirtioGraphicsDeviceConfiguration
- (instancetype)init {
    self = [super _initInternal];
    if (self) {
        _scanouts = @[];
    }
    return self;
}

- (id)copyWithZone:(NSZone *)zone {
    VZVirtioGraphicsDeviceConfiguration *c = [[[self class] allocWithZone:zone] init];
    c.scanouts = [[NSArray alloc] initWithArray:self.scanouts copyItems:YES];
    return c;
}
@end

static void gvz_gpu_flush_trampoline(void *ctx, const uint8_t *pixels,
                                     uint32_t width, uint32_t height, uint32_t format,
                                     uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    VZVirtualMachine *vm = (__bridge VZVirtualMachine *)ctx;
    VZGunyahDisplayFlushHandler handler = vm ? vm.gunyahDisplayFlushHandler : nil;
    if (handler) {
        handler(pixels, width, height, format, x, y, w, h);
    }
}

#pragma clang diagnostic pop

// ---------------------------------------------------------------------------
// VZVirtualMachineConfiguration
// ---------------------------------------------------------------------------
static uint64_t gvz_query_max_ram_bytes(void) {
    io_connect_t conn = IO_OBJECT_NULL;
    if (uke_hv_open(&conn) != KERN_SUCCESS) return UKE_GUNYAH_MAX_RAM_SIZE;
    uke_hv_caps_t caps = {0};
    kern_return_t kr = uke_hv_get_caps(conn, &caps);
    IOServiceClose(conn);
    if (kr == KERN_SUCCESS && caps.max_ram >= UKE_GUNYAH_DEFAULT_RAM_SIZE) {
        return caps.max_ram;
    }
    return UKE_GUNYAH_MAX_RAM_SIZE;
}

@implementation VZVirtualMachineConfiguration

- (instancetype)init {
    self = [super init];
    if (self) {
        _bootLoader = nil;
        _memorySize = 0;
        _CPUCount = 0;
        _directorySharingDevices = @[];
        _graphicsDevices = @[];
        _networkDevices = @[];
        _serialPorts = @[];
        _socketDevices = @[];
        _storageDevices = @[];
    }
    return self;
}

- (id)copyWithZone:(NSZone *)zone {
    VZVirtualMachineConfiguration *c = [[[self class] allocWithZone:zone] init];
    c.bootLoader = [self.bootLoader copy];
    c.memorySize = self.memorySize;
    c.CPUCount = self.CPUCount;
    c.directorySharingDevices = [[NSArray alloc] initWithArray:self.directorySharingDevices copyItems:YES];
    c.graphicsDevices = [[NSArray alloc] initWithArray:self.graphicsDevices copyItems:YES];
    c.networkDevices = [[NSArray alloc] initWithArray:self.networkDevices copyItems:YES];
    c.serialPorts = [[NSArray alloc] initWithArray:self.serialPorts copyItems:YES];
    c.socketDevices = [[NSArray alloc] initWithArray:self.socketDevices copyItems:YES];
    c.storageDevices = [[NSArray alloc] initWithArray:self.storageDevices copyItems:YES];
    return c;
}

+ (uint64_t)minimumAllowedMemorySize { return UKE_GUNYAH_DEFAULT_RAM_SIZE; }
+ (uint64_t)maximumAllowedMemorySize { return gvz_query_max_ram_bytes(); }
+ (NSUInteger)minimumAllowedCPUCount { return 1; }
+ (NSUInteger)maximumAllowedCPUCount { return UKE_GUNYAH_MAX_VCPUS; }

- (BOOL)validateWithError:(NSError **)error {
    if (self.CPUCount < [VZVirtualMachineConfiguration minimumAllowedCPUCount] ||
        self.CPUCount > [VZVirtualMachineConfiguration maximumAllowedCPUCount]) {
        if (error) {
            *error = gvz_error(VZErrorInvalidVirtualMachineConfiguration,
                               [NSString stringWithFormat:@"CPUCount %lu outside 1..%lu",
                                (unsigned long)self.CPUCount, (unsigned long)UKE_GUNYAH_MAX_VCPUS]);
        }
        return NO;
    }
    uint64_t maxRam = [VZVirtualMachineConfiguration maximumAllowedMemorySize];
    if (self.memorySize < UKE_GUNYAH_DEFAULT_RAM_SIZE || self.memorySize > maxRam ||
        (self.memorySize & ((1ULL << 20) - 1ULL)) != 0) {
        if (error) {
            *error = gvz_error(VZErrorInvalidVirtualMachineConfiguration,
                               [NSString stringWithFormat:@"memorySize %llu must be 1 MiB-aligned in 2 MiB..%llu MiB",
                                (unsigned long long)self.memorySize, (unsigned long long)(maxRam >> 20)]);
        }
        return NO;
    }
    if (![self.bootLoader isKindOfClass:[VZLinuxBootLoader class]]) {
        if (error) {
            *error = gvz_error(VZErrorNotSupported,
                               @"GunyahVZ currently supports VZLinuxBootLoader only");
        }
        return NO;
    }
    VZLinuxBootLoader *lbl = (VZLinuxBootLoader *)self.bootLoader;
    const char *envKernel = getenv("GUNYAH_VZ_KERNEL");
    NSString *kpath = (envKernel && envKernel[0]) ? @(envKernel) : lbl.kernelURL.path;
    if (!kpath || ![[NSFileManager defaultManager] isReadableFileAtPath:kpath]) {
        if (error) {
            *error = gvz_error(VZErrorInvalidVirtualMachineConfiguration,
                               [NSString stringWithFormat:@"Kernel image not readable: %@", kpath ?: @"(nil)"]);
        }
        return NO;
    }
    if (lbl.initialRamdiskURL &&
        ![[NSFileManager defaultManager] isReadableFileAtPath:lbl.initialRamdiskURL.path]) {
        if (error) {
            *error = gvz_error(VZErrorInvalidVirtualMachineConfiguration,
                               [NSString stringWithFormat:@"Initrd not readable: %@", lbl.initialRamdiskURL.path]);
        }
        return NO;
    }
    if (self.storageDevices.count > 1 || self.networkDevices.count > 1 ||
        self.directorySharingDevices.count > 1 || self.socketDevices.count > 1 ||
        self.graphicsDevices.count > 1) {
        if (error) {
            *error = gvz_error(VZErrorNotSupported,
                               @"GunyahVZ v1 supports up to 1 virtio-blk, 1 virtio-net, 1 virtio-9p, 1 virtio-vsock, and 1 virtio-gpu");
        }
        return NO;
    }
    return YES;
}
@end

// ---------------------------------------------------------------------------
// VZVirtualMachine
// ---------------------------------------------------------------------------
@implementation VZVirtualMachine {
    VZVirtualMachineConfiguration *_config;
    VZVirtualMachineState          _state;
    gvz_runtime_t                 *_rt;
    dispatch_queue_t               _monitorQueue;
    NSArray<VZSocketDevice *>     *_socketDevices;
}

+ (BOOL)isSupported {
    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching(UKE_GUNYAH_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL) return NO;
    IOObjectRelease(svc);
    return YES;
}

- (instancetype)initWithConfiguration:(VZVirtualMachineConfiguration *)configuration {
    return [self initWithConfiguration:configuration queue:dispatch_get_main_queue()];
}

- (instancetype)initWithConfiguration:(VZVirtualMachineConfiguration *)configuration
                                queue:(dispatch_queue_t)queue {
    self = [super init];
    if (self) {
        _config = [configuration copy];
        _queue = queue ?: dispatch_get_main_queue();
        _monitorQueue = dispatch_queue_create("org.unixnu.gunyah.vz.monitor", DISPATCH_QUEUE_SERIAL);
        _state = VZVirtualMachineStateStopped;
        _rt = NULL;
        NSMutableArray<VZSocketDevice *> *sdevs = [NSMutableArray array];
        for (VZSocketDeviceConfiguration *sc in _config.socketDevices) {
            if ([sc isKindOfClass:[VZVirtioSocketDeviceConfiguration class]]) {
                [sdevs addObject:[[VZVirtioSocketDevice alloc] _initWithQueue:_queue]];
            }
        }
        _socketDevices = [sdevs copy];
    }
    return self;
}

- (NSArray<VZSocketDevice *> *)socketDevices { return _socketDevices; }

- (void)dealloc {
    if (_rt) {
        gvz_teardown_runtime(_rt);
        _rt = NULL;
    }
}

- (VZVirtualMachineState)state { return _state; }

- (void)_setState:(VZVirtualMachineState)newState {
    if (_state == newState) return;
    [self willChangeValueForKey:@"state"];
    [self willChangeValueForKey:@"canStart"];
    [self willChangeValueForKey:@"canStop"];
    [self willChangeValueForKey:@"canRequestStop"];
    _state = newState;
    [self didChangeValueForKey:@"state"];
    [self didChangeValueForKey:@"canStart"];
    [self didChangeValueForKey:@"canStop"];
    [self didChangeValueForKey:@"canRequestStop"];
}

- (void)_setRuntime:(gvz_runtime_t *)rt { _rt = rt; }
- (gvz_runtime_t *)_runtime { return _rt; }

- (BOOL)canStart { return _state == VZVirtualMachineStateStopped; }
- (BOOL)canStop { return _state == VZVirtualMachineStateRunning || _state == VZVirtualMachineStateStarting; }
- (BOOL)canPause { return NO; }
- (BOOL)canResume { return NO; }
- (BOOL)canRequestStop { return _state == VZVirtualMachineStateRunning; }

- (void)startWithCompletionHandler:(void (^)(NSError *_Nullable errorOrNil))completionHandler {
    dispatch_queue_t cbQueue = _queue;
    if (_state != VZVirtualMachineStateStopped) {
        NSError *err = gvz_error(VZErrorInvalidVirtualMachineStateTransition, @"VM is not stopped");
        dispatch_async(cbQueue, ^{ if (completionHandler) completionHandler(err); });
        return;
    }

    NSError *valErr = nil;
    if (![_config validateWithError:&valErr]) {
        dispatch_async(cbQueue, ^{ if (completionHandler) completionHandler(valErr); });
        return;
    }

    [self _setState:VZVirtualMachineStateStarting];

    VZVirtualMachineConfiguration *cfg = [_config copy];
    __weak VZVirtualMachine *weakSelf = self;

    void (^fail)(NSError *) = ^(NSError *e) {
        dispatch_async(cbQueue, ^{
            VZVirtualMachine *s = weakSelf;
            if (s) [s _setState:VZVirtualMachineStateError];
            if (completionHandler) completionHandler(e);
        });
    };

    dispatch_async(_monitorQueue, ^{
        VZLinuxBootLoader *lbl = (VZLinuxBootLoader *)cfg.bootLoader;
        const char *envKernel = getenv("GUNYAH_VZ_KERNEL");
        NSString *kernelPath = (envKernel && envKernel[0]) ? @(envKernel) : lbl.kernelURL.path;

        NSData *kernelData = [NSData dataWithContentsOfFile:kernelPath];
        if (!kernelData || kernelData.length == 0) {
            fail(gvz_error(VZErrorInternal, @"Failed to read Linux kernel Image"));
            return;
        }

        NSData *initrdData = nil;
        if (lbl.initialRamdiskURL) {
            initrdData = [NSData dataWithContentsOfFile:lbl.initialRamdiskURL.path];
        }

        NSString *diskPath = nil;
        if (cfg.storageDevices.count > 0) {
            VZStorageDeviceConfiguration *sc = cfg.storageDevices[0];
            if ([sc.attachment isKindOfClass:[VZDiskImageStorageDeviceAttachment class]]) {
                diskPath = ((VZDiskImageStorageDeviceAttachment *)sc.attachment).URL.path;
            }
        }
        int enableNet = 0;
        if (cfg.networkDevices.count > 0 &&
            [cfg.networkDevices[0].attachment isKindOfClass:[VZNATNetworkDeviceAttachment class]]) {
            enableNet = 1;
        }
        NSString *sharePath = nil;
        NSString *shareTag = @"hostshare";
        if (cfg.directorySharingDevices.count > 0) {
            VZDirectorySharingDeviceConfiguration *dc = cfg.directorySharingDevices[0];
            if ([dc isKindOfClass:[VZVirtioFileSystemDeviceConfiguration class]]) {
                VZVirtioFileSystemDeviceConfiguration *fsc = (VZVirtioFileSystemDeviceConfiguration *)dc;
                if (fsc.tag.length > 0) shareTag = fsc.tag;
                if ([fsc.share isKindOfClass:[VZSingleDirectoryShare class]]) {
                    sharePath = ((VZSingleDirectoryShare *)fsc.share).directory.URL.path;
                }
            }
        }

        int serialInFd = -1, serialOutFd = -1;
        if (cfg.serialPorts.count > 0 &&
            [cfg.serialPorts[0].attachment isKindOfClass:[VZFileHandleSerialPortAttachment class]]) {
            VZFileHandleSerialPortAttachment *att =
                (VZFileHandleSerialPortAttachment *)cfg.serialPorts[0].attachment;
            if (att.fileHandleForReading) serialInFd = att.fileHandleForReading.fileDescriptor;
            if (att.fileHandleForWriting) serialOutFd = att.fileHandleForWriting.fileDescriptor;
        }

        NSMutableString *cmdline = [NSMutableString stringWithString:(lbl.commandLine ?: @"")];
        if (![cmdline containsString:@"console=ttyS0"]) {
            if (cmdline.length > 0) [cmdline appendString:@" "];
            [cmdline appendString:@"earlycon=uart8250,mmio32,0x09000000 console=ttyS0,115200n8"];
        }
        const char *envAppend = getenv("GUNYAH_VZ_CMDLINE_APPEND");
        if (envAppend && envAppend[0]) {
            [cmdline appendFormat:@" %s", envAppend];
        }

        gvz_runtime_t *rt = (gvz_runtime_t *)calloc(1, sizeof(gvz_runtime_t));
        if (!rt) {
            fail(gvz_error(VZErrorInternal, @"Out of memory allocating GunyahVZ runtime"));
            return;
        }
        pthread_mutex_init(&rt->mmio_lock, NULL);
        rt->uart.in_fd = serialInFd;
        rt->uart.out_fd = serialOutFd;
        rt->ncpus = (uint32_t)cfg.CPUCount;

        int hasDisk = (diskPath.length > 0) ? 1 : 0;
        int has9p = (sharePath.length > 0) ? 1 : 0;
        int hasVsock = (cfg.socketDevices.count > 0) ? 1 : 0;
        int hasGpu = (cfg.graphicsDevices.count > 0) ? 1 : 0;
        uint32_t gpuWidth = 800u, gpuHeight = 600u;
        if (hasGpu && [cfg.graphicsDevices[0] isKindOfClass:[VZVirtioGraphicsDeviceConfiguration class]]) {
            VZVirtioGraphicsDeviceConfiguration *gc =
                (VZVirtioGraphicsDeviceConfiguration *)cfg.graphicsDevices[0];
            if (gc.scanouts.count > 0) {
                if (gc.scanouts[0].widthInPixels >= 320) gpuWidth = (uint32_t)gc.scanouts[0].widthInPixels;
                if (gc.scanouts[0].heightInPixels >= 240) gpuHeight = (uint32_t)gc.scanouts[0].heightInPixels;
            }
        }
        kern_return_t kr = kIOReturnNoMemory;
        if (hasDisk || enableNet || has9p || hasVsock || hasGpu) {
            static const uint64_t kShmLadder[5] = {
                8ULL * 1024ULL * 1024ULL,
                4ULL * 1024ULL * 1024ULL,
                2ULL * 1024ULL * 1024ULL,
                1ULL * 1024ULL * 1024ULL,
                256ULL * 1024ULL
            };
            unsigned startIdx = hasGpu ? 0u : 1u;
            for (unsigned si = startIdx; si < 5u; ++si) {
                kr = uke_hv_vm_create(&rt->vm, cfg.memorySize, kShmLadder[si],
                                      UKE_GUNYAH_DEFAULT_IPA_BASE);
                if (kr == KERN_SUCCESS) break;
            }
        } else {
            kr = uke_hv_vm_create(&rt->vm, cfg.memorySize, UKE_GUNYAH_DEFAULT_SHM_SIZE,
                                  UKE_GUNYAH_DEFAULT_IPA_BASE);
        }
        if (kr != KERN_SUCCESS) {
            gvz_teardown_runtime(rt);
            fail(gvz_error(VZErrorInternal,
                           [NSString stringWithFormat:@"UkeGunyah CREATE_VM failed: 0x%x", kr]));
            return;
        }
        rt->vm_created = 1;

        kr = uke_hv_vm_map_shm(&rt->vm);
        if (kr != KERN_SUCCESS) {
            gvz_teardown_runtime(rt);
            fail(gvz_error(VZErrorInternal,
                           [NSString stringWithFormat:@"map_shm failed: 0x%x", kr]));
            return;
        }
        if (hasDisk) {
            (void)uke_hv_vm_map_ram(&rt->vm);
        }

        kr = uke_hv_vm_load(&rt->vm, 0, kernelData.bytes, kernelData.length);
        if (kr != KERN_SUCCESS) {
            gvz_teardown_runtime(rt);
            fail(gvz_error(VZErrorInternal,
                           [NSString stringWithFormat:@"load kernel failed: 0x%x", kr]));
            return;
        }

        uint64_t dtb_off = rt->vm.ram_size - 0x100000ULL;
        uint64_t initrd_start = 0, initrd_end = 0;
        if (initrdData && initrdData.length > 0) {
            uint64_t rd_aligned = ((uint64_t)initrdData.length + 0xfffffULL) & ~0xfffffULL;
            if (dtb_off < rd_aligned + (uint64_t)kernelData.length) {
                gvz_teardown_runtime(rt);
                fail(gvz_error(VZErrorInvalidVirtualMachineConfiguration,
                               @"RAM too small for kernel + initrd"));
                return;
            }
            uint64_t rd_off = (dtb_off - rd_aligned) & ~0xfffULL;
            kr = uke_hv_vm_load(&rt->vm, rd_off, initrdData.bytes, initrdData.length);
            if (kr != KERN_SUCCESS) {
                gvz_teardown_runtime(rt);
                fail(gvz_error(VZErrorInternal,
                               [NSString stringWithFormat:@"load initrd failed: 0x%x", kr]));
                return;
            }
            initrd_start = rt->vm.ipa_base + rd_off;
            initrd_end = initrd_start + initrdData.length;
        }

        uint8_t fdt[0x10000];
        size_t fdt_len = uke_build_linux_fdt(fdt, sizeof(fdt),
                                             rt->vm.ipa_base, rt->vm.ram_size,
                                             rt->vm.shm_ipa, rt->vm.shm_size,
                                             initrd_start, initrd_end, GVZ_UART_BASE,
                                             cmdline.UTF8String, rt->ncpus,
                                             hasDisk, enableNet, has9p, hasVsock, hasGpu);
        kr = uke_hv_vm_load(&rt->vm, dtb_off, fdt, fdt_len);
        if (kr != KERN_SUCCESS) {
            gvz_teardown_runtime(rt);
            fail(gvz_error(VZErrorInternal,
                           [NSString stringWithFormat:@"load FDT failed: 0x%x", kr]));
            return;
        }

        uint64_t err_stage = 0;
        kr = uke_hv_vm_start(&rt->vm, dtb_off, fdt_len, 0, &err_stage);
        if (kr != KERN_SUCCESS) {
            gvz_teardown_runtime(rt);
            fail(gvz_error(VZErrorInternal,
                           [NSString stringWithFormat:@"START_VM failed: kr=0x%x stage=%llu err=%lld",
                            kr, (unsigned long long)(err_stage >> 16),
                            (long long)(int16_t)(err_stage & 0xffffu)]));
            return;
        }

        uke_hv_vm_resources_t vmres = {0};
        if (uke_hv_get_vm_resources(&rt->vm, &vmres) == KERN_SUCCESS) {
            if (vmres.vcpu_count >= 1u && vmres.vcpu_count < rt->ncpus) {
                rt->ncpus = (uint32_t)vmres.vcpu_count;
            }
            rt->has_doorbell = (vmres.doorbell_tx_count > 0) ? 1 : 0;
        }

        void *dma_va = rt->vm.ram_va ? rt->vm.ram_va : rt->vm.shm_va;
        uint64_t dma_ipa = rt->vm.ram_va ? rt->vm.ipa_base : rt->vm.shm_ipa;
        uint64_t dma_size = rt->vm.ram_va ? rt->vm.ram_size : rt->vm.shm_size;

        if (hasDisk) {
            if (uke_vblk_init(&rt->blk, diskPath.UTF8String, dma_va, dma_ipa, dma_size,
                              gvz_raise_irq, rt) != 0) {
                gvz_teardown_runtime(rt);
                fail(gvz_error(VZErrorInvalidDiskImage, @"Failed to open disk image"));
                return;
            }
        }
        if (enableNet) {
            if (uke_vnet_init(&rt->net, dma_va, dma_ipa, dma_size, gvz_raise_irq, rt) == 0) {
                if (pthread_create(&rt->net_tid, NULL, gvz_net_rx_main, rt) == 0) {
                    rt->net_thread_started = 1;
                }
            }
        }
        if (has9p) {
            rt->p9 = (uke_virtio_9p_dev_t *)calloc(1, sizeof(*rt->p9));
            if (rt->p9 && uke_v9p_init(rt->p9, sharePath.UTF8String, shareTag.UTF8String,
                                       dma_va, dma_ipa, dma_size, gvz_raise_irq, rt) != 0) {
                free(rt->p9);
                rt->p9 = NULL;
            }
        }
        VZVirtioSocketDevice *vsockDev = nil;
        if (hasVsock) {
            VZVirtualMachine *sTmp = weakSelf;
            if (sTmp && sTmp.socketDevices.count > 0 &&
                [sTmp.socketDevices[0] isKindOfClass:[VZVirtioSocketDevice class]]) {
                vsockDev = (VZVirtioSocketDevice *)sTmp.socketDevices[0];
            }
            if (uke_vsock_init(&rt->vsock, dma_va, dma_ipa, dma_size, gvz_raise_irq, rt) == 0) {
                rt->vsock.on_accept = gvz_vsock_accept_trampoline;
                rt->vsock.accept_ctx = (__bridge void *)vsockDev;
                rt->vsock.on_connect = gvz_vsock_connect_trampoline;
                rt->vsock.connect_cb_ctx = (__bridge void *)vsockDev;
                [vsockDev _attachRuntime:rt];
                if (pthread_create(&rt->vsock_tid, NULL, gvz_vsock_rx_main, rt) == 0) {
                    rt->vsock_thread_started = 1;
                }
            }
        }

        if (hasGpu) {
            if (uke_vgpu_init(&rt->gpu, gpuWidth, gpuHeight,
                              dma_va, dma_ipa, dma_size, gvz_raise_irq, rt) == 0) {
                VZVirtualMachine *sTmp = weakSelf;
                rt->gpu.on_flush = gvz_gpu_flush_trampoline;
                rt->gpu.flush_ctx = (__bridge void *)sTmp;
            }
        }

        for (uint32_t i = 0; i < rt->ncpus; ++i) {
            gvz_vcpu_arg_t *wa = (gvz_vcpu_arg_t *)calloc(1, sizeof(*wa));
            wa->rt = rt;
            wa->vcpu_idx = i;
            if (pthread_create(&rt->vcpu_tids[i], NULL, gvz_vcpu_main, wa) == 0) {
                rt->started_vcpus++;
            } else {
                free(wa);
                break;
            }
        }

        VZVirtualMachine *sRef = weakSelf;
        if (sRef) [sRef _setRuntime:rt];
        dispatch_async(cbQueue, ^{
            VZVirtualMachine *s = weakSelf;
            if (s) [s _setState:VZVirtualMachineStateRunning];
            if (completionHandler) completionHandler(nil);
        });

        // Wait for vCPU 0 to exit (PSCI SYSTEM_OFF, host stop, or error)
        if (rt->started_vcpus > 0) {
            pthread_join(rt->vcpu_tids[0], NULL);
            rt->stop_all = 1;
            for (uint32_t i = 1; i < rt->started_vcpus; ++i) {
                pthread_join(rt->vcpu_tids[i], NULL);
            }
            rt->started_vcpus = 0;
        }

        kern_return_t exitKr = rt->exit_kr;
        int64_t exitHerr = rt->exit_hyp_err;
        uint64_t exitState = rt->exit_state;
        int wasHostStopped = rt->host_stopped;

        sRef = weakSelf;
        if (sRef && [sRef _runtime] == rt) [sRef _setRuntime:NULL];
        if (vsockDev) [vsockDev _attachRuntime:NULL];
        gvz_teardown_runtime(rt);

        dispatch_async(cbQueue, ^{
            VZVirtualMachine *s = weakSelf;
            if (!s) return;
            id<VZVirtualMachineDelegate> del = s.delegate;
            if (wasHostStopped || (exitKr == KERN_SUCCESS && exitHerr == 0 &&
                                   exitState == UKE_GUNYAH_VCPU_POWERED_OFF)) {
                [s _setState:VZVirtualMachineStateStopped];
                if (!wasHostStopped &&
                    [del respondsToSelector:@selector(guestDidStopVirtualMachine:)]) {
                    [del guestDidStopVirtualMachine:s];
                }
            } else {
                NSError *e = gvz_error(VZErrorInternal,
                                       [NSString stringWithFormat:@"vCPU exited: kr=0x%x hyp_err=%lld state=%llu",
                                        exitKr, (long long)exitHerr, (unsigned long long)exitState]);
                [s _setState:VZVirtualMachineStateError];
                if ([del respondsToSelector:@selector(virtualMachine:didStopWithError:)]) {
                    [del virtualMachine:s didStopWithError:e];
                }
            }
        });
    });
}

- (void)stopWithCompletionHandler:(void (^)(NSError *_Nullable errorOrNil))completionHandler {
    dispatch_queue_t cbQueue = _queue;
    if (_state != VZVirtualMachineStateRunning && _state != VZVirtualMachineStateStarting) {
        NSError *err = gvz_error(VZErrorInvalidVirtualMachineStateTransition, @"VM is not running");
        dispatch_async(cbQueue, ^{ if (completionHandler) completionHandler(err); });
        return;
    }
    [self _setState:VZVirtualMachineStateStopping];
    gvz_runtime_t *rt = _rt;
    if (rt) {
        rt->host_stopped = 1;
        rt->stop_all = 1;
    }
    dispatch_async(_monitorQueue, ^{
        dispatch_async(cbQueue, ^{
            if (completionHandler) completionHandler(nil);
        });
    });
}

- (void)pauseWithCompletionHandler:(void (^)(NSError *_Nullable errorOrNil))completionHandler {
    dispatch_queue_t cbQueue = _queue;
    NSError *err = gvz_error(VZErrorNotSupported, @"Pause is not supported on Gunyah EL2");
    dispatch_async(cbQueue, ^{ if (completionHandler) completionHandler(err); });
}

- (void)resumeWithCompletionHandler:(void (^)(NSError *_Nullable errorOrNil))completionHandler {
    dispatch_queue_t cbQueue = _queue;
    NSError *err = gvz_error(VZErrorNotSupported, @"Resume is not supported on Gunyah EL2");
    dispatch_async(cbQueue, ^{ if (completionHandler) completionHandler(err); });
}

- (BOOL)requestStopWithError:(NSError **)error {
    if (_state != VZVirtualMachineStateRunning || !_rt) {
        if (error) *error = gvz_error(VZErrorInvalidVirtualMachineState, @"VM is not running");
        return NO;
    }
    _rt->host_stopped = 1;
    _rt->stop_all = 1;
    return YES;
}
@end
