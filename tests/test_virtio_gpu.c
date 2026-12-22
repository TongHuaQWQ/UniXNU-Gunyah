// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit test for vmm/virtio_gpu.h
// Verifies VirtIO-MMIO v2 config (Device ID 16, num_scanouts=1), GET_DISPLAY_INFO,
// RESOURCE_CREATE_2D, ATTACH_BACKING (multi-entry SG), SET_SCANOUT,
// TRANSFER_TO_HOST_2D, RESOURCE_FLUSH pixel verification, fence_id echo, and UNREF.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "virtio_gpu.h"

#define SHM_IPA 0xc0000000ULL
#define SHM_SZ  (256u * 1024u)
#define QNUM    8u

typedef struct {
    int      irq_count;
    int      flush_count;
    uint32_t last_w, last_h, last_px0, last_px_mid;
} test_ctx_t;

static void on_irq(void *ctx) { ((test_ctx_t *)ctx)->irq_count++; }

static void on_flush(void *ctx, const uint8_t *pixels,
                     uint32_t width, uint32_t height, uint32_t format,
                     uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)format; (void)x; (void)y; (void)w; (void)h;
    test_ctx_t *t = (test_ctx_t *)ctx;
    t->flush_count++;
    t->last_w = width;
    t->last_h = height;
    memcpy(&t->last_px0, pixels, 4);
    memcpy(&t->last_px_mid, pixels + ((size_t)(height / 2) * width + (width / 2)) * 4u, 4);
}

static void setup_ctrlq(uke_virtio_gpu_dev_t *d,
                        uint64_t desc_off, uint64_t avail_off, uint64_t used_off) {
    uke_vgpu_mmio_write(d, VMMIO_QUEUE_SEL, 4, UKE_VGPU_Q_CONTROL);
    uke_vgpu_mmio_write(d, VMMIO_QUEUE_NUM, 4, QNUM);
    uke_vgpu_mmio_write(d, VMMIO_QUEUE_DESC_LOW, 4, (uint32_t)(SHM_IPA + desc_off));
    uke_vgpu_mmio_write(d, VMMIO_QUEUE_DESC_HIGH, 4, (uint32_t)((SHM_IPA + desc_off) >> 32));
    uke_vgpu_mmio_write(d, VMMIO_QUEUE_AVAIL_LOW, 4, (uint32_t)(SHM_IPA + avail_off));
    uke_vgpu_mmio_write(d, VMMIO_QUEUE_AVAIL_HIGH, 4, (uint32_t)((SHM_IPA + avail_off) >> 32));
    uke_vgpu_mmio_write(d, VMMIO_QUEUE_USED_LOW, 4, (uint32_t)(SHM_IPA + used_off));
    uke_vgpu_mmio_write(d, VMMIO_QUEUE_USED_HIGH, 4, (uint32_t)((SHM_IPA + used_off) >> 32));
    uke_vgpu_mmio_write(d, VMMIO_QUEUE_READY, 4, 1);
}

static void submit_cmd(uke_virtio_gpu_dev_t *d, uint8_t *shm,
                       uint64_t desc_off, uint64_t avail_off,
                       const void *req, size_t req_len,
                       void *resp, size_t resp_len) {
    const uint64_t req_off = 0x4000ULL;
    const uint64_t rsp_off = 0x6000ULL;
    memcpy(shm + req_off, req, req_len);
    memset(shm + rsp_off, 0, resp_len);

    struct uke_virtq_desc *descs = (struct uke_virtq_desc *)(shm + desc_off);
    descs[0].addr = SHM_IPA + req_off;
    descs[0].len = (uint32_t)req_len;
    descs[0].flags = VIRTQ_DESC_F_NEXT;
    descs[0].next = 1;

    descs[1].addr = SHM_IPA + rsp_off;
    descs[1].len = (uint32_t)resp_len;
    descs[1].flags = VIRTQ_DESC_F_WRITE;
    descs[1].next = 0;

    uint16_t aidx = 0, head = 0;
    memcpy(&aidx, shm + avail_off + 2, 2);
    memcpy(shm + avail_off + 4 + (size_t)(aidx % QNUM) * 2, &head, 2);
    aidx++;
    memcpy(shm + avail_off + 2, &aidx, 2);

    uke_vgpu_mmio_write(d, VMMIO_QUEUE_NOTIFY, 4, UKE_VGPU_Q_CONTROL);
    memcpy(resp, shm + rsp_off, resp_len);
}

