// SPDX-License-Identifier: BSD-2-Clause-Patent
// Self-contained VirtIO-MMIO v2 (modern) + VirtIO-GPU 2D backend for uke-vmm / libGunyahVZ.
// Supports Linux virtio-gpu DRM + fbdev + Wayland/X11 2D scanout over Gunyah
// restricted-dma-pool (MEM_SHARE) + shared Doorbell SPI 16.
#ifndef UKE_VIRTIO_GPU_H
#define UKE_VIRTIO_GPU_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "virtio_blk.h"

#define UKE_VIRTIO_GPU_BASE        0x0a000800ULL
#define UKE_VIRTIO_GPU_SIZE        0x00000200ULL
#define UKE_VIRTIO_GPU_SPI         16u
#define VIRTIO_DEV_ID_GPU          16u

#define UKE_VGPU_Q_CONTROL         0u
#define UKE_VGPU_Q_CURSOR          1u
#define UKE_VGPU_Q_MAX             64u
#define UKE_VGPU_MAX_RESOURCES     64u
#define UKE_VGPU_MAX_SCANOUTS      16u

// VirtIO-GPU 2D command types (VirtIO 1.1 §5.7.6)
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO         0x0100u
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D       0x0101u
#define VIRTIO_GPU_CMD_RESOURCE_UNREF           0x0102u
#define VIRTIO_GPU_CMD_SET_SCANOUT              0x0103u
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH           0x0104u
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D      0x0105u
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING  0x0106u
#define VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING  0x0107u
#define VIRTIO_GPU_CMD_UPDATE_CURSOR            0x0300u
#define VIRTIO_GPU_CMD_MOVE_CURSOR              0x0301u

// VirtIO-GPU response types
#define VIRTIO_GPU_RESP_OK_NODATA               0x1100u
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO         0x1101u
#define VIRTIO_GPU_RESP_ERR_UNSPEC              0x1200u
#define VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY       0x1201u
#define VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID  0x1202u
#define VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID 0x1203u
#define VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER   0x1205u

#define VIRTIO_GPU_FLAG_FENCE                   (1u << 0)

// Common 32-bit pixel formats
#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM        1u
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM        2u
#define VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM        3u
#define VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM        4u
#define VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM        67u
#define VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM        68u
#define VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM        121u
#define VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM        134u

struct uke_vgpu_ctrl_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t  ring_idx;
    uint8_t  padding[3];
} __attribute__((packed));

struct uke_vgpu_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} __attribute__((packed));

struct uke_vgpu_display_one {
    struct uke_vgpu_rect r;
    uint32_t enabled;
    uint32_t flags;
} __attribute__((packed));

struct uke_vgpu_resp_display_info {
    struct uke_vgpu_ctrl_hdr hdr;
    struct uke_vgpu_display_one pmodes[UKE_VGPU_MAX_SCANOUTS];
} __attribute__((packed));

struct uke_vgpu_resource_create_2d {
    struct uke_vgpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} __attribute__((packed));

struct uke_vgpu_resource_unref {
    struct uke_vgpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed));

struct uke_vgpu_set_scanout {
    struct uke_vgpu_ctrl_hdr hdr;
    struct uke_vgpu_rect r;
    uint32_t scanout_id;
    uint32_t resource_id;
} __attribute__((packed));

struct uke_vgpu_resource_flush {
    struct uke_vgpu_ctrl_hdr hdr;
    struct uke_vgpu_rect r;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed));

struct uke_vgpu_transfer_to_host_2d {
    struct uke_vgpu_ctrl_hdr hdr;
    struct uke_vgpu_rect r;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed));

struct uke_vgpu_resource_attach_backing {
    struct uke_vgpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
} __attribute__((packed));

struct uke_vgpu_mem_entry {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} __attribute__((packed));

struct uke_vgpu_resource_detach_backing {
    struct uke_vgpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed));

typedef struct {
    uint32_t num;
    uint32_t ready;
    uint64_t desc_ipa;
    uint64_t avail_ipa;
    uint64_t used_ipa;
    uint16_t last_avail_idx;
} uke_vgpu_queue_t;

