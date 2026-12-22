// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared minimal Flattened Device Tree (FDT) builder for ARM64 Linux guests
// on Qualcomm SM7675 Gunyah EL2 (used by both uke-vmm and libGunyahVZ).
#ifndef UKE_FDT_H
#define UKE_FDT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../kext/UkeGunyahAbi.h"
#include "virtio_blk.h"
#include "virtio_net.h"
#include "virtio_9p.h"
#include "virtio_vsock.h"
#include "virtio_gpu.h"

static inline void uke_fdt_wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8)  & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

static inline size_t uke_fdt_align4(size_t v) { return (v + 3u) & ~3u; }

typedef struct {
    uint8_t *buf;
    size_t   pos;
    size_t   cap;
    char     strs[1024];
    size_t   str_len;
} uke_fdt_builder_t;

static inline uint32_t uke_fdt_add_str(uke_fdt_builder_t *b, const char *s) {
    size_t n = strlen(s) + 1;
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

static inline void uke_fdt_u32(uke_fdt_builder_t *b, uint32_t v) {
    if (b->pos + 4 <= b->cap) uke_fdt_wr_be32(b->buf + b->pos, v);
    b->pos += 4;
}

static inline void uke_fdt_begin(uke_fdt_builder_t *b, const char *name) {
    uke_fdt_u32(b, 1u); // FDT_BEGIN_NODE
    size_t n = strlen(name) + 1;
    size_t pad = uke_fdt_align4(n);
    if (b->pos + pad <= b->cap) {
        memset(b->buf + b->pos, 0, pad);
        memcpy(b->buf + b->pos, name, n);
    }
    b->pos += pad;
}

static inline void uke_fdt_end(uke_fdt_builder_t *b) { uke_fdt_u32(b, 2u); }

static inline void uke_fdt_prop(uke_fdt_builder_t *b, const char *name,
                                const void *val, uint32_t len) {
    uint32_t soff = uke_fdt_add_str(b, name);
    uke_fdt_u32(b, 3u); // FDT_PROP
    uke_fdt_u32(b, len);
    uke_fdt_u32(b, soff);
    size_t pad = uke_fdt_align4(len);
    if (b->pos + pad <= b->cap) {
        memset(b->buf + b->pos, 0, pad);
        if (len > 0) memcpy(b->buf + b->pos, val, len);
    }
    b->pos += pad;
}

static inline void uke_fdt_prop_u32(uke_fdt_builder_t *b, const char *name, uint32_t v) {
    uint8_t d[4];
    uke_fdt_wr_be32(d, v);
    uke_fdt_prop(b, name, d, 4);
}

static inline void uke_fdt_prop_u64(uke_fdt_builder_t *b, const char *name, uint64_t v) {
    uint8_t d[8];
    uke_fdt_wr_be32(d + 0, (uint32_t)(v >> 32));
    uke_fdt_wr_be32(d + 4, (uint32_t)(v & 0xffffffffu));
    uke_fdt_prop(b, name, d, 8);
}

static inline void uke_fdt_prop_reg2x2(uke_fdt_builder_t *b, const char *name,
                                       uint64_t addr, uint64_t sz) {
    uint8_t d[16];
    uke_fdt_wr_be32(d + 0,  (uint32_t)(addr >> 32));
    uke_fdt_wr_be32(d + 4,  (uint32_t)(addr & 0xffffffffu));
    uke_fdt_wr_be32(d + 8,  (uint32_t)(sz >> 32));
    uke_fdt_wr_be32(d + 12, (uint32_t)(sz & 0xffffffffu));
    uke_fdt_prop(b, name, d, 16);
}

static inline void uke_fdt_prop_str(uke_fdt_builder_t *b, const char *name, const char *s) {
    uke_fdt_prop(b, name, s, (uint32_t)(strlen(s) + 1));
}

static inline size_t uke_build_linux_fdt(uint8_t *out, size_t max_len,
                                         uint64_t ipa_base, uint64_t ram_size,
                                         uint64_t shm_ipa, uint64_t shm_size,
                                         uint64_t initrd_start, uint64_t initrd_end,
                                         uint64_t uart_base, const char *bootargs,
                                         uint32_t ncpus, int has_disk,
                                         int has_net, int has_9p, int has_vsock,
                                         int has_gpu) {
    if (max_len < 4096) return 0;
    if (ncpus < 1u) ncpus = 1u;
    if (ncpus > UKE_GUNYAH_MAX_VCPUS) ncpus = UKE_GUNYAH_MAX_VCPUS;
    int has_virtio = (has_disk || has_net || has_9p || has_vsock || has_gpu) ? 1 : 0;
    memset(out, 0, max_len);
    uke_fdt_builder_t b = {out, 56u, max_len, {0}, 0};

    uke_fdt_begin(&b, "");
        uke_fdt_prop_u32(&b, "#address-cells", 2u);
        uke_fdt_prop_u32(&b, "#size-cells", 2u);
        uke_fdt_prop_str(&b, "compatible", "linux,dummy-virt");
        uke_fdt_prop_u32(&b, "interrupt-parent", 1u);

        uke_fdt_begin(&b, "memory");
            uke_fdt_prop_str(&b, "device_type", "memory");
            uke_fdt_prop_reg2x2(&b, "reg", ipa_base, has_virtio ? (ram_size + shm_size) : ram_size);
        uke_fdt_end(&b);

        uke_fdt_begin(&b, "interrupt-controller");
            uke_fdt_prop_u32(&b, "phandle", 1u);
            uke_fdt_prop_str(&b, "compatible", "arm,gic-v3");
            uke_fdt_prop(&b, "interrupt-controller", NULL, 0);
            uke_fdt_prop_u32(&b, "#interrupt-cells", 3u);
        uke_fdt_end(&b);

        uke_fdt_begin(&b, "cpus");
            uke_fdt_prop_u32(&b, "#address-cells", 1u);
            uke_fdt_prop_u32(&b, "#size-cells", 0u);
            for (uint32_t ci = 0; ci < ncpus; ++ci) {
                char cname[16];
                snprintf(cname, sizeof(cname), "cpu@%u", ci);
                uke_fdt_begin(&b, cname);
                    uke_fdt_prop_str(&b, "device_type", "cpu");
                    uke_fdt_prop_str(&b, "compatible", "arm,armv8");
                    uke_fdt_prop_u32(&b, "reg", ci);
                    uke_fdt_prop_str(&b, "enable-method", "psci");
                uke_fdt_end(&b);
            }
        uke_fdt_end(&b);

        uke_fdt_begin(&b, "timer");
            uke_fdt_prop_str(&b, "compatible", "arm,armv8-timer");
            uint8_t tirq[48];
            const uint32_t tvals[12] = {
                1u, 13u, 0xf04u,
                1u, 14u, 0xf04u,
                1u, 11u, 0xf04u,
                1u, 10u, 0xf04u,
            };
            for (int ti = 0; ti < 12; ++ti) uke_fdt_wr_be32(tirq + ti * 4, tvals[ti]);
            uke_fdt_prop(&b, "interrupts", tirq, sizeof(tirq));
            uke_fdt_prop(&b, "always-on", NULL, 0);
        uke_fdt_end(&b);

        uke_fdt_begin(&b, "psci");
            uke_fdt_prop_str(&b, "compatible", "arm,psci-1.0");
            uke_fdt_prop_str(&b, "method", "hvc");
        uke_fdt_end(&b);

        char serial_name[32];
        snprintf(serial_name, sizeof(serial_name), "serial@%llx", (unsigned long long)uart_base);
        uke_fdt_begin(&b, serial_name);
            uke_fdt_prop_str(&b, "compatible", "ns16550a");
            uke_fdt_prop_reg2x2(&b, "reg", uart_base, 0x100ULL);
            uke_fdt_prop_u32(&b, "reg-shift", 2u);
            uke_fdt_prop_u32(&b, "reg-io-width", 4u);
            uke_fdt_prop_u32(&b, "clock-frequency", 1843200u);
            uke_fdt_prop_str(&b, "status", "okay");
        uke_fdt_end(&b);

        if (has_disk) {
            uke_fdt_begin(&b, "virtio_mmio@a000000");
                uke_fdt_prop_str(&b, "compatible", "virtio,mmio");
                uke_fdt_prop_reg2x2(&b, "reg", UKE_VIRTIO_BLK_BASE, UKE_VIRTIO_BLK_SIZE);
                uint8_t virq[12];
                uke_fdt_wr_be32(virq + 0, 0u);
                uke_fdt_wr_be32(virq + 4, UKE_VIRTIO_BLK_SPI);
                uke_fdt_wr_be32(virq + 8, 1u);
                uke_fdt_prop(&b, "interrupts", virq, sizeof(virq));
                uke_fdt_prop_u32(&b, "memory-region", 2u);
                uke_fdt_prop(&b, "dma-coherent", NULL, 0);
            uke_fdt_end(&b);
        }

        if (has_net) {
            uke_fdt_begin(&b, "virtio_mmio@a000200");
                uke_fdt_prop_str(&b, "compatible", "virtio,mmio");
                uke_fdt_prop_reg2x2(&b, "reg", UKE_VIRTIO_NET_BASE, UKE_VIRTIO_NET_SIZE);
                uint8_t nirq[12];
                uke_fdt_wr_be32(nirq + 0, 0u);
                uke_fdt_wr_be32(nirq + 4, UKE_VIRTIO_BLK_SPI); // Shared VirtIO SPI 16 (IRQF_SHARED)
                uke_fdt_wr_be32(nirq + 8, 1u);
                uke_fdt_prop(&b, "interrupts", nirq, sizeof(nirq));
                uke_fdt_prop_u32(&b, "memory-region", 2u);
                uke_fdt_prop(&b, "dma-coherent", NULL, 0);
            uke_fdt_end(&b);
        }

        if (has_9p) {
            uke_fdt_begin(&b, "virtio_mmio@a000400");
                uke_fdt_prop_str(&b, "compatible", "virtio,mmio");
                uke_fdt_prop_reg2x2(&b, "reg", UKE_VIRTIO_9P_BASE, UKE_VIRTIO_9P_SIZE);
                uint8_t pirq[12];
                uke_fdt_wr_be32(pirq + 0, 0u);
                uke_fdt_wr_be32(pirq + 4, UKE_VIRTIO_BLK_SPI); // Shared VirtIO SPI 16 (IRQF_SHARED)
                uke_fdt_wr_be32(pirq + 8, 1u);
                uke_fdt_prop(&b, "interrupts", pirq, sizeof(pirq));
                uke_fdt_prop_u32(&b, "memory-region", 2u);
                uke_fdt_prop(&b, "dma-coherent", NULL, 0);
            uke_fdt_end(&b);
        }

        if (has_vsock) {
            uke_fdt_begin(&b, "virtio_mmio@a000600");
                uke_fdt_prop_str(&b, "compatible", "virtio,mmio");
                uke_fdt_prop_reg2x2(&b, "reg", UKE_VIRTIO_VSOCK_BASE, UKE_VIRTIO_VSOCK_SIZE);
                uint8_t sirq[12];
                uke_fdt_wr_be32(sirq + 0, 0u);
                uke_fdt_wr_be32(sirq + 4, UKE_VIRTIO_BLK_SPI); // Shared VirtIO SPI 16 (IRQF_SHARED)
                uke_fdt_wr_be32(sirq + 8, 1u);
                uke_fdt_prop(&b, "interrupts", sirq, sizeof(sirq));
                uke_fdt_prop_u32(&b, "memory-region", 2u);
                uke_fdt_prop(&b, "dma-coherent", NULL, 0);
            uke_fdt_end(&b);
        }

        if (has_gpu) {
            uke_fdt_begin(&b, "virtio_mmio@a000800");
                uke_fdt_prop_str(&b, "compatible", "virtio,mmio");
                uke_fdt_prop_reg2x2(&b, "reg", UKE_VIRTIO_GPU_BASE, UKE_VIRTIO_GPU_SIZE);
                uint8_t girq[12];
                uke_fdt_wr_be32(girq + 0, 0u);
                uke_fdt_wr_be32(girq + 4, UKE_VIRTIO_BLK_SPI); // Shared VirtIO SPI 16 (IRQF_SHARED)
                uke_fdt_wr_be32(girq + 8, 1u);
                uke_fdt_prop(&b, "interrupts", girq, sizeof(girq));
                uke_fdt_prop_u32(&b, "memory-region", 2u);
                uke_fdt_prop(&b, "dma-coherent", NULL, 0);
            uke_fdt_end(&b);
        }

        uke_fdt_begin(&b, "gunyah-vm-config");
            uke_fdt_prop_str(&b, "image-name", "uke-linux");
            uke_fdt_prop_str(&b, "vm-type", "aarch64-guest");
            uke_fdt_prop_str(&b, "os-type", "linux");
            uke_fdt_prop_u64(&b, "kernel-entry-offset", 0ULL);
            uke_fdt_begin(&b, "memory");
                uke_fdt_prop_u32(&b, "#address-cells", 2u);
                uke_fdt_prop_u32(&b, "#size-cells", 2u);
                uke_fdt_prop_u64(&b, "base-address", ipa_base);
                uke_fdt_prop_u64(&b, "size-min", ram_size);
                uke_fdt_prop_u64(&b, "size-max", ram_size);
            uke_fdt_end(&b);
            uke_fdt_begin(&b, "interrupts");
                uke_fdt_prop_u32(&b, "config", 1u);
            uke_fdt_end(&b);
            uke_fdt_begin(&b, "vcpus");
                uke_fdt_prop_str(&b, "affinity", "proxy");
                uke_fdt_prop_str(&b, "config", "/cpus");
                uke_fdt_prop_u32(&b, "sched-timeslice", 5000u);
                uke_fdt_prop_u32(&b, "sched-priority", 0xffffffffu);
            uke_fdt_end(&b);
            if (has_virtio) {
                // Single shared Doorbell (SPI 16) keeps VM_GET_HYP_RESOURCES <= 240 B RM frame.
                uke_fdt_begin(&b, "vdevices");
                    uke_fdt_prop_str(&b, "generate", "/hypervisor");
                    uke_fdt_begin(&b, "bell-10");
                        uke_fdt_prop_str(&b, "vdevice-type", "doorbell");
                        uke_fdt_prop_str(&b, "generate", "/hypervisor/bell-10");
                        uke_fdt_prop_u32(&b, "label", UKE_VIRTIO_BLK_BELL_LABEL);
                        uke_fdt_prop(&b, "peer-default", NULL, 0);
                        uke_fdt_prop(&b, "source-can-clear", NULL, 0);
                        uint8_t birq[12];
                        uke_fdt_wr_be32(birq + 0, 0u);
                        uke_fdt_wr_be32(birq + 4, UKE_VIRTIO_BLK_SPI);
                        uke_fdt_wr_be32(birq + 8, 1u);
                        uke_fdt_prop(&b, "interrupts", birq, sizeof(birq));
                    uke_fdt_end(&b);
                uke_fdt_end(&b);
            }
        uke_fdt_end(&b);

        uke_fdt_begin(&b, "reserved-memory");
            uke_fdt_prop_u32(&b, "#address-cells", 2u);
            uke_fdt_prop_u32(&b, "#size-cells", 2u);
            uke_fdt_prop(&b, "ranges", NULL, 0);
            char shm_name[32];
            snprintf(shm_name, sizeof(shm_name), "shm@%llx", (unsigned long long)shm_ipa);
            uke_fdt_begin(&b, shm_name);
                if (has_virtio) {
                    uke_fdt_prop_u32(&b, "phandle", 2u);
                    uke_fdt_prop_str(&b, "compatible", "restricted-dma-pool");
                }
                uke_fdt_prop_u32(&b, "qcom,label", UKE_GUNYAH_SHM_LABEL);
                uke_fdt_prop_reg2x2(&b, "reg", shm_ipa, shm_size);
            uke_fdt_end(&b);
        uke_fdt_end(&b);

        char stdout_path[48];
        snprintf(stdout_path, sizeof(stdout_path), "/serial@%llx", (unsigned long long)uart_base);
        uke_fdt_begin(&b, "chosen");
            if (bootargs && bootargs[0]) uke_fdt_prop_str(&b, "bootargs", bootargs);
            uke_fdt_prop_str(&b, "stdout-path", stdout_path);
            if (initrd_end > initrd_start) {
                uke_fdt_prop_u64(&b, "linux,initrd-start", initrd_start);
                uke_fdt_prop_u64(&b, "linux,initrd-end", initrd_end);
            }
        uke_fdt_end(&b);
    uke_fdt_end(&b);
    uke_fdt_u32(&b, 9u); // FDT_END

    uint32_t off_struct = 56u;
    uint32_t sz_struct  = (uint32_t)(b.pos - off_struct);
    uint32_t off_strs   = off_struct + sz_struct;
    if (off_strs + b.str_len > max_len) return 0;
    memcpy(out + off_strs, b.strs, b.str_len);
    uint32_t total = (uint32_t)uke_fdt_align4(off_strs + b.str_len);

    uke_fdt_wr_be32(out + 0,  0xd00dfeedU);
    uke_fdt_wr_be32(out + 4,  total);
    uke_fdt_wr_be32(out + 8,  off_struct);
    uke_fdt_wr_be32(out + 12, off_strs);
    uke_fdt_wr_be32(out + 16, 40u); // off_mem_rsvmap
    uke_fdt_wr_be32(out + 20, 17u); // version
    uke_fdt_wr_be32(out + 24, 16u); // last_comp_version
    uke_fdt_wr_be32(out + 28, 0u);  // boot_cpuid_phys
    uke_fdt_wr_be32(out + 32, (uint32_t)b.str_len);
    uke_fdt_wr_be32(out + 36, sz_struct);
    return total;
}

#endif // UKE_FDT_H
