// SPDX-License-Identifier: BSD-2-Clause-Patent
// Self-contained VirtIO-MMIO v2 (modern) + VirtIO-BLK backend for uke-vmm on SM7675 Gunyah.
// Uses zero-copy MEM_SHARE DMA pool (`shared-dma-pool` in Guest FDT) and optional Gunyah Doorbell IRQ.
#ifndef UKE_VIRTIO_BLK_H
#define UKE_VIRTIO_BLK_H

#include <fcntl.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define UKE_VIRTIO_BLK_BASE        0x0a000000ULL
#define UKE_VIRTIO_BLK_SIZE        0x00000200ULL
#define UKE_VIRTIO_BLK_SPI         16u
#define UKE_VIRTIO_BLK_BELL_LABEL  0x424c4b30u // "BLK0"

#define VIRTIO_MMIO_MAGIC_VAL      0x74726976u // "virt"
#define VIRTIO_MMIO_VERSION_MODERN 2u
#define VIRTIO_MMIO_VENDOR_UKE     0x554b4531u // "UKE1"
#define VIRTIO_DEV_ID_BLK          2u

// VirtIO-MMIO v2 register offsets
#define VMMIO_MAGIC_VALUE          0x000u
#define VMMIO_VERSION              0x004u
#define VMMIO_DEVICE_ID            0x008u
#define VMMIO_VENDOR_ID            0x00cu
#define VMMIO_DEVICE_FEATURES      0x010u
#define VMMIO_DEVICE_FEATURES_SEL  0x014u
#define VMMIO_DRIVER_FEATURES      0x020u
#define VMMIO_DRIVER_FEATURES_SEL  0x024u
#define VMMIO_QUEUE_SEL            0x030u
#define VMMIO_QUEUE_NUM_MAX        0x034u
#define VMMIO_QUEUE_NUM            0x038u
#define VMMIO_QUEUE_READY          0x044u
#define VMMIO_QUEUE_NOTIFY         0x050u
#define VMMIO_INTERRUPT_STATUS     0x060u
#define VMMIO_INTERRUPT_ACK        0x064u
#define VMMIO_STATUS               0x070u
#define VMMIO_QUEUE_DESC_LOW       0x080u
#define VMMIO_QUEUE_DESC_HIGH      0x084u
#define VMMIO_QUEUE_AVAIL_LOW      0x090u
#define VMMIO_QUEUE_AVAIL_HIGH     0x094u
#define VMMIO_QUEUE_USED_LOW       0x0a0u
#define VMMIO_QUEUE_USED_HIGH      0x0a4u
#define VMMIO_CONFIG_GENERATION    0x0fcu
#define VMMIO_CONFIG_BASE          0x100u

// VirtIO feature bits
#define VIRTIO_BLK_F_SIZE_MAX      (1ULL << 1)
#define VIRTIO_BLK_F_SEG_MAX       (1ULL << 2)
#define VIRTIO_BLK_F_BLK_SIZE      (1ULL << 6)
#define VIRTIO_BLK_F_FLUSH         (1ULL << 9)
#define VIRTIO_F_VERSION_1         (1ULL << 32)
#define VIRTIO_F_ACCESS_PLATFORM   (1ULL << 33)

// VirtIO-BLK request types & statuses
#define VIRTIO_BLK_T_IN            0u
#define VIRTIO_BLK_T_OUT           1u
#define VIRTIO_BLK_T_FLUSH         4u
#define VIRTIO_BLK_T_GET_ID        8u

#define VIRTIO_BLK_S_OK            0u
#define VIRTIO_BLK_S_IOERR         1u
#define VIRTIO_BLK_S_UNSUPP        2u

#define VIRTQ_DESC_F_NEXT          1u
#define VIRTQ_DESC_F_WRITE         2u
#define UKE_VIRTQ_MAX_SIZE         64u

struct uke_virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct uke_virtq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct uke_virtio_blk_req_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

