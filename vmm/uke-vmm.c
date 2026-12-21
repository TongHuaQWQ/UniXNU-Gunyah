// SPDX-License-Identifier: BSD-2-Clause-Patent
// Userspace Gunyah VMM for macOS 27.3 on Xiaomi Pad 7 (uke, SM7675).
// Supports:
//   - info:     query UkeGunyahService capabilities
//   - selftest: run built-in 112-byte ARM64 SHM console payload
//   - run:      run raw ARM64 payload with live PL011 UART MMIO emulation (0x09000000)
//   - linux:    boot an ARM64 Linux Image (+ optional initramfs) with interactive PL011 console
//
// Build on tablet:
//   clang -O2 -Wall -Wextra -framework IOKit -framework CoreFoundation uke-vmm.c -o /usr/local/bin/uke-vmm
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <signal.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include "uke_hv.h"
#include "virtio_blk.h"
#include "virtio_net.h"
#include "virtio_9p.h"

#define PL011_BASE 0x09000000ULL
#define PL011_SIZE 0x1000ULL
#define UART8250_BASE 0x09001000ULL
#define UART8250_SIZE 0x100ULL

static volatile sig_atomic_t g_stop_requested = 0;
static struct termios g_orig_termios;
static int g_termios_saved = 0;

static void restore_tty(void) {
    if (g_termios_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
        g_termios_saved = 0;
    }
    int fl = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (fl >= 0) fcntl(STDIN_FILENO, F_SETFL, fl & ~O_NONBLOCK);
}

static void on_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
}

static void setup_raw_tty(void) {
    if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &g_orig_termios) == 0) {
        g_termios_saved = 1;
        atexit(restore_tty);
        struct termios raw = g_orig_termios;
        cfmakeraw(&raw);
        raw.c_oflag |= OPOST | ONLCR;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    int fl = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (fl >= 0) fcntl(STDIN_FILENO, F_SETFL, fl | O_NONBLOCK);
}

#define PL011_RX_BUF_SZ 4096u
#define PL011_RX_MASK   (PL011_RX_BUF_SZ - 1u)

// ---------- Minimal PL011 + NS16550A UART emulators ----------
typedef struct {
    uint32_t cr;
    uint32_t lcr_h;
    uint32_t ibrd;
    uint32_t fbrd;
    uint32_t imsc;
    uint32_t ifls;
    // 16550A state (IPA 0x09001000, poll-mode compatible with irq=0 in Linux 8250!)
    uint8_t  u8_ier;
    uint8_t  u8_fcr;
    uint8_t  u8_lcr;
    uint8_t  u8_mcr;
    uint8_t  u8_scr;
    uint8_t  u8_dll;
    uint8_t  u8_dlm;
    uint8_t  rx_buf[PL011_RX_BUF_SZ];
    unsigned rx_head;
    unsigned rx_tail;
    int      esc_pending; // Ctrl-A prefix
    int      sock_listen_fd;
    int      sock_client_fd;
    char     sock_path[256];
    uint64_t tx_bytes;
    uint64_t rx_bytes;
} pl011_t;

static int pl011_open_sock(pl011_t *u, const char *path) {
    if (!u || !path || !path[0]) return -1;
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) {
        close(fd);
        return -1;
    }
    strncpy(sa.sun_path, path, sizeof(sa.sun_path) - 1);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 4) < 0) {
        close(fd);
        unlink(path);
        return -1;
    }
    chmod(path, 0666);
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    u->sock_listen_fd = fd;
    u->sock_client_fd = -1;
    snprintf(u->sock_path, sizeof(u->sock_path), "%s", path);
    return 0;
}

static void pl011_close_sock(pl011_t *u) {
    if (!u) return;
    if (u->sock_client_fd >= 0) {
        close(u->sock_client_fd);
        u->sock_client_fd = -1;
    }
    if (u->sock_listen_fd >= 0) {
        close(u->sock_listen_fd);
        u->sock_listen_fd = -1;
    }
    if (u->sock_path[0]) {
        unlink(u->sock_path);
        u->sock_path[0] = '\0';
    }
}

static inline void pl011_emit_tx(pl011_t *u, uint8_t c) {
    (void)write(STDOUT_FILENO, &c, 1);
    if (u->sock_client_fd >= 0) {
        ssize_t w = write(u->sock_client_fd, &c, 1);
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            close(u->sock_client_fd);
            u->sock_client_fd = -1;
        }
    }
    u->tx_bytes++;
}

static void pl011_poll_stdin(pl011_t *u) {
    if (u->sock_listen_fd >= 0) {
        int cfd = accept(u->sock_listen_fd, NULL, NULL);
        if (cfd >= 0) {
            int fl = fcntl(cfd, F_GETFL, 0);
            if (fl >= 0) fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
            if (u->sock_client_fd >= 0) close(u->sock_client_fd);
            u->sock_client_fd = cfd;
        }
        if (u->sock_client_fd >= 0) {
            uint8_t tmp[128];
            ssize_t n = read(u->sock_client_fd, tmp, sizeof(tmp));
            if (n > 0) {
                for (ssize_t i = 0; i < n; ++i) {
                    unsigned next = (u->rx_head + 1u) & PL011_RX_MASK;
                    if (next != u->rx_tail) {
                        u->rx_buf[u->rx_head] = tmp[i];
                        u->rx_head = next;
                    }
                }
            } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                close(u->sock_client_fd);
                u->sock_client_fd = -1;
            }
        }
        return;
    }

    uint8_t tmp[32];
    ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
    if (n <= 0) return;
    for (ssize_t i = 0; i < n; ++i) {
        uint8_t c = tmp[i];
        if (u->esc_pending) {
            u->esc_pending = 0;
            if (c == 'x' || c == 'X') {
                g_stop_requested = 1;
                return;
            }
            // Ctrl-A a -> send literal Ctrl-A
            if (c != 'a' && c != 0x01) {
                unsigned next = (u->rx_head + 1u) & PL011_RX_MASK;
                if (next != u->rx_tail) { u->rx_buf[u->rx_head] = 0x01; u->rx_head = next; }
            }
        } else if (c == 0x01 && g_termios_saved) {
            u->esc_pending = 1;
            continue;
        }
        unsigned next = (u->rx_head + 1u) & PL011_RX_MASK;
        if (next != u->rx_tail) {
            u->rx_buf[u->rx_head] = c;
            u->rx_head = next;
        }
    }
}

static uint64_t pl011_read(pl011_t *u, uint64_t off) {
    static const uint8_t kIds[8] = {0x11, 0x10, 0x14, 0x00, 0x0d, 0xf0, 0x05, 0xb1};
    pl011_poll_stdin(u);
    switch (off) {
    case 0x000: // UARTDR
        if (u->rx_head != u->rx_tail) {
            uint8_t c = u->rx_buf[u->rx_tail];
            u->rx_tail = (u->rx_tail + 1u) & PL011_RX_MASK;
            u->rx_bytes++;
            return c;
        }
        return 0;
    case 0x004: return 0; // UARTRSR
    case 0x018: { // UARTFR: TXFE(0x80) always ready; RXFE(0x10) if empty
        uint32_t fr = 0x80u;
        if (u->rx_head == u->rx_tail) fr |= 0x10u;
        return fr;
    }
    case 0x024: return u->ibrd;
    case 0x028: return u->fbrd;
    case 0x02c: return u->lcr_h;
    case 0x030: return u->cr;
    case 0x034: return u->ifls;
    case 0x038: return u->imsc;
    case 0x03c: return (u->rx_head != u->rx_tail) ? 0x10u : 0u; // RIS
    case 0x040: return ((u->rx_head != u->rx_tail) ? 0x10u : 0u) & u->imsc; // MIS
    default:
        if (off >= 0xfe0 && off <= 0xffc && (off & 3u) == 0) {
            return kIds[(off - 0xfe0) >> 2];
        }
        return 0;
    }
}

