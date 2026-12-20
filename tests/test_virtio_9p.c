// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit test for VirtIO-MMIO v2 9P2000.L host directory sharing.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "virtio_9p.h"

static int g_irqs = 0;
static void on_irq(void *ctx) { (void)ctx; g_irqs++; }

// Submit one 9P request through VirtIO-MMIO ring & return response bytes written
static uint32_t submit_9p(uke_virtio_9p_dev_t *d, uint8_t *shm, uint64_t shm_ipa,
                          uint16_t *avail_idx, const uint8_t *req, uint32_t req_len,
                          uint8_t *resp, uint32_t resp_cap) {
    uint64_t desc_off  = 0x0000;
    uint64_t avail_off = 0x1000;
    uint64_t used_off  = 0x2000;
    uint64_t req_off   = 0x4000;
    uint64_t resp_off  = 0x8000;

    memcpy(shm + req_off, req, req_len);
    memset(shm + resp_off, 0, resp_cap);

    struct uke_virtq_desc *descs = (struct uke_virtq_desc *)(shm + desc_off);
    descs[0].addr  = shm_ipa + req_off;
    descs[0].len   = req_len;
    descs[0].flags = VIRTQ_DESC_F_NEXT;
    descs[0].next  = 1;

    descs[1].addr  = shm_ipa + resp_off;
    descs[1].len   = resp_cap;
    descs[1].flags = VIRTQ_DESC_F_WRITE;
    descs[1].next  = 0;

    uint16_t slot = *avail_idx % 8u;
    *(uint16_t *)(shm + avail_off + 4 + slot * 2u) = 0;
    (*avail_idx)++;
    *(uint16_t *)(shm + avail_off + 2) = *avail_idx;

    uke_v9p_mmio_write(d, VMMIO_QUEUE_NOTIFY, 4, 0);

    uint16_t u_idx = *(uint16_t *)(shm + used_off + 2);
    assert(u_idx == *avail_idx);
    uint32_t wlen = *(uint32_t *)(shm + used_off + 4 + ((u_idx - 1u) % 8u) * 8u + 4);
    assert(wlen <= resp_cap);
    memcpy(resp, shm + resp_off, wlen);
    return wlen;
}