typedef struct {
    int       in_use;
    uint32_t  id;
    uint32_t  format;
    uint32_t  width;
    uint32_t  height;
    uint8_t  *pixels; // host BGRA/XRGB8888 backing (width * height * 4)
    struct uke_vgpu_mem_entry *backing;
    uint32_t  backing_cnt;
} uke_vgpu_resource_t;

// Callback invoked on RESOURCE_FLUSH (pixels are width*height*4 in `format`).
typedef void (*uke_vgpu_flush_fn)(void *ctx, const uint8_t *pixels,
                                  uint32_t width, uint32_t height, uint32_t format,
                                  uint32_t x, uint32_t y, uint32_t w, uint32_t h);

typedef struct {
    int       active;
    uint32_t  width;
    uint32_t  height;
    uint32_t  scanout_res_id;

    // Shared DMA pool (MEM_SHARE)
    uint8_t  *shm_va;
    uint64_t  shm_ipa;
    uint64_t  shm_size;

    // VirtIO-MMIO v2 state
    uint64_t  device_features;
    uint64_t  driver_features;
    uint32_t  device_features_sel;
    uint32_t  driver_features_sel;
    uint32_t  queue_sel;
    uint32_t  status;
    uint32_t  interrupt_status;
    uint32_t  events_read;

    uke_vgpu_queue_t    q[2]; // 0=controlq, 1=cursorq
    uke_vgpu_resource_t resources[UKE_VGPU_MAX_RESOURCES];

    uke_virtio_irq_fn raise_irq;
    void             *irq_ctx;
    uke_vgpu_flush_fn on_flush;
    void             *flush_ctx;

    // Stats
    uint64_t cmds_processed;
    uint64_t flushes;
    uint64_t transfers;
} uke_virtio_gpu_dev_t;

static inline void *uke_vgpu_gpa_to_va(const uke_virtio_gpu_dev_t *d,
                                       uint64_t ipa, uint64_t len) {
    if (!d || !d->shm_va || len == 0 || ipa < d->shm_ipa) return NULL;
    uint64_t off = ipa - d->shm_ipa;
    if (off > d->shm_size || len > d->shm_size - off) return NULL;
    return d->shm_va + off;
}

static inline void uke_vgpu_free_resource(uke_vgpu_resource_t *r) {
    if (!r) return;
    free(r->pixels);
    free(r->backing);
    memset(r, 0, sizeof(*r));
}

static inline void uke_vgpu_reset(uke_virtio_gpu_dev_t *d) {
    for (uint32_t i = 0; i < UKE_VGPU_MAX_RESOURCES; ++i) {
        uke_vgpu_free_resource(&d->resources[i]);
    }
    d->scanout_res_id = 0;
    d->driver_features = 0;
    d->device_features_sel = 0;
    d->driver_features_sel = 0;
    d->queue_sel = 0;
    d->status = 0;
    d->interrupt_status = 0;
    d->events_read = 0;
    memset(d->q, 0, sizeof(d->q));
}

static inline int uke_vgpu_init(uke_virtio_gpu_dev_t *d,
                                uint32_t width, uint32_t height,
                                void *shm_va, uint64_t shm_ipa, uint64_t shm_size,
                                uke_virtio_irq_fn raise_irq, void *irq_ctx) {
    if (!d) return -1;
    memset(d, 0, sizeof(*d));
    d->active = 1;
    d->width  = (width >= 320u && width <= 3840u) ? width : 1024u;
    d->height = (height >= 240u && height <= 2160u) ? height : 768u;
    d->shm_va = (uint8_t *)shm_va;
    d->shm_ipa = shm_ipa;
    d->shm_size = shm_size;
    d->device_features = VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM;
    d->raise_irq = raise_irq;
    d->irq_ctx = irq_ctx;
    return 0;
}

static inline void uke_vgpu_close(uke_virtio_gpu_dev_t *d) {
    if (!d) return;
    for (uint32_t i = 0; i < UKE_VGPU_MAX_RESOURCES; ++i) {
        uke_vgpu_free_resource(&d->resources[i]);
    }
    d->active = 0;
}