static void pl011_write(pl011_t *u, uint64_t off, uint64_t val) {
    switch (off) {
    case 0x000: { // UARTDR
        uint8_t c = (uint8_t)(val & 0xffu);
        pl011_emit_tx(u, c);
        break;
    }
    case 0x024: u->ibrd  = (uint32_t)val; break;
    case 0x028: u->fbrd  = (uint32_t)val; break;
    case 0x02c: u->lcr_h = (uint32_t)val; break;
    case 0x030: u->cr    = (uint32_t)val; break;
    case 0x034: u->ifls  = (uint32_t)val; break;
    case 0x038: u->imsc  = (uint32_t)val; break;
    default: break;
    }
}

static uint64_t uart8250_read(pl011_t *u, uint64_t off) {
    pl011_poll_stdin(u);
    switch (off & 7ULL) {
    case 0: // RBR or DLL
        if (u->u8_lcr & 0x80u) return u->u8_dll;
        if (u->rx_head != u->rx_tail) {
            uint8_t c = u->rx_buf[u->rx_tail];
            u->rx_tail = (u->rx_tail + 1u) & PL011_RX_MASK;
            u->rx_bytes++;
            return c;
        }
        return 0;
    case 1: // IER or DLM
        return (u->u8_lcr & 0x80u) ? u->u8_dlm : u->u8_ier;
    case 2: { // IIR
        uint8_t fifo = (u->u8_fcr & 1u) ? 0xc0u : 0x00u;
        if (u->rx_head != u->rx_tail && (u->u8_ier & 1u)) return fifo | 0x04u;
        return fifo | 0x01u;
    }
    case 3: return u->u8_lcr;
    case 4: return u->u8_mcr;
    case 5: { // LSR: THRE(0x20) | TEMT(0x40), plus DR(0x01) if RX available
        uint8_t lsr = 0x60u;
        if (u->rx_head != u->rx_tail) lsr |= 0x01u;
        return lsr;
    }
    case 6: return 0xb0u; // MSR: DCD | DSR | CTS
    case 7: return u->u8_scr;
    default: return 0;
    }
}