typedef void (*uke_virtio_irq_fn)(void *ctx);

typedef struct {
    int       active;
    int       fd;
    int       read_only;
    uint64_t  capacity_sectors;

    // Shared DMA pool (MEM_SHARE)
    uint8_t  *shm_va;
    uint64_t  shm_ipa;
    uint64_t  shm_size;

    // VirtIO-MMIO state
    uint64_t  device_features;
    uint64_t  driver_features;
    uint32_t  device_features_sel;
    uint32_t  driver_features_sel;
    uint32_t  queue_sel;
    uint32_t  status;
    uint32_t  interrupt_status;

    // Single request queue (queue 0)
    uint32_t  q_num;
    uint32_t  q_ready;
    uint64_t  q_desc_ipa;
    uint64_t  q_avail_ipa;
    uint64_t  q_used_ipa;
    uint16_t  q_last_avail_idx;

    // IRQ callback (Gunyah doorbell)
    uke_virtio_irq_fn raise_irq;
    void     *irq_ctx;

    // Stats
    uint64_t  ops_read;
    uint64_t  ops_write;
    uint64_t  ops_flush;
    uint64_t  ops_err;
} uke_virtio_blk_dev_t;

static inline void *uke_vblk_gpa_to_va(const uke_virtio_blk_dev_t *d, uint64_t ipa, uint64_t len) {
    if (!d || !d->shm_va || len == 0 || ipa < d->shm_ipa) return NULL;
    uint64_t off = ipa - d->shm_ipa;
    if (off > d->shm_size || len > d->shm_size - off) return NULL;
    return d->shm_va + off;
}

static inline void uke_vblk_reset(uke_virtio_blk_dev_t *d) {
    d->driver_features = 0;
    d->device_features_sel = 0;
    d->driver_features_sel = 0;
    d->queue_sel = 0;
    d->status = 0;
    d->interrupt_status = 0;
    d->q_num = 0;
    d->q_ready = 0;
    d->q_desc_ipa = 0;
    d->q_avail_ipa = 0;
    d->q_used_ipa = 0;
    d->q_last_avail_idx = 0;
}

static inline int uke_vblk_init(uke_virtio_blk_dev_t *d, const char *path,
                                void *shm_va, uint64_t shm_ipa, uint64_t shm_size,
                                uke_virtio_irq_fn raise_irq, void *irq_ctx) {
    memset(d, 0, sizeof(*d));
    d->fd = -1;
    if (!path || !path[0]) return 0;

    int fd = open(path, O_RDWR);
    int ro = 0;
    if (fd < 0) {
        fd = open(path, O_RDONLY);
        ro = 1;
    }
    if (fd < 0) return -1;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 512) {
        close(fd);
        return -1;
    }
    d->active = 1;
    d->fd = fd;
    d->read_only = ro;
    d->capacity_sectors = (uint64_t)st.st_size / 512ULL;
    d->shm_va = (uint8_t *)shm_va;
    d->shm_ipa = shm_ipa;
    d->shm_size = shm_size;
    d->device_features = VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM |
                         VIRTIO_BLK_F_BLK_SIZE |
                         VIRTIO_BLK_F_SIZE_MAX | VIRTIO_BLK_F_SEG_MAX |
                         VIRTIO_BLK_F_FLUSH;
    d->raise_irq = raise_irq;
    d->irq_ctx = irq_ctx;
    return 0;
}

static inline void uke_vblk_close(uke_virtio_blk_dev_t *d) {
    if (d && d->fd >= 0) {
        fsync(d->fd);
        close(d->fd);
        d->fd = -1;
    }
    if (d) d->active = 0;
}