static inline uke_vgpu_resource_t *uke_vgpu_find_res(uke_virtio_gpu_dev_t *d, uint32_t id) {
    if (id == 0) return NULL;
    for (uint32_t i = 0; i < UKE_VGPU_MAX_RESOURCES; ++i) {
        if (d->resources[i].in_use && d->resources[i].id == id) return &d->resources[i];
    }
    return NULL;
}

static inline uke_vgpu_resource_t *uke_vgpu_alloc_res(uke_virtio_gpu_dev_t *d) {
    for (uint32_t i = 0; i < UKE_VGPU_MAX_RESOURCES; ++i) {
        if (!d->resources[i].in_use) return &d->resources[i];
    }
    return NULL;
}

// Copy `len` bytes starting at byte offset `src_off` in resource's scatter-gather backing
static inline void uke_vgpu_read_backing(const uke_virtio_gpu_dev_t *d,
                                         const uke_vgpu_resource_t *r,
                                         uint64_t src_off, uint8_t *dst, size_t len) {
    uint64_t cur = 0;
    size_t copied = 0;
    for (uint32_t i = 0; i < r->backing_cnt && copied < len; ++i) {
        uint64_t seg_len = r->backing[i].length;
        if (src_off + copied < cur + seg_len) {
            uint64_t seg_off = (src_off + copied) - cur;
            uint64_t avail = seg_len - seg_off;
            size_t take = (len - copied < avail) ? (len - copied) : (size_t)avail;
            const uint8_t *src = (const uint8_t *)uke_vgpu_gpa_to_va(
                d, r->backing[i].addr + seg_off, take);
            if (src) {
                memcpy(dst + copied, src, take);
            } else {
                memset(dst + copied, 0, take);
            }
            copied += take;
        }
        cur += seg_len;
    }
}

static inline void uke_vgpu_make_resp_hdr(struct uke_vgpu_ctrl_hdr *resp,
                                          const struct uke_vgpu_ctrl_hdr *req,
                                          uint32_t resp_type) {
    memset(resp, 0, sizeof(*resp));
    resp->type = resp_type;
    if (req->flags & VIRTIO_GPU_FLAG_FENCE) {
        resp->flags = VIRTIO_GPU_FLAG_FENCE;
        resp->fence_id = req->fence_id;
        resp->ctx_id = req->ctx_id;
        resp->ring_idx = req->ring_idx;
    }
}