static void uart8250_write(pl011_t *u, uint64_t off, uint64_t val) {
    uint8_t v = (uint8_t)(val & 0xffu);
    switch (off & 7ULL) {
    case 0: // THR or DLL
        if (u->u8_lcr & 0x80u) {
            u->u8_dll = v;
        } else {
            pl011_emit_tx(u, v);
        }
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

// ---------- Minimal FDT builder for Linux Guest on Gunyah ----------
static inline void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8)  & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

static size_t align4(size_t v) { return (v + 3u) & ~3u; }

typedef struct {
    uint8_t *buf;
    size_t   pos;
    size_t   cap;
    char     strs[1024];
    size_t   str_len;
} fdt_builder_t;

static uint32_t fdt_add_str(fdt_builder_t *b, const char *s) {
    size_t n = strlen(s) + 1;
    // Reuse existing string if present
    size_t off = 0;
    while (off < b->str_len) {
        size_t l = strlen(b->strs + off) + 1;
        if (l == n && memcmp(b->strs + off, s, n) == 0) return (uint32_t)off;
        off += l;
    }
    uint32_t res = (uint32_t)b->str_len;
    if (b->str_len + n <= sizeof(b->strs)) {
        memcpy(b->strs + b->str_len, s, n);
        b->str_len += n;
    }
    return res;
}

static void fdt_u32(fdt_builder_t *b, uint32_t v) {
    if (b->pos + 4 <= b->cap) wr_be32(b->buf + b->pos, v);
    b->pos += 4;
}

static void fdt_begin(fdt_builder_t *b, const char *name) {
    fdt_u32(b, 1u); // FDT_BEGIN_NODE
    size_t n = strlen(name) + 1;
    size_t pad = align4(n);
    if (b->pos + pad <= b->cap) {
        memset(b->buf + b->pos, 0, pad);
        memcpy(b->buf + b->pos, name, n);
    }
    b->pos += pad;
}

static void fdt_end(fdt_builder_t *b) { fdt_u32(b, 2u); }

static void fdt_prop(fdt_builder_t *b, const char *name, const void *val, uint32_t len) {
    uint32_t soff = fdt_add_str(b, name);
    fdt_u32(b, 3u); // FDT_PROP
    fdt_u32(b, len);
    fdt_u32(b, soff);
    size_t pad = align4(len);
    if (b->pos + pad <= b->cap) {
        memset(b->buf + b->pos, 0, pad);
        if (len > 0) memcpy(b->buf + b->pos, val, len);
    }
    b->pos += pad;
}

static void fdt_prop_u32(fdt_builder_t *b, const char *name, uint32_t v) {
    uint8_t d[4]; wr_be32(d, v);
    fdt_prop(b, name, d, 4);
}

static void fdt_prop_u64(fdt_builder_t *b, const char *name, uint64_t v) {
    uint8_t d[8];
    wr_be32(d + 0, (uint32_t)(v >> 32));
    wr_be32(d + 4, (uint32_t)(v & 0xffffffffu));
    fdt_prop(b, name, d, 8);
}

static void fdt_prop_reg2x2(fdt_builder_t *b, const char *name, uint64_t addr, uint64_t sz) {
    uint8_t d[16];
    wr_be32(d + 0,  (uint32_t)(addr >> 32));
    wr_be32(d + 4,  (uint32_t)(addr & 0xffffffffu));
    wr_be32(d + 8,  (uint32_t)(sz >> 32));
    wr_be32(d + 12, (uint32_t)(sz & 0xffffffffu));
    fdt_prop(b, name, d, 16);
}

static void fdt_prop_str(fdt_builder_t *b, const char *name, const char *s) {
    fdt_prop(b, name, s, (uint32_t)(strlen(s) + 1));
}

static size_t build_linux_fdt(uint8_t *out, size_t max_len,
                              uint64_t ipa_base, uint64_t ram_size,
                              uint64_t shm_ipa, uint64_t shm_size,
                              uint64_t initrd_start, uint64_t initrd_end,
                              const char *bootargs,
                              uint32_t ncpus, int has_disk, int has_net, int has_9p) {
    if (max_len < 4096) return 0;
    if (ncpus < 1u) ncpus = 1u;
    if (ncpus > UKE_GUNYAH_MAX_VCPUS) ncpus = UKE_GUNYAH_MAX_VCPUS;
    int has_virtio = (has_disk || has_net || has_9p) ? 1 : 0;
    memset(out, 0, max_len);
    fdt_builder_t b = {out, 56u, max_len, {0}, 0};

    fdt_begin(&b, "");
        fdt_prop_u32(&b, "#address-cells", 2u);
        fdt_prop_u32(&b, "#size-cells", 2u);
        fdt_prop_str(&b, "compatible", "linux,dummy-virt");
        fdt_prop_u32(&b, "interrupt-parent", 1u);

        fdt_begin(&b, "memory");
            fdt_prop_str(&b, "device_type", "memory");
            fdt_prop_reg2x2(&b, "reg", ipa_base, has_virtio ? (ram_size + shm_size) : ram_size);
        fdt_end(&b);

        fdt_begin(&b, "interrupt-controller");
            fdt_prop_u32(&b, "phandle", 1u);
            fdt_prop_str(&b, "compatible", "arm,gic-v3");
            fdt_prop(&b, "interrupt-controller", NULL, 0);
            fdt_prop_u32(&b, "#interrupt-cells", 3u);
        fdt_end(&b);

        fdt_begin(&b, "cpus");
            fdt_prop_u32(&b, "#address-cells", 1u);
            fdt_prop_u32(&b, "#size-cells", 0u);
            for (uint32_t ci = 0; ci < ncpus; ++ci) {
                char cname[16];
                snprintf(cname, sizeof(cname), "cpu@%u", ci);
                fdt_begin(&b, cname);
                    fdt_prop_str(&b, "device_type", "cpu");
                    fdt_prop_str(&b, "compatible", "arm,armv8");
                    fdt_prop_u32(&b, "reg", ci);
                    fdt_prop_str(&b, "enable-method", "psci");
                fdt_end(&b);
            }
        fdt_end(&b);

        fdt_begin(&b, "timer");
            fdt_prop_str(&b, "compatible", "arm,armv8-timer");
            uint8_t tirq[48];
            const uint32_t tvals[12] = {
                1u, 13u, 0xf04u,
                1u, 14u, 0xf04u,
                1u, 11u, 0xf04u,
                1u, 10u, 0xf04u,
            };
            for (int ti = 0; ti < 12; ++ti) wr_be32(tirq + ti * 4, tvals[ti]);
            fdt_prop(&b, "interrupts", tirq, sizeof(tirq));
            fdt_prop(&b, "always-on", NULL, 0);
        fdt_end(&b);

        fdt_begin(&b, "psci");
            fdt_prop_str(&b, "compatible", "arm,psci-1.0");
            fdt_prop_str(&b, "method", "hvc");
        fdt_end(&b);

        fdt_begin(&b, "serial@9000000");
            fdt_prop_str(&b, "compatible", "ns16550a");
            fdt_prop_reg2x2(&b, "reg", PL011_BASE, 0x100ULL);
            fdt_prop_u32(&b, "reg-shift", 2u);
            fdt_prop_u32(&b, "reg-io-width", 4u);
            fdt_prop_u32(&b, "clock-frequency", 1843200u);
            fdt_prop_str(&b, "status", "okay");
        fdt_end(&b);

        if (has_disk) {
            fdt_begin(&b, "virtio_mmio@a000000");
                fdt_prop_str(&b, "compatible", "virtio,mmio");
                fdt_prop_reg2x2(&b, "reg", UKE_VIRTIO_BLK_BASE, UKE_VIRTIO_BLK_SIZE);
                uint8_t virq[12];
                wr_be32(virq + 0, 0u);                   // GIC_SPI
                wr_be32(virq + 4, UKE_VIRTIO_BLK_SPI);   // SPI 16
                wr_be32(virq + 8, 1u);                   // IRQ_TYPE_EDGE_RISING
                fdt_prop(&b, "interrupts", virq, sizeof(virq));
                fdt_prop_u32(&b, "memory-region", 2u);
                fdt_prop(&b, "dma-coherent", NULL, 0);
            fdt_end(&b);
        }

        if (has_net) {
            fdt_begin(&b, "virtio_mmio@a000200");
                fdt_prop_str(&b, "compatible", "virtio,mmio");
                fdt_prop_reg2x2(&b, "reg", UKE_VIRTIO_NET_BASE, UKE_VIRTIO_NET_SIZE);
                uint8_t nirq[12];
                wr_be32(nirq + 0, 0u);                   // GIC_SPI
                wr_be32(nirq + 4, UKE_VIRTIO_BLK_SPI);   // Shared VirtIO SPI 16 (IRQF_SHARED)
                wr_be32(nirq + 8, 1u);                   // IRQ_TYPE_EDGE_RISING
                fdt_prop(&b, "interrupts", nirq, sizeof(nirq));
                fdt_prop_u32(&b, "memory-region", 2u);
                fdt_prop(&b, "dma-coherent", NULL, 0);
            fdt_end(&b);
        }

        if (has_9p) {
            fdt_begin(&b, "virtio_mmio@a000400");
                fdt_prop_str(&b, "compatible", "virtio,mmio");
                fdt_prop_reg2x2(&b, "reg", UKE_VIRTIO_9P_BASE, UKE_VIRTIO_9P_SIZE);
                uint8_t pirq[12];
                wr_be32(pirq + 0, 0u);                   // GIC_SPI
                wr_be32(pirq + 4, UKE_VIRTIO_BLK_SPI);   // Shared VirtIO SPI 16 (IRQF_SHARED)
                wr_be32(pirq + 8, 1u);                   // IRQ_TYPE_EDGE_RISING
                fdt_prop(&b, "interrupts", pirq, sizeof(pirq));
                fdt_prop_u32(&b, "memory-region", 2u);
                fdt_prop(&b, "dma-coherent", NULL, 0);
            fdt_end(&b);
        }

        fdt_begin(&b, "gunyah-vm-config");
            fdt_prop_str(&b, "image-name", "uke-linux");
            fdt_prop_str(&b, "vm-type", "aarch64-guest");
            fdt_prop_str(&b, "os-type", "linux");
            fdt_prop_u64(&b, "kernel-entry-offset", 0ULL);
            fdt_begin(&b, "memory");
                fdt_prop_u32(&b, "#address-cells", 2u);
                fdt_prop_u32(&b, "#size-cells", 2u);
                fdt_prop_u64(&b, "base-address", ipa_base);
                fdt_prop_u64(&b, "size-min", ram_size);
                fdt_prop_u64(&b, "size-max", ram_size);
            fdt_end(&b);
            fdt_begin(&b, "interrupts");
                fdt_prop_u32(&b, "config", 1u);
            fdt_end(&b);
            fdt_begin(&b, "vcpus");
                fdt_prop_str(&b, "affinity", "proxy");
                fdt_prop_str(&b, "config", "/cpus");
                fdt_prop_u32(&b, "sched-timeslice", 5000u);
                fdt_prop_u32(&b, "sched-priority", 0xffffffffu);
            fdt_end(&b);
            if (has_virtio) {
                // Single shared Doorbell (SPI 16) for all VirtIO-MMIO devices (IRQF_SHARED).
                // Keeps total VM_GET_HYP_RESOURCES entries <= 5 (4 vCPUs + 1 bell = 236 B <= 240 B RM frame).
                fdt_begin(&b, "vdevices");
                    fdt_prop_str(&b, "generate", "/hypervisor");
                    fdt_begin(&b, "bell-10");
                        fdt_prop_str(&b, "vdevice-type", "doorbell");
                        fdt_prop_str(&b, "generate", "/hypervisor/bell-10");
                        fdt_prop_u32(&b, "label", UKE_VIRTIO_BLK_BELL_LABEL);
                        fdt_prop(&b, "peer-default", NULL, 0);
                        fdt_prop(&b, "source-can-clear", NULL, 0);
                        uint8_t birq[12];
                        wr_be32(birq + 0, 0u);
                        wr_be32(birq + 4, UKE_VIRTIO_BLK_SPI);
                        wr_be32(birq + 8, 1u);
                        fdt_prop(&b, "interrupts", birq, sizeof(birq));
                    fdt_end(&b);
                fdt_end(&b);
            }
        fdt_end(&b);

        fdt_begin(&b, "reserved-memory");
            fdt_prop_u32(&b, "#address-cells", 2u);
            fdt_prop_u32(&b, "#size-cells", 2u);
            fdt_prop(&b, "ranges", NULL, 0);
            char shm_name[32];
            snprintf(shm_name, sizeof(shm_name), "shm@%llx", (unsigned long long)shm_ipa);
            fdt_begin(&b, shm_name);
                if (has_virtio) {
                    fdt_prop_u32(&b, "phandle", 2u);
                    fdt_prop_str(&b, "compatible", "restricted-dma-pool");
                }
                fdt_prop_u32(&b, "qcom,label", UKE_GUNYAH_SHM_LABEL);
                fdt_prop_reg2x2(&b, "reg", shm_ipa, shm_size);
            fdt_end(&b);
        fdt_end(&b);

        fdt_begin(&b, "chosen");
            if (bootargs && bootargs[0]) fdt_prop_str(&b, "bootargs", bootargs);
            fdt_prop_str(&b, "stdout-path", "/serial@9000000");
            if (initrd_end > initrd_start) {
                fdt_prop_u64(&b, "linux,initrd-start", initrd_start);
                fdt_prop_u64(&b, "linux,initrd-end", initrd_end);
            }
        fdt_end(&b);
    fdt_end(&b);
    fdt_u32(&b, 9u); // FDT_END

    uint32_t off_struct = 56u;
    uint32_t sz_struct  = (uint32_t)(b.pos - off_struct);
    uint32_t off_strs   = off_struct + sz_struct;
    if (off_strs + b.str_len > max_len) return 0;
    memcpy(out + off_strs, b.strs, b.str_len);
    uint32_t total = (uint32_t)align4(off_strs + b.str_len);

    wr_be32(out + 0,  0xd00dfeedU);
    wr_be32(out + 4,  total);
    wr_be32(out + 8,  off_struct);
    wr_be32(out + 12, off_strs);
    wr_be32(out + 16, 40u); // off_mem_rsvmap
    wr_be32(out + 20, 17u); // version
    wr_be32(out + 24, 16u); // last_comp_version
    wr_be32(out + 28, 0u);  // boot_cpuid_phys
    wr_be32(out + 32, (uint32_t)b.str_len);
    wr_be32(out + 36, sz_struct);
    return total;
}

// Verified 112-byte 8-byte-aligned ARM64 selftest Guest payload
static const uint32_t kSelftestStub[28] = {
    0xd2b00403u, 0x58000262u, 0xf9000062u, 0xf9000460u,
    0x528002e4u, 0xb9001064u, 0xb900147fu, 0x580001e4u,
    0x58000205u, 0x58000226u, 0xf9001064u, 0xf9001465u,
    0xf9001866u, 0xd50b7e23u, 0xd5033f9fu, 0x52800100u,
    0x72b08000u, 0xd4000002u, 0x14000000u, 0xd503201fu,
    0x1337c0deu, 0xcafebabeu, 0x6c6c6548u, 0x7266206fu,
    0x47206d6fu, 0x61796e75u, 0x4c452068u, 0x000a2131u,
};

static int cmd_info(void) {
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = uke_hv_open(&conn);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "uke-vmm: open %s failed: 0x%x\n", UKE_GUNYAH_SERVICE_NAME, kr);
        return 1;
    }
    uke_hv_caps_t caps = {0};
    kr = uke_hv_get_caps(conn, &caps);
    uint64_t pool_bytes = 0, pool_chunks = 0, pool_in_use = 0;
    kern_return_t pkr = uke_hv_pool_control(conn, UKE_GUNYAH_POOL_QUERY,
                                            &pool_bytes, &pool_chunks, &pool_in_use);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "uke-vmm: GET_CAPS failed: 0x%x\n", kr);
        return 1;
    }
    printf("UkeGunyahService:\n");
    printf("  ready     = %llu (flags=0x%llx)\n",
           (unsigned long long)caps.ready, (unsigned long long)caps.flags);
    printf("  api_info  = 0x%016llx (v=%u, 64=%u, var=%u)\n",
           (unsigned long long)caps.api_info,
           (unsigned)(caps.api_info & 0x3fffULL),
           (unsigned)((caps.api_info >> 15) & 1ULL),
           (unsigned)((caps.api_info >> 56) & 0xffULL));
    printf("  flags0    = 0x%016llx\n", (unsigned long long)caps.flags0);
    printf("  self_vmid = %llu\n", (unsigned long long)caps.self_vmid);
    printf("  max_ram   = %llu MiB\n", (unsigned long long)(caps.max_ram >> 20));
    if (pkr == KERN_SUCCESS) {
        printf("  pool      = %llu MiB (%llu chunks, in_use=%llu)\n",
               (unsigned long long)(pool_bytes >> 20),
               (unsigned long long)pool_chunks,
               (unsigned long long)pool_in_use);
    }
    return 0;
}