static inline void uke_vblk_process_queue(uke_virtio_blk_dev_t *d) {
    if (!d->active || !d->q_ready || d->q_num == 0 || d->q_num > UKE_VIRTQ_MAX_SIZE) return;

    const uint64_t desc_bytes  = (uint64_t)d->q_num * sizeof(struct uke_virtq_desc);
    const uint64_t avail_bytes = 6ULL + (uint64_t)d->q_num * 2ULL;
    const uint64_t used_bytes  = 6ULL + (uint64_t)d->q_num * sizeof(struct uke_virtq_used_elem);

    const struct uke_virtq_desc *descs =
        (const struct uke_virtq_desc *)uke_vblk_gpa_to_va(d, d->q_desc_ipa, desc_bytes);
    const uint8_t *avail = (const uint8_t *)uke_vblk_gpa_to_va(d, d->q_avail_ipa, avail_bytes);
    uint8_t *used = (uint8_t *)uke_vblk_gpa_to_va(d, d->q_used_ipa, used_bytes);
    if (!descs || !avail || !used) {
        d->ops_err++;
        return;
    }

    __sync_synchronize();
    uint16_t avail_idx = 0;
    memcpy(&avail_idx, avail + 2, 2);

    uint16_t used_idx = 0;
    memcpy(&used_idx, used + 2, 2);
    int did_work = 0;

    while (d->q_last_avail_idx != avail_idx) {
        const uint16_t ring_slot = d->q_last_avail_idx % (uint16_t)d->q_num;
        uint16_t head = 0;
        memcpy(&head, avail + 4 + (size_t)ring_slot * 2, 2);
        d->q_last_avail_idx++;

        uint8_t status = VIRTIO_BLK_S_IOERR;
        uint32_t written_len = 1u;

        if (head < d->q_num) {
            struct uke_virtq_desc hdesc = descs[head];
            const struct uke_virtio_blk_req_hdr *hdr =
                (const struct uke_virtio_blk_req_hdr *)uke_vblk_gpa_to_va(
                    d, hdesc.addr, sizeof(struct uke_virtio_blk_req_hdr));
            if (hdr && hdesc.len >= sizeof(struct uke_virtio_blk_req_hdr) &&
                (hdesc.flags & VIRTQ_DESC_F_NEXT)) {
                uint32_t req_type = hdr->type;
                uint64_t byte_off = hdr->sector * 512ULL;
                uint16_t cur = hdesc.next;
                uint16_t guard = 0;
                status = VIRTIO_BLK_S_OK;

                while (cur < d->q_num && guard < d->q_num) {
                    struct uke_virtq_desc seg = descs[cur];
                    int has_next = (seg.flags & VIRTQ_DESC_F_NEXT) != 0;
                    if (!has_next) {
                        // Final descriptor is the 1-byte status field
                        uint8_t *st_va = (uint8_t *)uke_vblk_gpa_to_va(d, seg.addr, 1);
                        if (st_va) *st_va = status;
                        break;
                    }
                    if (status == VIRTIO_BLK_S_OK && seg.len > 0) {
                        uint8_t *buf = (uint8_t *)uke_vblk_gpa_to_va(d, seg.addr, seg.len);
                        if (!buf) {
                            status = VIRTIO_BLK_S_IOERR;
                            d->ops_err++;
                        } else if (req_type == VIRTIO_BLK_T_IN) {
                            ssize_t r = pread(d->fd, buf, seg.len, (off_t)byte_off);
                            if (r < 0) {
                                status = VIRTIO_BLK_S_IOERR;
                                d->ops_err++;
                            } else {
                                if ((size_t)r < seg.len) memset(buf + r, 0, seg.len - (size_t)r);
                                byte_off += seg.len;
                                written_len += seg.len;
                                d->ops_read++;
                            }
                        } else if (req_type == VIRTIO_BLK_T_OUT) {
                            if (d->read_only) {
                                status = VIRTIO_BLK_S_IOERR;
                                d->ops_err++;
                            } else {
                                ssize_t w = pwrite(d->fd, buf, seg.len, (off_t)byte_off);
                                if (w != (ssize_t)seg.len) {
                                    status = VIRTIO_BLK_S_IOERR;
                                    d->ops_err++;
                                } else {
                                    byte_off += seg.len;
                                    d->ops_write++;
                                }
                            }
                        } else if (req_type == VIRTIO_BLK_T_GET_ID) {
                            const char *id = "uke-gunyah-blk0";
                            size_t n = strlen(id);
                            if (n > seg.len) n = seg.len;
                            memset(buf, 0, seg.len);
                            memcpy(buf, id, n);
                            written_len += (uint32_t)n;
                        } else if (req_type == VIRTIO_BLK_T_FLUSH) {
                            if (fsync(d->fd) != 0) status = VIRTIO_BLK_S_IOERR;
                            else d->ops_flush++;
                        } else {
                            status = VIRTIO_BLK_S_UNSUPP;
                        }
                    }
                    cur = seg.next;
                    guard++;
                }
                if (req_type == VIRTIO_BLK_T_FLUSH && !(descs[hdesc.next].flags & VIRTQ_DESC_F_NEXT)) {
                    // 2-descriptor FLUSH: [hdr] -> [status]
                    if (fsync(d->fd) != 0) status = VIRTIO_BLK_S_IOERR;
                    else d->ops_flush++;
                    uint8_t *st_va = (uint8_t *)uke_vblk_gpa_to_va(d, descs[hdesc.next].addr, 1);
                    if (st_va) *st_va = status;
                }
            } else {
                d->ops_err++;
            }
        }

        const uint16_t uslot = used_idx % (uint16_t)d->q_num;
        struct uke_virtq_used_elem ue = { (uint32_t)head, written_len };
        memcpy(used + 4 + (size_t)uslot * sizeof(ue), &ue, sizeof(ue));
        used_idx++;
        did_work = 1;
    }

    if (did_work) {
        __sync_synchronize();
        memcpy(used + 2, &used_idx, 2);
        __sync_synchronize();
        d->interrupt_status |= 1u;
        if (d->raise_irq) d->raise_irq(d->irq_ctx);
    }
}

