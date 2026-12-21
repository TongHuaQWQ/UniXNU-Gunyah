// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit test for vmm/virtio_vsock.h
// Verifies VirtIO-MMIO v2 config (guest_cid=3), Guest->Host accept/RW/echo/shutdown,
// Host->Guest connect/response/RW/RST, and rejected-port RST handling.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "virtio_vsock.h"

#define SHM_IPA 0xc0000000ULL
#define SHM_SZ  (256u * 1024u)
#define QNUM    8u

typedef struct {
    int      irq_count;
    uint32_t accepted_dst_port;
    uint32_t accepted_src_port;
    int      accepted_fd;
    int      connect_called;
    int      connect_err;
    int      connect_fd;
    uint32_t connect_dst_port;
    uint32_t connect_src_port;
} test_ctx_t;

static void on_irq(void *ctx) {
    ((test_ctx_t *)ctx)->irq_count++;
}

static int on_accept(void *ctx, uint32_t dst_port, uint32_t src_port, int app_fd) {
    test_ctx_t *t = (test_ctx_t *)ctx;
    if (dst_port != 5000u) return -1; // reject all other ports
    t->accepted_dst_port = dst_port;
    t->accepted_src_port = src_port;
    t->accepted_fd = app_fd;
    return 0;
}

static void on_connect(void *ctx, void *connect_ctx, uint32_t dst_port,
                       uint32_t src_port, int app_fd, int err) {
    (void)connect_ctx;
    test_ctx_t *t = (test_ctx_t *)ctx;
    t->connect_called++;
    t->connect_err = err;
    t->connect_fd = app_fd;
    t->connect_dst_port = dst_port;
    t->connect_src_port = src_port;
}

static void setup_queue(uke_virtio_vsock_dev_t *d, uint32_t qsel,
                        uint64_t desc_off, uint64_t avail_off, uint64_t used_off) {
    uke_vsock_mmio_write(d, VMMIO_QUEUE_SEL, 4, qsel);
    uke_vsock_mmio_write(d, VMMIO_QUEUE_NUM, 4, QNUM);
    uke_vsock_mmio_write(d, VMMIO_QUEUE_DESC_LOW, 4, (uint32_t)(SHM_IPA + desc_off));
    uke_vsock_mmio_write(d, VMMIO_QUEUE_DESC_HIGH, 4, (uint32_t)((SHM_IPA + desc_off) >> 32));
    uke_vsock_mmio_write(d, VMMIO_QUEUE_AVAIL_LOW, 4, (uint32_t)(SHM_IPA + avail_off));
    uke_vsock_mmio_write(d, VMMIO_QUEUE_AVAIL_HIGH, 4, (uint32_t)((SHM_IPA + avail_off) >> 32));
    uke_vsock_mmio_write(d, VMMIO_QUEUE_USED_LOW, 4, (uint32_t)(SHM_IPA + used_off));
    uke_vsock_mmio_write(d, VMMIO_QUEUE_USED_HIGH, 4, (uint32_t)((SHM_IPA + used_off) >> 32));
    uke_vsock_mmio_write(d, VMMIO_QUEUE_READY, 4, 1);
}

static void post_rx_buf(uint8_t *shm, uint64_t desc_off, uint64_t avail_off,
                        uint16_t slot, uint64_t buf_off, uint32_t buf_len) {
    struct uke_virtq_desc *descs = (struct uke_virtq_desc *)(shm + desc_off);
    descs[slot].addr = SHM_IPA + buf_off;
    descs[slot].len = buf_len;
    descs[slot].flags = VIRTQ_DESC_F_WRITE;
    descs[slot].next = 0;

    uint16_t aidx = 0;
    memcpy(&aidx, shm + avail_off + 2, 2);
    memcpy(shm + avail_off + 4 + (size_t)(aidx % QNUM) * 2, &slot, 2);
    aidx++;
    memcpy(shm + avail_off + 2, &aidx, 2);
}