static int cmd_pool(const char *arg) {
    uint64_t target_mb = UKE_GUNYAH_POOL_QUERY;
    if (arg && strcmp(arg, "status") != 0) {
        target_mb = strtoull(arg, NULL, 0);
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = uke_hv_open(&conn);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "uke-vmm: open %s failed: 0x%x\n", UKE_GUNYAH_SERVICE_NAME, kr);
        return 1;
    }
    uint64_t pool_bytes = 0, pool_chunks = 0, pool_in_use = 0;
    kr = uke_hv_pool_control(conn, target_mb, &pool_bytes, &pool_chunks, &pool_in_use);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "uke-vmm: POOL_CONTROL failed: 0x%x (pool=%llu MiB chunks=%llu in_use=%llu)\n",
                kr, (unsigned long long)(pool_bytes >> 20),
                (unsigned long long)pool_chunks, (unsigned long long)pool_in_use);
        return 1;
    }
    printf("Gunyah RAM pool: %llu MiB (%llu chunks, in_use=%llu)\n",
           (unsigned long long)(pool_bytes >> 20),
           (unsigned long long)pool_chunks,
           (unsigned long long)pool_in_use);
    return 0;
}

static uint8_t *read_file_all(const char *path, size_t *sz_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *sz_out = (size_t)sz;
    return buf;
}

typedef struct {
    uke_hv_vm_t         *vm;
    pl011_t              uart;
    uke_virtio_blk_dev_t  blk;
    uke_virtio_net_dev_t  net;
    uke_virtio_9p_dev_t  *p9;
    pthread_mutex_t       mmio_lock;
    uint32_t              ncpus;
    int                   interactive;
    int                   verbose_mmio;
    int                   has_doorbell;
    uint64_t              max_iters;
    volatile int          stop_all;
    uint64_t              doorbell_irqs;
    uint64_t              doorbell_errs;
    uint64_t              net_irqs;
    uint64_t              net_irq_errs;
    uint64_t              p9_irqs;
    uint64_t              p9_irq_errs;
} vmm_rt_t;

typedef struct {
    vmm_rt_t *rt;
    uint32_t  vcpu_idx;
    uint64_t  iters;
    uint64_t  mmio_r;
    uint64_t  mmio_w;
    uke_hv_vcpu_exit_t last_ex;
    kern_return_t last_kr;
} vcpu_worker_t;

static void vblk_raise_irq(void *ctx) {
    vmm_rt_t *rt = (vmm_rt_t *)ctx;
    if (!rt || !rt->vm || !rt->has_doorbell) return;
    int64_t herr = 0;
    kern_return_t kr = uke_hv_doorbell_ring(rt->vm,
                                            UKE_GUNYAH_BELL_BY_LABEL_BIT | UKE_VIRTIO_BLK_BELL_LABEL,
                                            1ULL, &herr);
    if (kr == KERN_SUCCESS && herr == 0) rt->doorbell_irqs++;
    else rt->doorbell_errs++;
}

