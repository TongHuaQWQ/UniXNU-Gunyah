// SPDX-License-Identifier: BSD-2-Clause-Patent
// gunyah-vfkit — Open-source vfkit-compatible CLI runner linked against libGunyahVZ.dylib
// (Apple Virtualization.framework VZ* translation layer on Qualcomm SM7675 Gunyah EL2).
//
// Supports standard vfkit flags:
//   --cpus <N>
//   --memory <MiB>
//   --bootloader linux,kernel=<path>[,initrd=<path>][,cmdline=<str>]
//   --device virtio-blk,path=<path>[,readonly]
//   --device virtio-net,nat
//   --device virtio-fs,sharedDir=<path>,mountTag=<tag>
//   --device virtio-serial,stdio | virtio-serial,logFilePath=<path>
//   --device virtio-vsock,port=<N>,socketURL=<unix_path>[,listen]
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#import "GunyahVZ.h"

static volatile sig_atomic_t g_vfkit_sig = 0;
static void on_sig(int s) { g_vfkit_sig = s; }

static void bridge_fds(int fdA, int fdB) {
    struct pollfd pfds[2] = {
        {fdA, POLLIN, 0},
        {fdB, POLLIN, 0},
    };
    uint8_t buf[8192];
    while (!g_vfkit_sig) {
        int pr = poll(pfds, 2, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        for (int i = 0; i < 2; ++i) {
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t n = read(pfds[i].fd, buf, sizeof(buf));
                if (n <= 0) return;
                int dst = (i == 0) ? fdB : fdA;
                size_t off = 0;
                while (off < (size_t)n) {
                    ssize_t w = write(dst, buf + off, (size_t)n - off);
                    if (w <= 0) return;
                    off += (size_t)w;
                }
            }
        }
    }
}

@interface GVfkitVsockBridge : NSObject <VZVirtioSocketListenerDelegate>
@property (nonatomic, assign) uint32_t port;
@property (nonatomic, copy) NSString *socketPath;
@end

@implementation GVfkitVsockBridge
- (BOOL)listener:(VZVirtioSocketListener *)listener
    shouldAcceptNewConnection:(VZVirtioSocketConnection *)connection
             fromSocketDevice:(VZVirtioSocketDevice *)socketDevice {
    (void)listener;
    (void)socketDevice;
    NSString *path = self.socketPath;
    int guestFd = connection.fileDescriptor;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int ufd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (ufd < 0) {
            [connection close];
            return;
        }
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        strncpy(sa.sun_path, path.UTF8String, sizeof(sa.sun_path) - 1);
        if (connect(ufd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
            close(ufd);
            [connection close];
            return;
        }
        bridge_fds(guestFd, ufd);
        close(ufd);
        [connection close];
    });
    return YES;
}
@end

@interface GVfkitDelegate : NSObject <VZVirtualMachineDelegate>
@property (nonatomic, strong) dispatch_semaphore_t done;
@property (nonatomic, strong) NSError *stopError;
@property (nonatomic, assign) BOOL guestStopped;
@end

@implementation GVfkitDelegate
- (void)guestDidStopVirtualMachine:(VZVirtualMachine *)virtualMachine {
    (void)virtualMachine;
    self.guestStopped = YES;
    dispatch_semaphore_signal(self.done);
}
- (void)virtualMachine:(VZVirtualMachine *)virtualMachine didStopWithError:(NSError *)error {
    (void)virtualMachine;
    self.stopError = error;
    dispatch_semaphore_signal(self.done);
}
@end