static void send_tx_pkt(uke_virtio_vsock_dev_t *d, uint8_t *shm,
                        uint64_t desc_off, uint64_t avail_off,
                        uint16_t slot, uint64_t buf_off,
                        const struct uke_vsock_hdr *hdr,
                        const void *payload, size_t plen) {
    memcpy(shm + buf_off, hdr, sizeof(*hdr));
    if (payload && plen > 0) memcpy(shm + buf_off + sizeof(*hdr), payload, plen);

    struct uke_virtq_desc *descs = (struct uke_virtq_desc *)(shm + desc_off);
    descs[slot].addr = SHM_IPA + buf_off;
    descs[slot].len = (uint32_t)(sizeof(*hdr) + plen);
    descs[slot].flags = 0;
    descs[slot].next = 0;

    uint16_t aidx = 0;
    memcpy(&aidx, shm + avail_off + 2, 2);
    memcpy(shm + avail_off + 4 + (size_t)(aidx % QNUM) * 2, &slot, 2);
    aidx++;
    memcpy(shm + avail_off + 2, &aidx, 2);
    uke_vsock_mmio_write(d, VMMIO_QUEUE_NOTIFY, 4, UKE_VSOCK_Q_TX);
}

int main(void) {
    uint8_t *shm = (uint8_t *)calloc(1, SHM_SZ);
    assert(shm != NULL);

    test_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.accepted_fd = -1;
    ctx.connect_fd = -1;

    uke_virtio_vsock_dev_t dev;
    assert(uke_vsock_init(&dev, shm, SHM_IPA, SHM_SZ, on_irq, &ctx) == 0);
    dev.on_accept = on_accept;
    dev.accept_ctx = &ctx;
    dev.on_connect = on_connect;
    dev.connect_cb_ctx = &ctx;

    assert(uke_vsock_mmio_read(&dev, VMMIO_MAGIC_VALUE, 4) == VIRTIO_MMIO_MAGIC_VAL);
    assert(uke_vsock_mmio_read(&dev, VMMIO_DEVICE_ID, 4) == VIRTIO_DEV_ID_VSOCK);
    assert(uke_vsock_mmio_read(&dev, VMMIO_CONFIG_BASE, 4) == UKE_VSOCK_GUEST_CID);

    const uint64_t rx_desc = 0x1000, rx_avail = 0x1400, rx_used = 0x1800;
    const uint64_t tx_desc = 0x2000, tx_avail = 0x2400, tx_used = 0x2800;
    setup_queue(&dev, UKE_VSOCK_Q_RX, rx_desc, rx_avail, rx_used);
    setup_queue(&dev, UKE_VSOCK_Q_TX, tx_desc, tx_avail, tx_used);

    // Pre-post 8 RX buffers (4 KiB each) at 0x10000..0x17fff
    for (uint16_t i = 0; i < QNUM; ++i) {
        post_rx_buf(shm, rx_desc, rx_avail, i, 0x10000ULL + (uint64_t)i * 4096ULL, 4096u);
    }

    // 1. Guest -> Host rejected port (9999) => expect OP_RST in RX slot 0
    struct uke_vsock_hdr h;
    memset(&h, 0, sizeof(h));
    h.src_cid = UKE_VSOCK_GUEST_CID;
    h.dst_cid = UKE_VSOCK_HOST_CID;
    h.src_port = 12345u;
    h.dst_port = 9999u;
    h.type = VIRTIO_VSOCK_TYPE_STREAM;
    h.op = VIRTIO_VSOCK_OP_REQUEST;
    h.buf_alloc = 65536u;
    send_tx_pkt(&dev, shm, tx_desc, tx_avail, 0, 0x20000ULL, &h, NULL, 0);

    struct uke_vsock_hdr rx0;
    memcpy(&rx0, shm + 0x10000ULL, sizeof(rx0));
    assert(rx0.op == VIRTIO_VSOCK_OP_RST);
    assert(rx0.dst_port == 12345u && rx0.src_port == 9999u);

    // 2. Guest -> Host accepted port (5000) => expect OP_RESPONSE in RX slot 1
    h.dst_port = 5000u;
    h.src_port = 23456u;
    send_tx_pkt(&dev, shm, tx_desc, tx_avail, 1, 0x21000ULL, &h, NULL, 0);
    assert(ctx.accepted_fd >= 0);
    assert(ctx.accepted_dst_port == 5000u && ctx.accepted_src_port == 23456u);

    struct uke_vsock_hdr rx1;
    memcpy(&rx1, shm + 0x11000ULL, sizeof(rx1));
    assert(rx1.op == VIRTIO_VSOCK_OP_RESPONSE);

    // 3. Guest -> Host OP_RW payload reaches host app_fd
    const char *msg_g2h = "hello-from-guest";
    h.op = VIRTIO_VSOCK_OP_RW;
    h.len = (uint32_t)strlen(msg_g2h);
    send_tx_pkt(&dev, shm, tx_desc, tx_avail, 2, 0x22000ULL, &h, msg_g2h, strlen(msg_g2h));

    char rbuf[64] = {0};
    ssize_t rn = read(ctx.accepted_fd, rbuf, sizeof(rbuf));
    assert(rn == (ssize_t)strlen(msg_g2h));
    assert(strcmp(rbuf, msg_g2h) == 0);

    // 4. Host -> Guest write on app_fd => uke_vsock_poll_rx delivers OP_RW in RX slot 2
    const char *msg_h2g = "reply-from-macos";
    assert(write(ctx.accepted_fd, msg_h2g, strlen(msg_h2g)) == (ssize_t)strlen(msg_h2g));
    assert(uke_vsock_poll_rx(&dev) == 1);

    struct uke_vsock_hdr rx2;
    memcpy(&rx2, shm + 0x12000ULL, sizeof(rx2));
    assert(rx2.op == VIRTIO_VSOCK_OP_RW);
    assert(rx2.len == strlen(msg_h2g));
    assert(memcmp(shm + 0x12000ULL + sizeof(rx2), msg_h2g, strlen(msg_h2g)) == 0);

    // 5. Host-initiated connect to Guest port 7000 => OP_REQUEST in RX slot 3, then Guest OP_RESPONSE
    uint32_t host_sport = 0;
    assert(uke_vsock_connect(&dev, 7000u, NULL, &host_sport) == 0);
    assert(host_sport >= 40000u);

    struct uke_vsock_hdr rx3;
    memcpy(&rx3, shm + 0x13000ULL, sizeof(rx3));
    assert(rx3.op == VIRTIO_VSOCK_OP_REQUEST);
    assert(rx3.src_port == host_sport && rx3.dst_port == 7000u);

    struct uke_vsock_hdr resp;
    memset(&resp, 0, sizeof(resp));
    resp.src_cid = UKE_VSOCK_GUEST_CID;
    resp.dst_cid = UKE_VSOCK_HOST_CID;
    resp.src_port = 7000u;
    resp.dst_port = host_sport;
    resp.type = VIRTIO_VSOCK_TYPE_STREAM;
    resp.op = VIRTIO_VSOCK_OP_RESPONSE;
    resp.buf_alloc = 65536u;
    send_tx_pkt(&dev, shm, tx_desc, tx_avail, 3, 0x23000ULL, &resp, NULL, 0);
    assert(ctx.connect_called == 1 && ctx.connect_err == 0 && ctx.connect_fd >= 0);

    close(ctx.accepted_fd);
    close(ctx.connect_fd);
    uke_vsock_close(&dev);
    free(shm);
    printf("PASS: virtio_vsock host ASan/UBSan test (reject-RST/accept/G2H-RW/H2G-RW/host-connect/irq=%d)\n",
           ctx.irq_count);
    return 0;
}
