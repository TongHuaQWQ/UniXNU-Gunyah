#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "virtio_blk.h"

static int g_irqs = 0;
static void on_irq(void *ctx) { (void)ctx; g_irqs++; }

int main(void) {
    const char *disk_path = "/tmp/uke_test_vblk.img";
    FILE *f = fopen(disk_path, "wb");
    assert(f != NULL);
    uint8_t zero[4096] = {0};
    for (int i = 0; i < 256; ++i) assert(fwrite(zero, 1, sizeof(zero), f) == sizeof(zero));
    fclose(f);

    const uint64_t shm_ipa = 0x84000000ULL;
    const size_t shm_sz = 256 * 1024;
    uint8_t *shm = (uint8_t *)calloc(1, shm_sz);
    assert(shm != NULL);

    uke_virtio_blk_dev_t dev;
    assert(uke_vblk_init(&dev, disk_path, shm, shm_ipa, shm_sz, on_irq, NULL) == 0);
    assert(uke_vblk_mmio_read(&dev, VMMIO_MAGIC_VALUE, 4) == VIRTIO_MMIO_MAGIC_VAL);
    assert(uke_vblk_mmio_read(&dev, VMMIO_VERSION, 4) == 2u);
    assert(uke_vblk_mmio_read(&dev, VMMIO_DEVICE_ID, 4) == VIRTIO_DEV_ID_BLK);
    assert(uke_vblk_mmio_read(&dev, VMMIO_CONFIG_BASE + 0, 4) == 2048u);

    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_SEL, 4, 0);
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_NUM, 4, 16);
    const uint64_t desc_ipa  = shm_ipa + 0x0000;
    const uint64_t avail_ipa = shm_ipa + 0x1000;
    const uint64_t used_ipa  = shm_ipa + 0x2000;
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_DESC_LOW,  4, (uint32_t)desc_ipa);
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_DESC_HIGH, 4, (uint32_t)(desc_ipa >> 32));
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_AVAIL_LOW, 4, (uint32_t)avail_ipa);
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_AVAIL_HIGH,4, (uint32_t)(avail_ipa >> 32));
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_USED_LOW,  4, (uint32_t)used_ipa);
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_USED_HIGH, 4, (uint32_t)(used_ipa >> 32));
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_READY,     4, 1);

    struct uke_virtq_desc *descs = (struct uke_virtq_desc *)(shm + 0x0000);
    uint8_t *avail = shm + 0x1000;
    uint8_t *used  = shm + 0x2000;
    struct uke_virtio_blk_req_hdr *hdr = (struct uke_virtio_blk_req_hdr *)(shm + 0x3000);
    uint8_t *wbuf = shm + 0x4000;
    uint8_t *st   = shm + 0x5000;

    hdr->type = VIRTIO_BLK_T_OUT; hdr->reserved = 0; hdr->sector = 5;
    memcpy(wbuf, "Hello Gunyah VirtIO-BLK!", 24);
    *st = 0xff;
    descs[0] = (struct uke_virtq_desc){ shm_ipa + 0x3000, 16, VIRTQ_DESC_F_NEXT, 1 };
    descs[1] = (struct uke_virtq_desc){ shm_ipa + 0x4000, 512, VIRTQ_DESC_F_NEXT, 2 };
    descs[2] = (struct uke_virtq_desc){ shm_ipa + 0x5000, 1, VIRTQ_DESC_F_WRITE, 0 };
    uint16_t head = 0, aidx = 1;
    memcpy(avail + 4, &head, 2);
    memcpy(avail + 2, &aidx, 2);
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_NOTIFY, 4, 0);
    assert(*st == VIRTIO_BLK_S_OK && g_irqs == 1 && dev.ops_write == 1 && dev.ops_err == 0);
    uint16_t uidx = 0;
    memcpy(&uidx, used + 2, 2);
    assert(uidx == 1);

    uint8_t *rbuf = shm + 0x6000;
    hdr->type = VIRTIO_BLK_T_IN; hdr->sector = 5;
    *st = 0xff;
    descs[1] = (struct uke_virtq_desc){ shm_ipa + 0x6000, 512, VIRTQ_DESC_F_NEXT | VIRTQ_DESC_F_WRITE, 2 };
    head = 0; aidx = 2;
    memcpy(avail + 4 + 2, &head, 2);
    memcpy(avail + 2, &aidx, 2);
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_NOTIFY, 4, 0);
    assert(*st == VIRTIO_BLK_S_OK && memcmp(rbuf, "Hello Gunyah VirtIO-BLK!", 24) == 0 && g_irqs == 2 && dev.ops_read == 1);

    hdr->type = VIRTIO_BLK_T_FLUSH; hdr->sector = 0;
    *st = 0xff;
    descs[0] = (struct uke_virtq_desc){ shm_ipa + 0x3000, 16, VIRTQ_DESC_F_NEXT, 2 };
    head = 0; aidx = 3;
    memcpy(avail + 4 + 4, &head, 2);
    memcpy(avail + 2, &aidx, 2);
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_NOTIFY, 4, 0);
    assert(*st == VIRTIO_BLK_S_OK && dev.ops_flush == 1 && g_irqs == 3);

    hdr->type = VIRTIO_BLK_T_IN; hdr->sector = 0;
    *st = 0xff;
    descs[0] = (struct uke_virtq_desc){ shm_ipa + 0x3000, 16, VIRTQ_DESC_F_NEXT, 1 };
    descs[1] = (struct uke_virtq_desc){ 0x80000000ULL, 512, VIRTQ_DESC_F_NEXT | VIRTQ_DESC_F_WRITE, 2 };
    head = 0; aidx = 4;
    memcpy(avail + 4 + 6, &head, 2);
    memcpy(avail + 2, &aidx, 2);
    uke_vblk_mmio_write(&dev, VMMIO_QUEUE_NOTIFY, 4, 0);
    assert(*st == VIRTIO_BLK_S_IOERR && dev.ops_err == 1);

    uke_vblk_close(&dev);
    free(shm);
    remove(disk_path);
    printf("PASS: virtio_blk host ASan/UBSan test (write/read/flush/oob-guard/irq)\n");
    return 0;
}