static inline uint32_t uke_vgpu_handle_cmd(uke_virtio_gpu_dev_t *d,
                                           const uint8_t *req_buf, size_t req_len,
                                           uint8_t *resp_buf, size_t resp_cap) {
    if (req_len < sizeof(struct uke_vgpu_ctrl_hdr) ||
        resp_cap < sizeof(struct uke_vgpu_ctrl_hdr)) {
        return 0;
    }
    struct uke_vgpu_ctrl_hdr req_hdr;
    memcpy(&req_hdr, req_buf, sizeof(req_hdr));
    struct uke_vgpu_ctrl_hdr resp_hdr;
    uke_vgpu_make_resp_hdr(&resp_hdr, &req_hdr, VIRTIO_GPU_RESP_OK_NODATA);
    d->cmds_processed++;

    switch (req_hdr.type) {
    case VIRTIO_GPU_CMD_GET_DISPLAY_INFO: {
        if (resp_cap < sizeof(struct uke_vgpu_resp_display_info)) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_UNSPEC;
            memcpy(resp_buf, &resp_hdr, sizeof(resp_hdr));
            return (uint32_t)sizeof(resp_hdr);
        }
        struct uke_vgpu_resp_display_info info;
        memset(&info, 0, sizeof(info));
        uke_vgpu_make_resp_hdr(&info.hdr, &req_hdr, VIRTIO_GPU_RESP_OK_DISPLAY_INFO);
        info.pmodes[0].r.x = 0;
        info.pmodes[0].r.y = 0;
        info.pmodes[0].r.width = d->width;
        info.pmodes[0].r.height = d->height;
        info.pmodes[0].enabled = 1u;
        info.pmodes[0].flags = 0u;
        memcpy(resp_buf, &info, sizeof(info));
        return (uint32_t)sizeof(info);
    }
    case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D: {
        if (req_len < sizeof(struct uke_vgpu_resource_create_2d)) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        }
        struct uke_vgpu_resource_create_2d cmd;
        memcpy(&cmd, req_buf, sizeof(cmd));
        if (cmd.resource_id == 0 || cmd.width == 0 || cmd.height == 0 ||
            cmd.width > 4096u || cmd.height > 4096u ||
            uke_vgpu_find_res(d, cmd.resource_id) != NULL) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
            break;
        }
        uke_vgpu_resource_t *r = uke_vgpu_alloc_res(d);
        if (!r) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
            break;
        }
        size_t bytes = (size_t)cmd.width * (size_t)cmd.height * 4u;
        uint8_t *px = (uint8_t *)calloc(1, bytes);
        if (!px) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
            break;
        }
        r->in_use = 1;
        r->id = cmd.resource_id;
        r->format = cmd.format;
        r->width = cmd.width;
        r->height = cmd.height;
        r->pixels = px;
        break;
    }
    case VIRTIO_GPU_CMD_RESOURCE_UNREF: {
        if (req_len < sizeof(struct uke_vgpu_resource_unref)) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        }
        struct uke_vgpu_resource_unref cmd;
        memcpy(&cmd, req_buf, sizeof(cmd));
        uke_vgpu_resource_t *r = uke_vgpu_find_res(d, cmd.resource_id);
        if (r) {
            if (d->scanout_res_id == r->id) d->scanout_res_id = 0;
            uke_vgpu_free_resource(r);
        } else {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        }
        break;
    }
    case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING: {
        if (req_len < sizeof(struct uke_vgpu_resource_attach_backing)) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        }
        struct uke_vgpu_resource_attach_backing cmd;
        memcpy(&cmd, req_buf, sizeof(cmd));
        uke_vgpu_resource_t *r = uke_vgpu_find_res(d, cmd.resource_id);
        size_t need = sizeof(cmd) + (size_t)cmd.nr_entries * sizeof(struct uke_vgpu_mem_entry);
        if (!r || cmd.nr_entries == 0 || cmd.nr_entries > 4096u || req_len < need) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        }
        free(r->backing);
        r->backing = (struct uke_vgpu_mem_entry *)malloc(
            (size_t)cmd.nr_entries * sizeof(struct uke_vgpu_mem_entry));
        if (!r->backing) {
            r->backing_cnt = 0;
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
            break;
        }
        memcpy(r->backing, req_buf + sizeof(cmd),
               (size_t)cmd.nr_entries * sizeof(struct uke_vgpu_mem_entry));
        r->backing_cnt = cmd.nr_entries;
        break;
    }
    case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING: {
        if (req_len < sizeof(struct uke_vgpu_resource_detach_backing)) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        }
        struct uke_vgpu_resource_detach_backing cmd;
        memcpy(&cmd, req_buf, sizeof(cmd));
        uke_vgpu_resource_t *r = uke_vgpu_find_res(d, cmd.resource_id);
        if (r) {
            free(r->backing);
            r->backing = NULL;
            r->backing_cnt = 0;
        } else {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        }
        break;
    }
    case VIRTIO_GPU_CMD_SET_SCANOUT: {
        if (req_len < sizeof(struct uke_vgpu_set_scanout)) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        }
        struct uke_vgpu_set_scanout cmd;
        memcpy(&cmd, req_buf, sizeof(cmd));
        if (cmd.scanout_id != 0) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;
            break;
        }
        if (cmd.resource_id != 0 && !uke_vgpu_find_res(d, cmd.resource_id)) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
            break;
        }
        d->scanout_res_id = cmd.resource_id;
        break;
    }
    case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D: {
        if (req_len < sizeof(struct uke_vgpu_transfer_to_host_2d)) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        }
        struct uke_vgpu_transfer_to_host_2d cmd;
        memcpy(&cmd, req_buf, sizeof(cmd));
        uke_vgpu_resource_t *r = uke_vgpu_find_res(d, cmd.resource_id);
        if (!r || !r->pixels || !r->backing || r->backing_cnt == 0) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
            break;
        }
        uint32_t rx = cmd.r.x, ry = cmd.r.y, rw = cmd.r.width, rh = cmd.r.height;
        if (rx < r->width && ry < r->height && rw > 0 && rh > 0) {
            if (rx + rw > r->width)  rw = r->width - rx;
            if (ry + rh > r->height) rh = r->height - ry;
            const uint64_t stride = (uint64_t)r->width * 4ULL;
            const size_t row_bytes = (size_t)rw * 4u;
            for (uint32_t row = 0; row < rh; ++row) {
                uint64_t src_off = cmd.offset + (uint64_t)row * stride;
                uint8_t *dst = r->pixels + ((uint64_t)(ry + row) * stride) + ((uint64_t)rx * 4ULL);
                uke_vgpu_read_backing(d, r, src_off, dst, row_bytes);
            }
            d->transfers++;
        }
        break;
    }
    case VIRTIO_GPU_CMD_RESOURCE_FLUSH: {
        if (req_len < sizeof(struct uke_vgpu_resource_flush)) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        }
        struct uke_vgpu_resource_flush cmd;
        memcpy(&cmd, req_buf, sizeof(cmd));
        uke_vgpu_resource_t *r = uke_vgpu_find_res(d, cmd.resource_id);
        if (!r || !r->pixels) {
            resp_hdr.type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
            break;
        }
        d->flushes++;
        if (d->on_flush && (d->scanout_res_id == 0 || d->scanout_res_id == r->id)) {
            d->on_flush(d->flush_ctx, r->pixels, r->width, r->height, r->format,
                        cmd.r.x, cmd.r.y, cmd.r.width, cmd.r.height);
        }
        break;
    }
    case VIRTIO_GPU_CMD_UPDATE_CURSOR:
    case VIRTIO_GPU_CMD_MOVE_CURSOR:
        break;
    default:
        resp_hdr.type = VIRTIO_GPU_RESP_ERR_UNSPEC;
        break;
    }

    memcpy(resp_buf, &resp_hdr, sizeof(resp_hdr));
    return (uint32_t)sizeof(resp_hdr);
}