static void vnet_raise_irq(void *ctx) {
    vmm_rt_t *rt = (vmm_rt_t *)ctx;
    if (!rt || !rt->vm || !rt->has_doorbell) return;
    int64_t herr = 0;
    kern_return_t kr = uke_hv_doorbell_ring(rt->vm,
                                            UKE_GUNYAH_BELL_BY_LABEL_BIT | UKE_VIRTIO_BLK_BELL_LABEL,
                                            1ULL, &herr);
    if (kr == KERN_SUCCESS && herr == 0) rt->net_irqs++;
    else rt->net_irq_errs++;
}

static void v9p_raise_irq(void *ctx) {
    vmm_rt_t *rt = (vmm_rt_t *)ctx;
    if (!rt || !rt->vm || !rt->has_doorbell) return;
    int64_t herr = 0;
    kern_return_t kr = uke_hv_doorbell_ring(rt->vm,
                                            UKE_GUNYAH_BELL_BY_LABEL_BIT | UKE_VIRTIO_BLK_BELL_LABEL,
                                            1ULL, &herr);
    if (kr == KERN_SUCCESS && herr == 0) rt->p9_irqs++;
    else rt->p9_irq_errs++;
}

static void *vnet_rx_thread_main(void *arg) {
    vmm_rt_t *rt = (vmm_rt_t *)arg;
    while (!g_stop_requested && !rt->stop_all) {
        if (!rt->net.active || rt->net.utun_fd < 0) {
            usleep(20000);
            continue;
        }
        struct pollfd pfd = { rt->net.utun_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 20);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            pthread_mutex_lock(&rt->mmio_lock);
            (void)uke_vnet_poll_rx(&rt->net);
            pthread_mutex_unlock(&rt->mmio_lock);
        }
    }
    return NULL;
}

static void *vcpu_worker_main(void *arg) {
    vcpu_worker_t *w = (vcpu_worker_t *)arg;
    vmm_rt_t *rt = w->rt;
    uint64_t in_d0 = 0, in_d1 = 0, in_d2 = 0;
    uke_hv_vcpu_exit_t ex = {0};
    kern_return_t kr = KERN_SUCCESS;

    while (!g_stop_requested && !rt->stop_all &&
           (rt->max_iters == 0 || w->iters < rt->max_iters)) {
        w->iters++;
        if (rt->ncpus > 1u) {
            kr = uke_hv_vcpu_run_ex(rt->vm, w->vcpu_idx, in_d0, in_d1, in_d2, &ex);
        } else {
            kr = uke_hv_vcpu_run(rt->vm, in_d0, in_d1, in_d2, &ex);
        }
        in_d0 = in_d1 = in_d2 = 0;
        if (kr != KERN_SUCCESS || ex.hyp_err != 0) break;

        if (ex.state == UKE_GUNYAH_VCPU_READY) {
            continue;
        } else if (ex.state == UKE_GUNYAH_VCPU_MMIO_WRITE) {
            w->mmio_w++;
            uint64_t addr = ex.d0, sz = ex.d1, val = ex.d2;
            if (rt->verbose_mmio && w->mmio_w <= 8) {
                fprintf(stderr, "  [vcpu%u mmio-w #%llu] addr=0x%llx sz=%llu val=0x%llx\n",
                        w->vcpu_idx, (unsigned long long)w->mmio_w, (unsigned long long)addr,
                        (unsigned long long)sz, (unsigned long long)val);
            }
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
            } else if (rt->interactive && addr >= PL011_BASE && addr < PL011_BASE + 0x100ULL) {
                uart8250_write(&rt->uart, (addr - PL011_BASE) >> 2, val);
            } else if (addr >= PL011_BASE && addr < PL011_BASE + PL011_SIZE) {
                pl011_write(&rt->uart, addr - PL011_BASE, val);
            } else if (addr >= UART8250_BASE && addr < UART8250_BASE + UART8250_SIZE) {
                uart8250_write(&rt->uart, addr - UART8250_BASE, val);
            }
            pthread_mutex_unlock(&rt->mmio_lock);
            continue;
        } else if (ex.state == UKE_GUNYAH_VCPU_MMIO_READ) {
            w->mmio_r++;
            uint64_t addr = ex.d0, sz = ex.d1;
            uint64_t rval = 0;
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
            } else if (rt->interactive && addr >= PL011_BASE && addr < PL011_BASE + 0x100ULL) {
                rval = uart8250_read(&rt->uart, (addr - PL011_BASE) >> 2);
            } else if (addr >= PL011_BASE && addr < PL011_BASE + PL011_SIZE) {
                rval = pl011_read(&rt->uart, addr - PL011_BASE);
            } else if (addr >= UART8250_BASE && addr < UART8250_BASE + UART8250_SIZE) {
                rval = uart8250_read(&rt->uart, addr - UART8250_BASE);
            }
            pthread_mutex_unlock(&rt->mmio_lock);
            if (rt->verbose_mmio && w->mmio_r <= 8) {
                fprintf(stderr, "  [vcpu%u mmio-r #%llu] addr=0x%llx sz=%llu -> 0x%llx\n",
                        w->vcpu_idx, (unsigned long long)w->mmio_r, (unsigned long long)addr,
                        (unsigned long long)sz, (unsigned long long)rval);
            }
            in_d0 = rval;
            continue;
        } else if (ex.state == UKE_GUNYAH_VCPU_SLEEPING || ex.state == UKE_GUNYAH_VCPU_BLOCKED) {
            if (w->vcpu_idx == 0) {
                pthread_mutex_lock(&rt->mmio_lock);
                pl011_poll_stdin(&rt->uart);
                pthread_mutex_unlock(&rt->mmio_lock);
            }
            usleep(1000);
            continue;
        } else if (ex.state == UKE_GUNYAH_VCPU_POWERED_OFF) {
            if (w->vcpu_idx == 0) {
                rt->stop_all = 1;
                break;
            }
            // Secondary vCPU starts powered off until PSCI CPU_ON; poll gently until woken or stop_all
            usleep(2000);
            continue;
        } else {
            if (w->vcpu_idx == 0) rt->stop_all = 1;
            break;
        }
    }
    w->last_ex = ex;
    w->last_kr = kr;
    return NULL;
}