int main(void) {
    uint8_t *shm = (uint8_t *)calloc(1, SHM_SZ);
    assert(shm != NULL);

    test_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    uke_virtio_gpu_dev_t dev;
    assert(uke_vgpu_init(&dev, 800, 600, shm, SHM_IPA, SHM_SZ, on_irq, &ctx) == 0);
    dev.on_flush = on_flush;
    dev.flush_ctx = &ctx;

    assert(uke_vgpu_mmio_read(&dev, VMMIO_MAGIC_VALUE, 4) == VIRTIO_MMIO_MAGIC_VAL);
    assert(uke_vgpu_mmio_read(&dev, VMMIO_DEVICE_ID, 4) == VIRTIO_DEV_ID_GPU);
    assert(uke_vgpu_mmio_read(&dev, VMMIO_CONFIG_BASE + 8, 4) == 1u); // num_scanouts

    const uint64_t desc_off = 0x1000, avail_off = 0x1400, used_off = 0x1800;
    setup_ctrlq(&dev, desc_off, avail_off, used_off);

    // 1. GET_DISPLAY_INFO
    struct uke_vgpu_ctrl_hdr req_info = {VIRTIO_GPU_CMD_GET_DISPLAY_INFO, 0, 0, 0, 0, {0}};
    struct uke_vgpu_resp_display_info resp_info;
    submit_cmd(&dev, shm, desc_off, avail_off, &req_info, sizeof(req_info), &resp_info, sizeof(resp_info));
    assert(resp_info.hdr.type == VIRTIO_GPU_RESP_OK_DISPLAY_INFO);
    assert(resp_info.pmodes[0].enabled == 1u);
    assert(resp_info.pmodes[0].r.width == 800u && resp_info.pmodes[0].r.height == 600u);

    // 2. RESOURCE_CREATE_2D (64x64 BGRA, with fence_id=42)
    struct uke_vgpu_resource_create_2d c2d;
    memset(&c2d, 0, sizeof(c2d));
    c2d.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    c2d.hdr.flags = VIRTIO_GPU_FLAG_FENCE;
    c2d.hdr.fence_id = 42ULL;
    c2d.resource_id = 1u;
    c2d.format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
    c2d.width = 64u;
    c2d.height = 64u;
    struct uke_vgpu_ctrl_hdr rsp;
    submit_cmd(&dev, shm, desc_off, avail_off, &c2d, sizeof(c2d), &rsp, sizeof(rsp));
    assert(rsp.type == VIRTIO_GPU_RESP_OK_NODATA);
    assert((rsp.flags & VIRTIO_GPU_FLAG_FENCE) && rsp.fence_id == 42ULL);

    // 3. ATTACH_BACKING with 2 discontiguous 8 KiB chunks in SHM (total 16 KiB = 64*64*4)
    const uint64_t fb_chunk0 = 0x10000ULL;
    const uint64_t fb_chunk1 = 0x18000ULL;
    uint32_t color0 = 0xff2080e0u;
    uint32_t color1 = 0xff40c060u;
    for (size_t i = 0; i < 8192u; i += 4u) {
        memcpy(shm + fb_chunk0 + i, &color0, 4u);
        memcpy(shm + fb_chunk1 + i, &color1, 4u);
    }
    struct {
        struct uke_vgpu_resource_attach_backing cmd;
        struct uke_vgpu_mem_entry entries[2];
    } __attribute__((packed)) attach;
    memset(&attach, 0, sizeof(attach));
    attach.cmd.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    attach.cmd.resource_id = 1u;
    attach.cmd.nr_entries = 2u;
    attach.entries[0].addr = SHM_IPA + fb_chunk0;
    attach.entries[0].length = 8192u;
    attach.entries[1].addr = SHM_IPA + fb_chunk1;
    attach.entries[1].length = 8192u;
    submit_cmd(&dev, shm, desc_off, avail_off, &attach, sizeof(attach), &rsp, sizeof(rsp));
    assert(rsp.type == VIRTIO_GPU_RESP_OK_NODATA);

    // 4. SET_SCANOUT
    struct uke_vgpu_set_scanout ss;
    memset(&ss, 0, sizeof(ss));
    ss.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    ss.r.width = 64u; ss.r.height = 64u;
    ss.scanout_id = 0u; ss.resource_id = 1u;
    submit_cmd(&dev, shm, desc_off, avail_off, &ss, sizeof(ss), &rsp, sizeof(rsp));
    assert(rsp.type == VIRTIO_GPU_RESP_OK_NODATA);

    // 5. TRANSFER_TO_HOST_2D + RESOURCE_FLUSH
    struct uke_vgpu_transfer_to_host_2d xfer;
    memset(&xfer, 0, sizeof(xfer));
    xfer.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    xfer.r.width = 64u; xfer.r.height = 64u;
    xfer.offset = 0ULL; xfer.resource_id = 1u;
    submit_cmd(&dev, shm, desc_off, avail_off, &xfer, sizeof(xfer), &rsp, sizeof(rsp));
    assert(rsp.type == VIRTIO_GPU_RESP_OK_NODATA);

    struct uke_vgpu_resource_flush fl;
    memset(&fl, 0, sizeof(fl));
    fl.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    fl.r.width = 64u; fl.r.height = 64u;
    fl.resource_id = 1u;
    submit_cmd(&dev, shm, desc_off, avail_off, &fl, sizeof(fl), &rsp, sizeof(rsp));
    assert(rsp.type == VIRTIO_GPU_RESP_OK_NODATA);
    assert(ctx.flush_count == 1);
    assert(ctx.last_w == 64u && ctx.last_h == 64u);
    assert(ctx.last_px0 == color0 && ctx.last_px_mid == color1);

    // 6. RESOURCE_UNREF
    struct uke_vgpu_resource_unref unref;
    memset(&unref, 0, sizeof(unref));
    unref.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
    unref.resource_id = 1u;
    submit_cmd(&dev, shm, desc_off, avail_off, &unref, sizeof(unref), &rsp, sizeof(rsp));
    assert(rsp.type == VIRTIO_GPU_RESP_OK_NODATA);

    uke_vgpu_close(&dev);
    free(shm);
    printf("PASS: virtio_gpu host ASan/UBSan test (display-info/create2d/sg-backing/xfer2d/flush-px/fence/unref/irq=%d)\n",
           ctx.irq_count);
    return 0;
}