static inline void uke_vgpu_process_queue(uke_virtio_gpu_dev_t *d, uint32_t qidx) {
    if (!d || !d->active || qidx >= 2u) return;
    uke_vgpu_queue_t *q = &d->q[qidx];
    if (!q->ready || q->num == 0 || q->num > UKE_VGPU_Q_MAX) return;

    const uint64_t desc_bytes  = (uint64_t)q->num * sizeof(struct uke_virtq_desc);
    const uint64_t avail_bytes = 6ULL + (uint64_t)q->num * 2ULL;
    const uint64_t used_bytes  = 6ULL + (uint64_t)q->num * sizeof(struct uke_virtq_used_elem);

    const struct uke_virtq_desc *descs =
        (const struct uke_virtq_desc *)uke_vgpu_gpa_to_va(d, q->desc_ipa, desc_bytes);
    const uint8_t *avail = (const uint8_t *)uke_vgpu_gpa_to_va(d, q->avail_ipa, avail_bytes);
    uint8_t *used = (uint8_t *)uke_vgpu_gpa_to_va(d, q->used_ipa, used_bytes);
    if (!descs || !avail || !used) return;

    __sync_synchronize();
    uint16_t avail_idx = 0, used_idx = 0;
    memcpy(&avail_idx, avail + 2, 2);
    memcpy(&used_idx, used + 2, 2);

    int did_work = 0;
    while (q->last_avail_idx != avail_idx) {
        const uint16_t slot = q->last_avail_idx % (uint16_t)q->num;
        uint16_t head = 0;
        memcpy(&head, avail + 4 + (size_t)slot * 2, 2);
        q->last_avail_idx++;

        // Measure request bytes & response capacity across descriptor chain
        size_t req_total = 0, resp_cap = 0;
        uint16_t idx = head;
        for (uint32_t hop = 0; hop < q->num; ++hop) {
            if (idx >= q->num) break;
            struct uke_virtq_desc desc = descs[idx];
            if (desc.flags & VIRTQ_DESC_F_WRITE) resp_cap += desc.len;
            else req_total += desc.len;
            if (!(desc.flags & VIRTQ_DESC_F_NEXT)) break;
            idx = desc.next;
        }

        uint8_t stack_req[1024];
        uint8_t *req_buf = (req_total <= sizeof(stack_req)) ? stack_req : (uint8_t *)malloc(req_total);
        uint8_t resp_buf[1024];
        size_t resp_len = 0;

        if (req_buf && req_total > 0) {
            size_t off = 0;
            idx = head;
            for (uint32_t hop = 0; hop < q->num && off < req_total; ++hop) {
                if (idx >= q->num) break;
                struct uke_virtq_desc desc = descs[idx];
                if (!(desc.flags & VIRTQ_DESC_F_WRITE) && desc.len > 0) {
                    const uint8_t *src = (const uint8_t *)uke_vgpu_gpa_to_va(d, desc.addr, desc.len);
                    size_t take = (off + desc.len <= req_total) ? desc.len : (req_total - off);
                    if (src) memcpy(req_buf + off, src, take);
                    else memset(req_buf + off, 0, take);
                    off += take;
                }
                if (!(desc.flags & VIRTQ_DESC_F_NEXT)) break;
                idx = desc.next;
            }

            size_t cap = (resp_cap < sizeof(resp_buf)) ? resp_cap : sizeof(resp_buf);
            if (cap >= sizeof(struct uke_vgpu_ctrl_hdr)) {
                resp_len = uke_vgpu_handle_cmd(d, req_buf, req_total, resp_buf, cap);
            } else {
                // Cursor queue commands may not provide a response descriptor
                uint8_t dummy[sizeof(struct uke_vgpu_ctrl_hdr)];
                (void)uke_vgpu_handle_cmd(d, req_buf, req_total, dummy, sizeof(dummy));
            }
        }
        if (req_buf && req_buf != stack_req) free(req_buf);

        // Write response bytes into writable descriptor(s)
        size_t written = 0;
        if (resp_len > 0) {
            idx = head;
            for (uint32_t hop = 0; hop < q->num && written < resp_len; ++hop) {
                if (idx >= q->num) break;
                struct uke_virtq_desc desc = descs[idx];
                if ((desc.flags & VIRTQ_DESC_F_WRITE) && desc.len > 0) {
                    uint8_t *dst = (uint8_t *)uke_vgpu_gpa_to_va(d, desc.addr, desc.len);
                    size_t take = (resp_len - written < desc.len) ? (resp_len - written) : desc.len;
                    if (dst) memcpy(dst, resp_buf + written, take);
                    written += take;
                }
                if (!(desc.flags & VIRTQ_DESC_F_NEXT)) break;
                idx = desc.next;
            }
        }

        const uint16_t uslot = used_idx % (uint16_t)q->num;
        struct uke_virtq_used_elem ue = {(uint32_t)head, (uint32_t)written};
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

static inline uint32_t uke_vgpu_read_cfg(const uke_virtio_gpu_dev_t *d, uint32_t off) {
    uint32_t cfg[4] = {d->events_read, 0u, 1u, 0u}; // events_read, events_clear, num_scanouts=1, num_capsets=0
    uint32_t idx = off >> 2;
    return (idx < 4u) ? cfg[idx] : 0u;
}

static inline uint64_t uke_vgpu_mmio_read(uke_virtio_gpu_dev_t *d, uint64_t off, uint64_t sz) {
    (void)sz;
    if (!d || !d->active) return 0;
    if (off >= VMMIO_CONFIG_BASE) {
        return uke_vgpu_read_cfg(d, (uint32_t)(off - VMMIO_CONFIG_BASE));
    }
    switch ((uint32_t)off) {
    case VMMIO_MAGIC_VALUE:      return VIRTIO_MMIO_MAGIC_VAL;
    case VMMIO_VERSION:          return VIRTIO_MMIO_VERSION_MODERN;
    case VMMIO_DEVICE_ID:        return VIRTIO_DEV_ID_GPU;
    case VMMIO_VENDOR_ID:        return VIRTIO_MMIO_VENDOR_UKE;
    case VMMIO_DEVICE_FEATURES:
        return (d->device_features_sel == 0)
            ? (uint32_t)(d->device_features & 0xffffffffu)
            : (d->device_features_sel == 1 ? (uint32_t)(d->device_features >> 32) : 0u);
    case VMMIO_QUEUE_NUM_MAX:    return (d->queue_sel < 2u) ? UKE_VGPU_Q_MAX : 0u;
    case VMMIO_QUEUE_READY:      return (d->queue_sel < 2u) ? d->q[d->queue_sel].ready : 0u;
    case VMMIO_INTERRUPT_STATUS: return d->interrupt_status;
    case VMMIO_STATUS:           return d->status;
    case 0x0b0:                  return 0xffffffffu; // VIRTIO_MMIO_SHM_LEN_LOW (no SHM region)
    case 0x0b4:                  return 0xffffffffu; // VIRTIO_MMIO_SHM_LEN_HIGH
    case 0x0fc:                  return 0u; // ConfigGeneration
    default:                     return 0u;
    }
}

static inline void uke_vgpu_mmio_write(uke_virtio_gpu_dev_t *d, uint64_t off,
                                       uint64_t sz, uint64_t val) {
    (void)sz;
    if (!d || !d->active) return;
    uint32_t v = (uint32_t)(val & 0xffffffffu);
    if (off >= VMMIO_CONFIG_BASE) {
        if ((off - VMMIO_CONFIG_BASE) == 4u) d->events_read &= ~v;
        return;
    }
    switch ((uint32_t)off) {
    case VMMIO_DEVICE_FEATURES_SEL: d->device_features_sel = v; break;
    case VMMIO_DRIVER_FEATURES:
        if (d->driver_features_sel == 0)
            d->driver_features = (d->driver_features & 0xffffffff00000000ULL) | v;
        else if (d->driver_features_sel == 1)
            d->driver_features = (d->driver_features & 0xffffffffULL) | ((uint64_t)v << 32);
        break;
    case VMMIO_DRIVER_FEATURES_SEL: d->driver_features_sel = v; break;
    case VMMIO_QUEUE_SEL:           d->queue_sel = v; break;
    case VMMIO_QUEUE_NUM:
        if (d->queue_sel < 2u) d->q[d->queue_sel].num = v;
        break;
    case VMMIO_QUEUE_READY:
        if (d->queue_sel < 2u) {
            d->q[d->queue_sel].ready = v;
            if (v) d->q[d->queue_sel].last_avail_idx = 0;
        }
        break;
    case VMMIO_QUEUE_NOTIFY:
        if (v < 2u) uke_vgpu_process_queue(d, v);
        break;
    case VMMIO_INTERRUPT_ACK: d->interrupt_status &= ~v; break;
    case VMMIO_STATUS:
        if (v == 0) uke_vgpu_reset(d);
        else d->status = v;
        break;
    case VMMIO_QUEUE_DESC_LOW:
        if (d->queue_sel < 2u)
            d->q[d->queue_sel].desc_ipa = (d->q[d->queue_sel].desc_ipa & 0xffffffff00000000ULL) | v;
        break;
    case VMMIO_QUEUE_DESC_HIGH:
        if (d->queue_sel < 2u)
            d->q[d->queue_sel].desc_ipa = (d->q[d->queue_sel].desc_ipa & 0xffffffffULL) | ((uint64_t)v << 32);
        break;
    case VMMIO_QUEUE_AVAIL_LOW:
        if (d->queue_sel < 2u)
            d->q[d->queue_sel].avail_ipa = (d->q[d->queue_sel].avail_ipa & 0xffffffff00000000ULL) | v;
        break;
    case VMMIO_QUEUE_AVAIL_HIGH:
        if (d->queue_sel < 2u)
            d->q[d->queue_sel].avail_ipa = (d->q[d->queue_sel].avail_ipa & 0xffffffffULL) | ((uint64_t)v << 32);
        break;
    case VMMIO_QUEUE_USED_LOW:
        if (d->queue_sel < 2u)
            d->q[d->queue_sel].used_ipa = (d->q[d->queue_sel].used_ipa & 0xffffffff00000000ULL) | v;
        break;
    case VMMIO_QUEUE_USED_HIGH:
        if (d->queue_sel < 2u)
            d->q[d->queue_sel].used_ipa = (d->q[d->queue_sel].used_ipa & 0xffffffffULL) | ((uint64_t)v << 32);
        break;
    default:
        break;
    }
}

#endif // UKE_VIRTIO_GPU_H