static int run_vcpu_loop(uke_hv_vm_t *vm, uint64_t max_iters, int interactive, int verbose_mmio,
                         uint32_t ncpus, const char *disk_path, int enable_net,
                         const char *share_dir, const char *share_tag,
                         const char *console_sock, int has_doorbell) {
    vmm_rt_t rt;
    memset(&rt, 0, sizeof(rt));
    rt.vm = vm;
    rt.uart.cr = 0x301u;
    rt.uart.sock_listen_fd = -1;
    rt.uart.sock_client_fd = -1;
    rt.ncpus = (ncpus >= 1u && ncpus <= UKE_GUNYAH_MAX_VCPUS) ? ncpus : 1u;
    rt.interactive = interactive;
    rt.verbose_mmio = verbose_mmio;
    rt.has_doorbell = has_doorbell;
    rt.max_iters = max_iters;
    pthread_mutex_init(&rt.mmio_lock, NULL);

    if (console_sock && console_sock[0]) {
        signal(SIGPIPE, SIG_IGN);
        if (pl011_open_sock(&rt.uart, console_sock) == 0) {
            printf("    console-sock attached: %s (offline WSL-style direct attach)\n", console_sock);
            fflush(stdout);
        } else {
            fprintf(stderr, "uke-vmm: warning: failed to bind console-sock %s (errno=%d)\n",
                    console_sock, errno);
        }
    }

    void    *dma_va   = vm->ram_va ? vm->ram_va : vm->shm_va;
    uint64_t dma_ipa  = vm->ram_va ? vm->ipa_base : vm->shm_ipa;
    uint64_t dma_size = vm->ram_va ? vm->ram_size : vm->shm_size;

    if (disk_path && disk_path[0]) {
        if (uke_vblk_init(&rt.blk, disk_path, dma_va, dma_ipa, dma_size,
                          vblk_raise_irq, &rt) != 0) {
            fprintf(stderr, "uke-vmm: failed to open disk image %s\n", disk_path);
            pthread_mutex_destroy(&rt.mmio_lock);
            return 1;
        }
        printf("    virtio-blk attached: %s (%llu MiB, %llu sectors, %s, dma=%s, doorbell=%d)\n",
               disk_path,
               (unsigned long long)((rt.blk.capacity_sectors * 512ULL) >> 20),
               (unsigned long long)rt.blk.capacity_sectors,
               rt.blk.read_only ? "ro" : "rw",
               vm->ram_va ? "ram-direct" : "shm-pool",
               has_doorbell);
        fflush(stdout);
    }

    pthread_t net_tid;
    int net_thread_started = 0;
    if (enable_net) {
        if (uke_vnet_init(&rt.net, dma_va, dma_ipa, dma_size, vnet_raise_irq, &rt) != 0) {
            fprintf(stderr, "uke-vmm: warning: virtio-net utun init failed (need root on macOS)\n");
        } else {
            printf("    virtio-net attached: %s (guest 10.0.2.15/24 -> gw 10.0.2.2, doorbell=%d)\n",
                   rt.net.ifname, has_doorbell);
            fflush(stdout);
            pthread_create(&net_tid, NULL, vnet_rx_thread_main, &rt);
            net_thread_started = 1;
        }
    }

    if (share_dir && share_dir[0]) {
        rt.p9 = (uke_virtio_9p_dev_t *)calloc(1, sizeof(*rt.p9));
        if (!rt.p9 || uke_v9p_init(rt.p9, share_dir, share_tag, dma_va, dma_ipa, dma_size,
                                   v9p_raise_irq, &rt) != 0) {
            fprintf(stderr, "uke-vmm: warning: virtio-9p failed to open host dir %s\n", share_dir);
            free(rt.p9);
            rt.p9 = NULL;
        } else {
            printf("    virtio-9p attached: %s (tag=%s, doorbell=%d)\n",
                   rt.p9->root_dir, rt.p9->tag, has_doorbell);
            fflush(stdout);
        }
    }

    if (interactive && !(console_sock && console_sock[0])) {
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        setup_raw_tty();
    } else if (console_sock && console_sock[0]) {
        signal(SIGTERM, on_signal);
    }

    vcpu_worker_t workers[UKE_GUNYAH_MAX_VCPUS];
    pthread_t tids[UKE_GUNYAH_MAX_VCPUS];
    memset(workers, 0, sizeof(workers));
    for (uint32_t i = 0; i < rt.ncpus; ++i) {
        workers[i].rt = &rt;
        workers[i].vcpu_idx = i;
    }
    for (uint32_t i = 1; i < rt.ncpus; ++i) {
        pthread_create(&tids[i], NULL, vcpu_worker_main, &workers[i]);
    }

    vcpu_worker_main(&workers[0]);
    rt.stop_all = 1;

    for (uint32_t i = 1; i < rt.ncpus; ++i) {
        pthread_join(tids[i], NULL);
    }
    if (net_thread_started) {
        pthread_join(net_tid, NULL);
    }

    if (interactive && !(console_sock && console_sock[0])) restore_tty();
    pl011_close_sock(&rt.uart);
    uint64_t total_iters = 0, total_r = 0, total_w = 0;
    for (uint32_t i = 0; i < rt.ncpus; ++i) {
        total_iters += workers[i].iters;
        total_r += workers[i].mmio_r;
        total_w += workers[i].mmio_w;
    }
    printf("\n[4] vcpu_run done: kr=0x%x hyp_err=%lld state=%llu iters=%llu mmio_r=%llu mmio_w=%llu uart_tx=%llu d0=0x%llx d1=0x%llx d2=0x%llx\n",
           workers[0].last_kr, (long long)workers[0].last_ex.hyp_err,
           (unsigned long long)workers[0].last_ex.state,
           (unsigned long long)total_iters, (unsigned long long)total_r, (unsigned long long)total_w,
           (unsigned long long)rt.uart.tx_bytes,
           (unsigned long long)workers[0].last_ex.d0,
           (unsigned long long)workers[0].last_ex.d1,
           (unsigned long long)workers[0].last_ex.d2);
    if (rt.blk.active) {
        printf("    virtio-blk stats: reads=%llu writes=%llu flushes=%llu errs=%llu bell_irqs=%llu bell_errs=%llu\n",
               (unsigned long long)rt.blk.ops_read, (unsigned long long)rt.blk.ops_write,
               (unsigned long long)rt.blk.ops_flush, (unsigned long long)rt.blk.ops_err,
               (unsigned long long)rt.doorbell_irqs, (unsigned long long)rt.doorbell_errs);
        uke_vblk_close(&rt.blk);
    }
    if (rt.net.active) {
        printf("    virtio-net stats: tx=%llu rx=%llu arp=%llu drops=%llu net_irqs=%llu net_irq_errs=%llu\n",
               (unsigned long long)rt.net.tx_pkts, (unsigned long long)rt.net.rx_pkts,
               (unsigned long long)rt.net.arp_replies, (unsigned long long)rt.net.drops,
               (unsigned long long)rt.net_irqs, (unsigned long long)rt.net_irq_errs);
        uke_vnet_close(&rt.net);
    }
    if (rt.p9) {
        if (rt.p9->active) {
            printf("    virtio-9p stats: reqs=%llu reads=%llu writes=%llu errs=%llu p9_irqs=%llu p9_irq_errs=%llu\n",
                   (unsigned long long)rt.p9->stat_reqs, (unsigned long long)rt.p9->stat_reads,
                   (unsigned long long)rt.p9->stat_writes, (unsigned long long)rt.p9->stat_errs,
                   (unsigned long long)rt.p9_irqs, (unsigned long long)rt.p9_irq_errs);
            uke_v9p_close(rt.p9);
        }
        free(rt.p9);
        rt.p9 = NULL;
    }
    pthread_mutex_destroy(&rt.mmio_lock);
    return (workers[0].last_kr == KERN_SUCCESS) ? 0 : 1;
}