static inline uint32_t uke_vblk_read_cfg(const uke_virtio_blk_dev_t *d, uint32_t off) {
    // virtio_blk_config layout:
    // +0x00: uint64_t capacity (512B sectors)
    // +0x08: uint32_t size_max (64 KiB when shm >= 1 MiB, 8 KiB for legacy 256 KiB pool)
    // +0x0c: uint32_t seg_max  (16 when shm >= 1 MiB, 4 for legacy 256 KiB pool)
    // +0x14: uint32_t blk_size (512)
    uint8_t cfg[32];
    memset(cfg, 0, sizeof(cfg));
    uint64_t cap = d->capacity_sectors;
    const int big_shm = (d->shm_size >= (1024ULL * 1024ULL));
    uint32_t size_max = big_shm ? 65536u : 8192u;
    uint32_t seg_max  = big_shm ? 16u : 4u;
    uint32_t blk_size = 512u;
    memcpy(cfg + 0x00, &cap, 8);
    memcpy(cfg + 0x08, &size_max, 4);
    memcpy(cfg + 0x0c, &seg_max, 4);
    memcpy(cfg + 0x14, &blk_size, 4);
    if (off >= sizeof(cfg)) return 0;
    uint32_t v = 0;
    size_t n = (sizeof(cfg) - off >= 4) ? 4 : (sizeof(cfg) - off);
    memcpy(&v, cfg + off, n);
    return v;
}