static NSArray<NSString *> *split_kv_args(NSString *spec) {
    // Splits comma-separated tokens while keeping everything after "cmdline=" intact
    NSRange cmdRange = [spec rangeOfString:@"cmdline="];
    if (cmdRange.location == NSNotFound) {
        return [spec componentsSeparatedByString:@","];
    }
    NSString *head = [spec substringToIndex:cmdRange.location];
    NSString *tail = [spec substringFromIndex:cmdRange.location];
    NSMutableArray<NSString *> *out = [NSMutableArray array];
    for (NSString *tok in [head componentsSeparatedByString:@","]) {
        if (tok.length > 0) [out addObject:tok];
    }
    [out addObject:tail];
    return out;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s --cpus N --memory MiB \\\n"
            "  --bootloader linux,kernel=PATH[,initrd=PATH][,cmdline=ARGS] \\\n"
            "  [--device virtio-blk,path=PATH[,readonly]] \\\n"
            "  [--device virtio-net,nat] \\\n"
            "  [--device virtio-fs,sharedDir=DIR,mountTag=TAG] \\\n"
            "  [--device virtio-serial,stdio|logFilePath=PATH] \\\n"
            "  [--device virtio-vsock,port=N,socketURL=PATH]\n",
            prog);
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc < 2) {
            usage(argv[0]);
            return 1;
        }
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
                usage(argv[0]);
                return 0;
            }
            if (strcmp(argv[i], "--version") == 0) {
                printf("gunyah-vfkit 0.1.0 (libGunyahVZ / SM7675 Gunyah EL2)\n");
                return 0;
            }
        }

        NSUInteger cpus = 2;
        uint64_t memMB = 1024;
        NSString *kernelPath = nil;
        NSString *initrdPath = nil;
        NSString *cmdline = @"";
        NSString *diskPath = nil;
        BOOL diskRO = NO;
        BOOL enableNet = NO;
        NSString *shareDir = nil;
        NSString *shareTag = @"hostshare";
        BOOL serialStdio = NO;
        NSString *serialLogPath = nil;
        NSMutableArray<GVfkitVsockBridge *> *vsockBridges = [NSMutableArray array];
        BOOL enableVsock = NO;

        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--cpus") == 0 && i + 1 < argc) {
                cpus = (NSUInteger)strtoul(argv[++i], NULL, 0);
            } else if (strcmp(argv[i], "--memory") == 0 && i + 1 < argc) {
                memMB = strtoull(argv[++i], NULL, 0);
            } else if (strcmp(argv[i], "--bootloader") == 0 && i + 1 < argc) {
                NSArray<NSString *> *parts = split_kv_args(@(argv[++i]));
                for (NSString *p in parts) {
                    if ([p hasPrefix:@"kernel="]) kernelPath = [p substringFromIndex:7];
                    else if ([p hasPrefix:@"initrd="]) initrdPath = [p substringFromIndex:7];
                    else if ([p hasPrefix:@"cmdline="]) cmdline = [p substringFromIndex:8];
                }
            } else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
                NSString *spec = @(argv[++i]);
                NSArray<NSString *> *parts = [spec componentsSeparatedByString:@","];
                if (parts.count == 0) continue;
                NSString *kind = parts[0];
                if ([kind isEqualToString:@"virtio-blk"]) {
                    for (NSUInteger k = 1; k < parts.count; ++k) {
                        if ([parts[k] hasPrefix:@"path="]) diskPath = [parts[k] substringFromIndex:5];
                        else if ([parts[k] isEqualToString:@"readonly"]) diskRO = YES;
                    }
                } else if ([kind isEqualToString:@"virtio-net"]) {
                    enableNet = YES;
                } else if ([kind isEqualToString:@"virtio-fs"]) {
                    for (NSUInteger k = 1; k < parts.count; ++k) {
                        if ([parts[k] hasPrefix:@"sharedDir="]) shareDir = [parts[k] substringFromIndex:10];
                        else if ([parts[k] hasPrefix:@"mountTag="]) shareTag = [parts[k] substringFromIndex:9];
                    }
                } else if ([kind isEqualToString:@"virtio-serial"]) {
                    for (NSUInteger k = 1; k < parts.count; ++k) {
                        if ([parts[k] isEqualToString:@"stdio"]) serialStdio = YES;
                        else if ([parts[k] hasPrefix:@"logFilePath="]) serialLogPath = [parts[k] substringFromIndex:12];
                    }
                } else if ([kind isEqualToString:@"virtio-vsock"]) {
                    enableVsock = YES;
                    uint32_t port = 0;
                    NSString *sock = nil;
                    for (NSUInteger k = 1; k < parts.count; ++k) {
                        if ([parts[k] hasPrefix:@"port="]) port = (uint32_t)strtoul([parts[k] substringFromIndex:5].UTF8String, NULL, 0);
                        else if ([parts[k] hasPrefix:@"socketURL="]) sock = [parts[k] substringFromIndex:10];
                    }
                    if (port > 0 && sock.length > 0) {
                        GVfkitVsockBridge *b = [[GVfkitVsockBridge alloc] init];
                        b.port = port;
                        b.socketPath = sock;
                        [vsockBridges addObject:b];
                    }
                }
            }
        }

        if (!kernelPath) {
            fprintf(stderr, "gunyah-vfkit: missing --bootloader linux,kernel=...\n");
            return 1;
        }
        if (![VZVirtualMachine isSupported]) {
            fprintf(stderr, "gunyah-vfkit: Gunyah VZ backend not available (UkeGunyahService missing)\n");
            return 1;
        }

        VZVirtualMachineConfiguration *cfg = [[VZVirtualMachineConfiguration alloc] init];
        cfg.CPUCount = cpus;
        cfg.memorySize = memMB * 1024ULL * 1024ULL;

        VZLinuxBootLoader *boot = [[VZLinuxBootLoader alloc]
            initWithKernelURL:[NSURL fileURLWithPath:kernelPath]];
        boot.commandLine = cmdline;
        if (initrdPath) boot.initialRamdiskURL = [NSURL fileURLWithPath:initrdPath];
        cfg.bootLoader = boot;

        NSError *err = nil;
        if (diskPath) {
            VZDiskImageStorageDeviceAttachment *att =
                [[VZDiskImageStorageDeviceAttachment alloc]
                    initWithURL:[NSURL fileURLWithPath:diskPath]
                       readOnly:diskRO
                          error:&err];
            if (!att) {
                fprintf(stderr, "gunyah-vfkit: disk error: %s\n", err.localizedDescription.UTF8String);
                return 1;
            }
            cfg.storageDevices = @[[[VZVirtioBlockDeviceConfiguration alloc] initWithAttachment:att]];
        }
        if (enableNet) {
            VZVirtioNetworkDeviceConfiguration *net = [[VZVirtioNetworkDeviceConfiguration alloc] init];
            net.attachment = [[VZNATNetworkDeviceAttachment alloc] init];
            cfg.networkDevices = @[net];
        }
        if (shareDir) {
            VZVirtioFileSystemDeviceConfiguration *fs =
                [[VZVirtioFileSystemDeviceConfiguration alloc] initWithTag:shareTag];
            VZSharedDirectory *dir = [[VZSharedDirectory alloc]
                initWithURL:[NSURL fileURLWithPath:shareDir] readOnly:NO];
            fs.share = [[VZSingleDirectoryShare alloc] initWithDirectory:dir];
            cfg.directorySharingDevices = @[fs];
        }
        if (enableVsock) {
            cfg.socketDevices = @[[[VZVirtioSocketDeviceConfiguration alloc] init]];
        }

        NSFileHandle *logFH = nil;
        if (serialStdio || serialLogPath) {
            VZVirtioConsoleDeviceSerialPortConfiguration *ser =
                [[VZVirtioConsoleDeviceSerialPortConfiguration alloc] init];
            if (serialStdio) {
                ser.attachment = [[VZFileHandleSerialPortAttachment alloc]
                    initWithFileHandleForReading:[NSFileHandle fileHandleWithStandardInput]
                            fileHandleForWriting:[NSFileHandle fileHandleWithStandardOutput]];
            } else {
                int fd = open(serialLogPath.UTF8String, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (fd < 0) {
                    fprintf(stderr, "gunyah-vfkit: cannot open serial log %s\n", serialLogPath.UTF8String);
                    return 1;
                }
                logFH = [[NSFileHandle alloc] initWithFileDescriptor:fd closeOnDealloc:YES];
                ser.attachment = [[VZFileHandleSerialPortAttachment alloc]
                    initWithFileHandleForReading:nil
                            fileHandleForWriting:logFH];
            }
            cfg.serialPorts = @[ser];
        }

        if (![cfg validateWithError:&err]) {
            fprintf(stderr, "gunyah-vfkit: invalid configuration: %s\n",
                    err.localizedDescription.UTF8String);
            return 1;
        }

        signal(SIGINT, on_sig);
        signal(SIGTERM, on_sig);
        signal(SIGPIPE, SIG_IGN);

        dispatch_queue_t q = dispatch_queue_create("org.unixnu.gunyah.vfkit", DISPATCH_QUEUE_SERIAL);
        VZVirtualMachine *vm = [[VZVirtualMachine alloc] initWithConfiguration:cfg queue:q];
        GVfkitDelegate *del = [[GVfkitDelegate alloc] init];
        del.done = dispatch_semaphore_create(0);
        vm.delegate = del;

        NSMutableArray<VZVirtioSocketListener *> *keepListeners = [NSMutableArray array];
        if (vm.socketDevices.count > 0 && vsockBridges.count > 0) {
            VZVirtioSocketDevice *sdev = (VZVirtioSocketDevice *)vm.socketDevices[0];
            for (GVfkitVsockBridge *b in vsockBridges) {
                VZVirtioSocketListener *l = [[VZVirtioSocketListener alloc] init];
                l.delegate = b;
                [keepListeners addObject:l];
                [sdev setSocketListener:l forPort:b.port];
                fprintf(stderr, "[gunyah-vfkit] vsock listener port=%u -> %s\n",
                        b.port, b.socketPath.UTF8String);
            }
        } else if (enableVsock) {
            fprintf(stderr, "[gunyah-vfkit] vsock enabled (socketDevices=%lu bridges=%lu)\n",
                    (unsigned long)vm.socketDevices.count, (unsigned long)vsockBridges.count);
        }

        dispatch_semaphore_t started = dispatch_semaphore_create(0);
        __block NSError *startErr = nil;
        [vm startWithCompletionHandler:^(NSError *e) {
            startErr = e;
            dispatch_semaphore_signal(started);
        }];
        dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
        if (startErr) {
            fprintf(stderr, "gunyah-vfkit: start failed: %s\n", startErr.localizedDescription.UTF8String);
            return 1;
        }

        while (dispatch_semaphore_wait(del.done, dispatch_time(DISPATCH_TIME_NOW, 200LL * NSEC_PER_MSEC)) != 0) {
            if (g_vfkit_sig) {
                [vm requestStopWithError:nil];
                dispatch_semaphore_wait(del.done, dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC));
                break;
            }
        }

        // Keep strong references alive across ARC -O2 until VM exits
        if (vsockBridges.count == 0xdeadbeefu || keepListeners.count == 0xdeadbeefu ||
            (uintptr_t)(__bridge void *)logFH == 1u) {
            return 2;
        }
        if (del.stopError) {
            fprintf(stderr, "gunyah-vfkit: stopped with error: %s\n",
                    del.stopError.localizedDescription.UTF8String);
            return 1;
        }
        return 0;
    }
}