static int run_payload(const void *payload, size_t payload_len,
                       const void *dtb, size_t dtb_len,
                       const void *initrd, size_t initrd_len,
                       const char *bootargs,
                       uint64_t mem_mb, uint64_t shm_bytes_req, uint32_t ncpus,
                       const char *disk_path, int enable_net,
                       const char *share_dir, const char *share_tag,
                       const char *console_sock,
                       uint64_t max_iters,
                       int is_linux, int verbose_mmio) {
    uke_hv_vm_t vm;
    uint8_t *auto_fdt = NULL;
    int has_disk = (disk_path && disk_path[0]) ? 1 : 0;
    int has_9p   = (share_dir && share_dir[0]) ? 1 : 0;
    uint64_t ram_bytes = mem_mb * 1024ULL * 1024ULL;
    kern_return_t kr = kIOReturnNoMemory;
    if (shm_bytes_req > 0) {
        kr = uke_hv_vm_create(&vm, ram_bytes, shm_bytes_req, UKE_GUNYAH_DEFAULT_IPA_BASE);
    } else if (has_disk || enable_net || has_9p) {
        // Default 4 MiB SHM (2048 SWIOTLB slots) for high-throughput VirtIO; graceful fallback if fragmented
        static const uint64_t kShmLadder[4] = {
            4ULL * 1024ULL * 1024ULL,
            2ULL * 1024ULL * 1024ULL,
            1ULL * 1024ULL * 1024ULL,
            256ULL * 1024ULL
        };
        for (unsigned si = 0; si < 4u; ++si) {
            kr = uke_hv_vm_create(&vm, ram_bytes, kShmLadder[si], UKE_GUNYAH_DEFAULT_IPA_BASE);
            if (kr == KERN_SUCCESS) break;
        }
    } else {
        kr = uke_hv_vm_create(&vm, ram_bytes, UKE_GUNYAH_DEFAULT_SHM_SIZE, UKE_GUNYAH_DEFAULT_IPA_BASE);
    }
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "uke-vmm: CREATE_VM failed: 0x%x\n", kr);
        return 1;
    }
    printf("[1] VM created: vmid=%u ram=%llu MiB ipa=0x%llx shm_ipa=0x%llx (%llu B)\n",
           vm.vmid, (unsigned long long)(vm.ram_size >> 20),
           (unsigned long long)vm.ipa_base,
           (unsigned long long)vm.shm_ipa, (unsigned long long)vm.shm_size);

    kr = uke_hv_vm_map_shm(&vm);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "uke-vmm: map_shm failed: 0x%x\n", kr);
        goto cleanup;
    }
    printf("[2] SHM mapped in userspace: va=%p size=%llu\n",
           vm.shm_va, (unsigned long long)vm.shm_map_size);
    if (has_disk) {
        kern_return_t rkr = uke_hv_vm_map_ram(&vm);
        if (rkr == KERN_SUCCESS) {
            printf("    RAM mapped zero-copy: va=%p size=%llu MiB\n",
                   vm.ram_va, (unsigned long long)(vm.ram_map_size >> 20));
        } else {
            fprintf(stderr, "    warn: map_ram returned 0x%x (falling back to shm)\n", rkr);
        }
    }

    kr = uke_hv_vm_load(&vm, 0, payload, payload_len);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "uke-vmm: load payload (%zu B) failed: 0x%x\n", payload_len, kr);
        goto cleanup;
    }

    uint64_t initrd_start = 0, initrd_end = 0;
    uint64_t dtb_off = 0;

    if (is_linux) {
        // Place DTB in the top 1 MiB of Guest RAM; place initrd right below DTB (2 MiB aligned)
        dtb_off = vm.ram_size - 0x100000ULL;
        if (initrd && initrd_len > 0) {
            uint64_t rd_aligned = (initrd_len + 0xfffffULL) & ~0xfffffULL;
            if (dtb_off < rd_aligned + payload_len) {
                fprintf(stderr, "uke-vmm: RAM (%llu MiB) too small for Image (%zu B) + initrd (%zu B)\n",
                        (unsigned long long)(vm.ram_size >> 20), payload_len, initrd_len);
                kr = kIOReturnNoMemory;
                goto cleanup;
            }
            uint64_t rd_off = (dtb_off - rd_aligned) & ~0xfffULL;
            kr = uke_hv_vm_load(&vm, rd_off, initrd, initrd_len);
            if (kr != KERN_SUCCESS) {
                fprintf(stderr, "uke-vmm: load initrd failed: 0x%x\n", kr);
                goto cleanup;
            }
            initrd_start = vm.ipa_base + rd_off;
            initrd_end   = initrd_start + initrd_len;
            printf("    initrd loaded at IPA 0x%llx..0x%llx (%zu B)\n",
                   (unsigned long long)initrd_start, (unsigned long long)initrd_end, initrd_len);
        }
        if (!dtb) {
            auto_fdt = (uint8_t *)malloc(0x10000u);
            dtb_len = build_linux_fdt(auto_fdt, 0x10000u, vm.ipa_base, vm.ram_size,
                                      vm.shm_ipa, vm.shm_size,
                                      initrd_start, initrd_end, bootargs,
                                      ncpus, has_disk, enable_net, has_9p);
            dtb = auto_fdt;
        }
        kr = uke_hv_vm_load(&vm, dtb_off, dtb, dtb_len);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "uke-vmm: load Linux DTB failed: 0x%x\n", kr);
            goto cleanup;
        }
    } else if (dtb && dtb_len > 0) {
        dtb_off = (vm.ram_size >= 0x200000ULL) ? (vm.ram_size - 0x100000ULL) : 0x100000ULL;
        kr = uke_hv_vm_load(&vm, dtb_off, dtb, dtb_len);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "uke-vmm: load dtb failed: 0x%x\n", kr);
            goto cleanup;
        }
    }

    uint64_t err_stage = 0;
    kr = uke_hv_vm_start(&vm, dtb_off, dtb_len, 0, &err_stage);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "uke-vmm: START_VM failed: kr=0x%x stage=%llu err=%lld\n",
                kr, (unsigned long long)(err_stage >> 16),
                (long long)(int16_t)(err_stage & 0xffffu));
        goto cleanup;
    }
    uke_hv_vm_resources_t vmres = {0};
    uint32_t actual_vcpus = 1u;
    int has_doorbell = 0;
    if (uke_hv_get_vm_resources(&vm, &vmres) == KERN_SUCCESS) {
        if (vmres.vcpu_count >= 1u && vmres.vcpu_count <= UKE_GUNYAH_MAX_VCPUS) {
            actual_vcpus = (uint32_t)vmres.vcpu_count;
        }
        has_doorbell = (vmres.doorbell_tx_count > 0) ? 1 : 0;
    }
    printf("[3] VM started: vcpu_cap=0x%llx dtb_ipa=0x%llx shm_ipa=0x%llx (vcpus=%u bells=%llu)\n",
           (unsigned long long)vm.vcpu_cap,
           (unsigned long long)vm.dtb_ipa,
           (unsigned long long)vm.shm_ipa,
           actual_vcpus,
           (unsigned long long)vmres.doorbell_tx_count);
    if (is_linux) {
        printf("--- Entering Gunyah Linux console (press Ctrl-A then X to exit) ---\n");
        fflush(stdout);
    }

    run_vcpu_loop(&vm, max_iters, is_linux, verbose_mmio,
                  (ncpus < actual_vcpus) ? ncpus : actual_vcpus,
                  disk_path, enable_net, share_dir, share_tag, console_sock, has_doorbell);

    if (!is_linux && vm.shm_va) {
        __sync_synchronize();
        struct UkeGunyahShmConsole con;
        memcpy(&con, vm.shm_va, sizeof(con));
        printf("[5] SHM readback: magic=0x%016llx dtb_ipa=0x%016llx tx_len=%u status=%u\n",
               (unsigned long long)con.magic, (unsigned long long)con.dtb_ipa,
               con.tx_len, con.status);
        if (con.tx_len > 0 && con.tx_len <= sizeof(con.tx_buf)) {
            printf("    Guest console: %.*s", (int)con.tx_len, con.tx_buf);
            if (con.tx_buf[con.tx_len - 1] != '\n') putchar('\n');
        }
    }

cleanup:
    free(auto_fdt);
    {
        uint64_t mask = 0;
        int64_t last_err = 0;
        kern_return_t dkr = uke_hv_vm_destroy(&vm, &mask, &last_err);
        printf("[6] VM destroyed: kr=0x%x mask=0x%llx last_err=%lld\n",
               dkr, (unsigned long long)mask, (long long)last_err);
    }
    return (kr == KERN_SUCCESS) ? 0 : 1;
}