int main(void) {
    char tmpdir[] = "/tmp/uke_v9p_test_XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);

    uint8_t *shm = (uint8_t *)calloc(1, 128 * 1024);
    assert(shm != NULL);
    uint64_t shm_ipa = 0x84000000ULL;

    uke_virtio_9p_dev_t *d = (uke_virtio_9p_dev_t *)calloc(1, sizeof(*d));
    assert(d != NULL);
    assert(uke_v9p_init(d, tmpdir, "hostshare", shm, shm_ipa, 128 * 1024, on_irq, NULL) == 0);

    // 1. Verify VirtIO-MMIO identity & mount tag config space
    assert(uke_v9p_mmio_read(d, VMMIO_MAGIC_VALUE, 4) == VIRTIO_MMIO_MAGIC_VAL);
    assert(uke_v9p_mmio_read(d, VMMIO_DEVICE_ID, 4) == VIRTIO_DEV_ID_9P);
    uint16_t tag_len = (uint16_t)uke_v9p_mmio_read(d, VMMIO_CONFIG_BASE, 2);
    assert(tag_len == 9u);
    char tag_buf[16] = {0};
    for (uint16_t i = 0; i < tag_len; ++i) {
        tag_buf[i] = (char)uke_v9p_mmio_read(d, VMMIO_CONFIG_BASE + 2 + i, 1);
    }
    assert(strcmp(tag_buf, "hostshare") == 0);

    // Configure queue 0
    uke_v9p_mmio_write(d, VMMIO_QUEUE_SEL, 4, 0);
    uke_v9p_mmio_write(d, VMMIO_QUEUE_NUM, 4, 8);
    uke_v9p_mmio_write(d, VMMIO_QUEUE_DESC_LOW, 4, (uint32_t)(shm_ipa + 0x0000));
    uke_v9p_mmio_write(d, VMMIO_QUEUE_DESC_HIGH, 4, (uint32_t)((shm_ipa + 0x0000) >> 32));
    uke_v9p_mmio_write(d, VMMIO_QUEUE_AVAIL_LOW, 4, (uint32_t)(shm_ipa + 0x1000));
    uke_v9p_mmio_write(d, VMMIO_QUEUE_AVAIL_HIGH, 4, (uint32_t)((shm_ipa + 0x1000) >> 32));
    uke_v9p_mmio_write(d, VMMIO_QUEUE_USED_LOW, 4, (uint32_t)(shm_ipa + 0x2000));
    uke_v9p_mmio_write(d, VMMIO_QUEUE_USED_HIGH, 4, (uint32_t)((shm_ipa + 0x2000) >> 32));
    uke_v9p_mmio_write(d, VMMIO_QUEUE_READY, 4, 1);

    uint16_t aidx = 0;
    uint8_t req[512], resp[4096];

    // 2. TVERSION
    const char *ver = "9P2000.L";
    uint32_t len = 7 + 4 + 2 + 8;
    uke_v9p_wr32(req, len); req[4] = P9_TVERSION; uke_v9p_wr16(req + 5, 0xffff);
    uke_v9p_wr32(req + 7, 65536); uke_v9p_wr16(req + 11, 8); memcpy(req + 13, ver, 8);
    uint32_t rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(rl >= 13 && resp[4] == P9_RVERSION);

    // 3. TATTACH (root fid = 1)
    len = 7 + 4 + 4 + 2 + 2 + 4;
    memset(req, 0, len);
    uke_v9p_wr32(req, len); req[4] = P9_TATTACH; uke_v9p_wr16(req + 5, 1);
    uke_v9p_wr32(req + 7, 1); uke_v9p_wr32(req + 11, 0xffffffffu);
    rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(rl == 20 && resp[4] == P9_RATTACH && resp[7] == P9_QTDIR);

    // 4. TMKDIR "sub" under fid 1
    len = 7 + 4 + 2 + 3 + 4 + 4;
    uke_v9p_wr32(req, len); req[4] = P9_TMKDIR; uke_v9p_wr16(req + 5, 2);
    uke_v9p_wr32(req + 7, 1); uke_v9p_wr16(req + 11, 3); memcpy(req + 13, "sub", 3);
    uke_v9p_wr32(req + 16, 0755); uke_v9p_wr32(req + 20, 0);
    rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(rl == 20 && resp[4] == P9_RMKDIR && resp[7] == P9_QTDIR);

    // 5. TWALK from fid 1 -> "sub" -> ".." -> ".." (must stay clamped at root_dir, never escape!)
    len = 7 + 4 + 4 + 2 + (2 + 3) + (2 + 2) + (2 + 2);
    uke_v9p_wr32(req, len); req[4] = P9_TWALK; uke_v9p_wr16(req + 5, 3);
    uke_v9p_wr32(req + 7, 1); uke_v9p_wr32(req + 11, 2); uke_v9p_wr16(req + 15, 3);
    uke_v9p_wr16(req + 17, 3); memcpy(req + 19, "sub", 3);
    uke_v9p_wr16(req + 22, 2); memcpy(req + 24, "..", 2);
    uke_v9p_wr16(req + 26, 2); memcpy(req + 28, "..", 2);
    rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(resp[4] == P9_RWALK && uke_v9p_rd16(resp + 7) == 3u);
    assert(strcmp(uke_v9p_fid_find(d, 2)->relpath, "") == 0);

    // 6. TLCREATE "hello.txt" on fid 2, TWRITE, TREAD back
    len = 7 + 4 + 2 + 9 + 4 + 4 + 4;
    uke_v9p_wr32(req, len); req[4] = P9_TLCREATE; uke_v9p_wr16(req + 5, 4);
    uke_v9p_wr32(req + 7, 2); uke_v9p_wr16(req + 11, 9); memcpy(req + 13, "hello.txt", 9);
    uke_v9p_wr32(req + 22, P9_DOTL_RDWR); uke_v9p_wr32(req + 26, 0644); uke_v9p_wr32(req + 30, 0);
    rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(resp[4] == P9_RLCREATE);

    const char *msg = "Hello from macOS <-> Linux virtio-9p!";
    uint32_t mlen = (uint32_t)strlen(msg);
    len = 7 + 4 + 8 + 4 + mlen;
    uke_v9p_wr32(req, len); req[4] = P9_TWRITE; uke_v9p_wr16(req + 5, 5);
    uke_v9p_wr32(req + 7, 2); uke_v9p_wr64(req + 11, 0); uke_v9p_wr32(req + 19, mlen);
    memcpy(req + 23, msg, mlen);
    rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(resp[4] == P9_RWRITE && uke_v9p_rd32(resp + 7) == mlen);

    len = 7 + 4 + 8 + 4;
    uke_v9p_wr32(req, len); req[4] = P9_TREAD; uke_v9p_wr16(req + 5, 6);
    uke_v9p_wr32(req + 7, 2); uke_v9p_wr64(req + 11, 0); uke_v9p_wr32(req + 19, 128);
    rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(resp[4] == P9_RREAD && uke_v9p_rd32(resp + 7) == mlen);
    assert(memcmp(resp + 11, msg, mlen) == 0);

    // 7. TGETATTR + TSTATFS + TCLUNK
    len = 7 + 4 + 8;
    uke_v9p_wr32(req, len); req[4] = P9_TGETATTR; uke_v9p_wr16(req + 5, 7);
    uke_v9p_wr32(req + 7, 2); uke_v9p_wr64(req + 11, 0x7ffULL);
    rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(rl == 160u && resp[4] == P9_RGETATTR && uke_v9p_rd64(resp + 56) == mlen);

    len = 7 + 4;
    uke_v9p_wr32(req, len); req[4] = P9_TSTATFS; uke_v9p_wr16(req + 5, 8);
    uke_v9p_wr32(req + 7, 1);
    rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(rl == 67u && resp[4] == P9_RSTATFS && uke_v9p_rd32(resp + 7) == 0x01021997u);

    // 8. TUNLINKAT "hello.txt" & rmdir "sub"
    len = 7 + 4 + 2 + 9 + 4;
    uke_v9p_wr32(req, len); req[4] = P9_TUNLINKAT; uke_v9p_wr16(req + 5, 9);
    uke_v9p_wr32(req + 7, 1); uke_v9p_wr16(req + 11, 9); memcpy(req + 13, "hello.txt", 9);
    uke_v9p_wr32(req + 22, 0);
    rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(resp[4] == P9_RUNLINKAT);

    len = 7 + 4 + 2 + 3 + 4;
    uke_v9p_wr32(req, len); req[4] = P9_TUNLINKAT; uke_v9p_wr16(req + 5, 10);
    uke_v9p_wr32(req + 7, 1); uke_v9p_wr16(req + 11, 3); memcpy(req + 13, "sub", 3);
    uke_v9p_wr32(req + 20, 0x200u); // AT_REMOVEDIR
    rl = submit_9p(d, shm, shm_ipa, &aidx, req, len, resp, sizeof(resp));
    assert(resp[4] == P9_RUNLINKAT);

    assert(g_irqs == 11);
    uke_v9p_close(d);
    free(d);
    free(shm);
    rmdir(tmpdir);
    printf("PASS: virtio_9p host ASan/UBSan test (9P2000.L/mkdir/walk-clamp/create/rw/statfs/unlink/irq=%d)\n", g_irqs);
    return 0;
}