static inline uint64_t uke_vblk_mmio_read(uke_virtio_blk_dev_t *d, uint64_t off, uint64_t sz) {
    (void)sz;
    if (!d || !d->active) return 0;
    if (off >= VMMIO_CONFIG_BASE) {
        return uke_vblk_read_cfg(d, (uint32_t)(off - VMMIO_CONFIG_BASE));
    }
    switch ((uint32_t)off) {
        case VMMIO_MAGIC_VALUE:       return VIRTIO_MMIO_MAGIC_VAL;
        case VMMIO_VERSION:           return VIRTIO_MMIO_VERSION_MODERN;
        case VMMIO_DEVICE_ID:         return VIRTIO_DEV_ID_BLK;
        case VMMIO_VENDOR_ID:         return VIRTIO_MMIO_VENDOR_UKE;
        case VMMIO_DEVICE_FEATURES:
            return (d->device_features_sel == 0)
                ? (uint32_t)(d->device_features & 0xffffffffu)
                : (d->device_features_sel == 1 ? (uint32_t)(d->device_features >> 32) : 0u);
        case VMMIO_QUEUE_NUM_MAX:     return (d->queue_sel == 0) ? UKE_VIRTQ_MAX_SIZE : 0u;
        case VMMIO_QUEUE_READY:       return (d->queue_sel == 0) ? d->q_ready : 0u;
        case VMMIO_INTERRUPT_STATUS:  return d->interrupt_status;
        case VMMIO_STATUS:            return d->status;
        case VMMIO_CONFIG_GENERATION: return 0u;
        default:                      return 0u;
    }
}

static inline void uke_vblk_mmio_write(uke_virtio_blk_dev_t *d, uint64_t off, uint64_t sz, uint64_t val) {
    (void)sz;
    if (!d || !d->active) return;
    uint32_t v = (uint32_t)val;
    switch ((uint32_t)off) {
        case VMMIO_DEVICE_FEATURES_SEL: d->device_features_sel = v; break;
        case VMMIO_DRIVER_FEATURES_SEL: d->driver_features_sel = v; break;
        case VMMIO_DRIVER_FEATURES:
            if (d->driver_features_sel == 0)
                d->driver_features = (d->driver_features & 0xffffffff00000000ULL) | v;
            else if (d->driver_features_sel == 1)
                d->driver_features = (d->driver_features & 0x00000000ffffffffULL) | ((uint64_t)v << 32);
            break;
        case VMMIO_QUEUE_SEL:           d->queue_sel = v; break;
        case VMMIO_QUEUE_NUM:           if (d->queue_sel == 0) d->q_num = v; break;
        case VMMIO_QUEUE_READY:         if (d->queue_sel == 0) d->q_ready = v & 1u; break;
        case VMMIO_QUEUE_DESC_LOW:      if (d->queue_sel == 0) d->q_desc_ipa = (d->q_desc_ipa & 0xffffffff00000000ULL) | v; break;
        case VMMIO_QUEUE_DESC_HIGH:     if (d->queue_sel == 0) d->q_desc_ipa = (d->q_desc_ipa & 0x00000000ffffffffULL) | ((uint64_t)v << 32); break;
        case VMMIO_QUEUE_AVAIL_LOW:     if (d->queue_sel == 0) d->q_avail_ipa = (d->q_avail_ipa & 0xffffffff00000000ULL) | v; break;
        case VMMIO_QUEUE_AVAIL_HIGH:    if (d->queue_sel == 0) d->q_avail_ipa = (d->q_avail_ipa & 0x00000000ffffffffULL) | ((uint64_t)v << 32); break;
        case VMMIO_QUEUE_USED_LOW:      if (d->queue_sel == 0) d->q_used_ipa = (d->q_used_ipa & 0xffffffff00000000ULL) | v; break;
        case VMMIO_QUEUE_USED_HIGH:     if (d->queue_sel == 0) d->q_used_ipa = (d->q_used_ipa & 0x00000000ffffffffULL) | ((uint64_t)v << 32); break;
        case VMMIO_QUEUE_NOTIFY:
            if (v == 0) uke_vblk_process_queue(d);
            break;
        case VMMIO_INTERRUPT_ACK:       d->interrupt_status &= ~v; break;
        case VMMIO_STATUS:
            if (v == 0) uke_vblk_reset(d);
            else d->status = v;
            break;
        default: break;
    }
}

#endif // UKE_VIRTIO_BLK_H