static int connect_console_sock(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) {
        close(fd);
        return -1;
    }
    strncpy(sa.sun_path, path, sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int cmd_send(const char *sock_path, const char *text) {
    int fd = connect_console_sock(sock_path);
    if (fd < 0) {
        fprintf(stderr, "uke-vmm: cannot connect to %s (errno=%d)\n", sock_path, errno);
        return 1;
    }
    size_t len = strlen(text);
    if (len > 0) (void)write(fd, text, len);
    (void)write(fd, "\n", 1);
    usleep(50000);
    close(fd);
    return 0;
}

static int cmd_attach(const char *sock_path) {
    signal(SIGPIPE, SIG_IGN);
    int fd = connect_console_sock(sock_path);
    if (fd < 0) {
        fprintf(stderr, "uke-vmm: cannot attach to %s (errno=%d)\n", sock_path, errno);
        return 1;
    }
    setup_raw_tty();
    // Wake shell prompt immediately on attach
    (void)write(fd, "\r", 1);

    struct pollfd pfds[2];
    pfds[0].fd = STDIN_FILENO;
    pfds[0].events = POLLIN;
    pfds[1].fd = fd;
    pfds[1].events = POLLIN;

    uint8_t buf[1024];
    int detached = 0;
    while (!g_stop_requested && !detached) {
        int pr = poll(pfds, 2, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n <= 0) break;
            (void)write(STDOUT_FILENO, buf, (size_t)n);
        }
        if (pfds[0].revents & POLLIN) {
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n <= 0) break;
            for (ssize_t i = 0; i < n; ++i) {
                if (buf[i] == 0x1d) { // Ctrl-] -> detach to macOS (VM keeps running)
                    detached = 1;
                    break;
                }
                (void)write(fd, &buf[i], 1);
            }
        }
    }
    restore_tty();
    close(fd);
    if (detached) {
        fprintf(stderr, "\r\n[uke-linux detached — VM still running in background; run 'uke-linux' to re-attach or 'uke-linux stop' to power off]\n");
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "info") == 0) {
        return cmd_info();
    }
    if (strcmp(argv[1], "pool") == 0) {
        return cmd_pool((argc >= 3) ? argv[2] : "status");
    }
    if (strcmp(argv[1], "attach") == 0 && argc >= 3) {
        return cmd_attach(argv[2]);
    }
    if (strcmp(argv[1], "send") == 0 && argc >= 4) {
        return cmd_send(argv[2], argv[3]);
    }
    if (strcmp(argv[1], "selftest") == 0) {
        return run_payload(kSelftestStub, sizeof(kSelftestStub), NULL, 0, NULL, 0, NULL, 2, 0, 1, NULL, 0, NULL, NULL, NULL, 32, 0, 0);
    }
    if ((strcmp(argv[1], "run") == 0 || strcmp(argv[1], "linux") == 0) && argc >= 3) {
        int is_linux = (strcmp(argv[1], "linux") == 0);
        const char *img_path = argv[2];
        const char *dtb_path = NULL;
        const char *initrd_path = NULL;
        const char *disk_path = NULL;
        const char *share_dir = NULL;
        const char *share_tag = "hostshare";
        const char *console_sock = NULL;
        char share_dir_buf[PATH_MAX];
        char share_tag_buf[64];
        const char *cmdline = "earlycon=uart8250,mmio32,0x09000000 console=ttyS0,115200n8 rdinit=/init";
        uint64_t mem_mb = is_linux ? 64 : 2;
        uint64_t shm_bytes_req = 0;
        uint32_t ncpus = 1u;
        int enable_net = 0;
        uint64_t max_iters = is_linux ? 0 : 64;
        int verbose_mmio = is_linux ? 0 : 1;

        for (int i = 3; i < argc; ++i) {
            if (strcmp(argv[i], "--mem-mb") == 0 && i + 1 < argc) {
                mem_mb = strtoull(argv[++i], NULL, 0);
            } else if (strcmp(argv[i], "--shm-mb") == 0 && i + 1 < argc) {
                shm_bytes_req = strtoull(argv[++i], NULL, 0) * 1024ULL * 1024ULL;
            } else if (strcmp(argv[i], "--shm-kb") == 0 && i + 1 < argc) {
                shm_bytes_req = strtoull(argv[++i], NULL, 0) * 1024ULL;
            } else if (strcmp(argv[i], "--cpus") == 0 && i + 1 < argc) {
                ncpus = (uint32_t)strtoul(argv[++i], NULL, 0);
            } else if (strcmp(argv[i], "--disk") == 0 && i + 1 < argc) {
                disk_path = argv[++i];
            } else if (strcmp(argv[i], "--net") == 0) {
                enable_net = 1;
            } else if (strcmp(argv[i], "--share") == 0 && i + 1 < argc) {
                const char *spec = argv[++i];
                const char *colon = strchr(spec, ':');
                if (colon && colon[1]) {
                    size_t dlen = (size_t)(colon - spec);
                    if (dlen >= sizeof(share_dir_buf)) dlen = sizeof(share_dir_buf) - 1;
                    memcpy(share_dir_buf, spec, dlen);
                    share_dir_buf[dlen] = '\0';
                    snprintf(share_tag_buf, sizeof(share_tag_buf), "%s", colon + 1);
                    share_dir = share_dir_buf;
                    share_tag = share_tag_buf;
                } else {
                    share_dir = spec;
                }
            } else if (strcmp(argv[i], "--dtb") == 0 && i + 1 < argc) {
                dtb_path = argv[++i];
            } else if (strcmp(argv[i], "--initrd") == 0 && i + 1 < argc) {
                initrd_path = argv[++i];
            } else if (strcmp(argv[i], "--cmdline") == 0 && i + 1 < argc) {
                cmdline = argv[++i];
            } else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
                max_iters = strtoull(argv[++i], NULL, 0);
            } else if (strcmp(argv[i], "--console-sock") == 0 && i + 1 < argc) {
                console_sock = argv[++i];
            } else if (strcmp(argv[i], "--verbose-mmio") == 0) {
                verbose_mmio = 1;
            }
        }
        size_t img_len = 0, dtb_len = 0, rd_len = 0;
        uint8_t *img = read_file_all(img_path, &img_len);
        if (!img) { fprintf(stderr, "uke-vmm: cannot read %s\n", img_path); return 1; }
        uint8_t *dtb = dtb_path ? read_file_all(dtb_path, &dtb_len) : NULL;
        uint8_t *rd  = initrd_path ? read_file_all(initrd_path, &rd_len) : NULL;
        if (dtb_path && !dtb) { fprintf(stderr, "uke-vmm: cannot read %s\n", dtb_path); free(img); return 1; }
        if (initrd_path && !rd) { fprintf(stderr, "uke-vmm: cannot read %s\n", initrd_path); free(img); free(dtb); return 1; }

        int rc = run_payload(img, img_len, dtb, dtb_len, rd, rd_len, cmdline,
                             mem_mb, shm_bytes_req, ncpus, disk_path, enable_net,
                             share_dir, share_tag, console_sock, max_iters, is_linux, verbose_mmio);
        free(img); free(dtb); free(rd);
        return rc;
    }
    fprintf(stderr,
            "Usage:\n"
            "  %s info\n"
            "  %s pool [status|0|2..512]\n"
            "  %s attach <console.sock>\n"
            "  %s send <console.sock> <cmd>\n"
            "  %s selftest\n"
            "  %s run <payload.bin> [--mem-mb N] [--dtb file.dtb] [--iters N]\n"
            "  %s linux <Image> [--initrd initramfs.cpio.gz] [--mem-mb 64..2048] [--cpus 1..4] [--disk rootfs.img] [--net] [--share dir[:tag]] [--console-sock path] [--shm-kb N | --shm-mb N] [--cmdline \"...\"]\n",
            argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0]);
    return 1;
}
