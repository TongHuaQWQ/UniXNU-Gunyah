#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <fcntl.h>
#include "virtio_net.h"

static int g_irqs = 0;
static void on_irq(void *ctx) { (void)ctx; g_irqs++; }

int main(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    fcntl(sv[1], F_SETFL, O_NONBLOCK);

    const uint64_t shm_ipa = 0x84000000ULL;
    const size_t shm_sz = 256 * 1024;
    uint8_t *shm = (uint8_t *)calloc(1, shm_sz);
    assert(shm != NULL);

    uke_virtio_net_dev_t dev;
    assert(uke_vnet_init_with_fd(&dev, sv[0], "utun9", shm, shm_ipa, shm_sz, on_irq, NULL) == 0);
    assert(uke_vnet_mmio_read(&dev, VMMIO_MAGIC_VALUE, 4) == VIRTIO_MMIO_MAGIC_VAL);
    assert(uke_vnet_mmio_read(&dev, VMMIO_VERSION, 4) == 2u);
    assert(uke_vnet_mmio_read(&dev, VMMIO_DEVICE_ID, 4) == VIRTIO_DEV_ID_NET);
    assert((uke_vnet_mmio_read(&dev, VMMIO_CONFIG_BASE + 0, 1) & 0xffu) == 0x02u);

    // Setup Queue 0 (RX)
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_SEL, 4, 0);
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_NUM, 4, 8);
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_DESC_LOW,  4, (uint32_t)(shm_ipa + 0x0000));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_DESC_HIGH, 4, (uint32_t)(shm_ipa >> 32));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_AVAIL_LOW, 4, (uint32_t)(shm_ipa + 0x1000));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_AVAIL_HIGH,4, (uint32_t)(shm_ipa >> 32));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_USED_LOW,  4, (uint32_t)(shm_ipa + 0x2000));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_USED_HIGH, 4, (uint32_t)(shm_ipa >> 32));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_READY,     4, 1);

    struct uke_virtq_desc *rx_descs = (struct uke_virtq_desc *)(shm + 0x0000);
    uint8_t *rx_avail = shm + 0x1000;
    uint8_t *rx_used  = shm + 0x2000;
    rx_descs[0] = (struct uke_virtq_desc){ shm_ipa + 0x8000, 1600, VIRTQ_DESC_F_WRITE, 0 };
    rx_descs[1] = (struct uke_virtq_desc){ shm_ipa + 0x9000, 1600, VIRTQ_DESC_F_WRITE, 0 };
    uint16_t r0 = 0, r1 = 1, ra = 2;
    memcpy(rx_avail + 4, &r0, 2);
    memcpy(rx_avail + 6, &r1, 2);
    memcpy(rx_avail + 2, &ra, 2);

    // Setup Queue 1 (TX)
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_SEL, 4, 1);
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_NUM, 4, 8);
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_DESC_LOW,  4, (uint32_t)(shm_ipa + 0x3000));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_DESC_HIGH, 4, (uint32_t)(shm_ipa >> 32));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_AVAIL_LOW, 4, (uint32_t)(shm_ipa + 0x4000));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_AVAIL_HIGH,4, (uint32_t)(shm_ipa >> 32));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_USED_LOW,  4, (uint32_t)(shm_ipa + 0x5000));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_USED_HIGH, 4, (uint32_t)(shm_ipa >> 32));
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_READY,     4, 1);

    struct uke_virtq_desc *tx_descs = (struct uke_virtq_desc *)(shm + 0x3000);
    uint8_t *tx_avail = shm + 0x4000;

    // 1. ARP request for 10.0.2.2 -> ARP reply injected into RX[0]
    uint8_t *tx_hdr = shm + 0x6000;
    uint8_t *tx_frm = shm + 0x6100;
    memset(tx_hdr, 0, UKE_VNET_HDR_LEN);
    memset(tx_frm, 0xff, 6);
    memcpy(tx_frm + 6, dev.guest_mac, 6);
    tx_frm[12] = 0x08; tx_frm[13] = 0x06;
    uint8_t arp[28] = {
        0x00,0x01, 0x08,0x00, 6, 4, 0x00,0x01,
        0x02,0x55,0x4b,0x45,0x00,0x01, 10,0,2,15,
        0,0,0,0,0,0, 10,0,2,2
    };
    memcpy(tx_frm + 14, arp, 28);
    tx_descs[0] = (struct uke_virtq_desc){ shm_ipa + 0x6000, UKE_VNET_HDR_LEN, VIRTQ_DESC_F_NEXT, 1 };
    tx_descs[1] = (struct uke_virtq_desc){ shm_ipa + 0x6100, 42, 0, 0 };
    uint16_t th = 0, ta = 1;
    memcpy(tx_avail + 4, &th, 2);
    memcpy(tx_avail + 2, &ta, 2);
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_NOTIFY, 4, 1);
    assert(dev.arp_replies == 1 && dev.rx_pkts == 1 && dev.tx_pkts == 1 && g_irqs >= 2);
    uint16_t rx_uidx = 0;
    memcpy(&rx_uidx, rx_used + 2, 2);
    assert(rx_uidx == 1);

    // 2. IPv4 TX -> arrives on sv[1] with 4B AF_INET header
    memcpy(tx_frm + 0, dev.gw_mac, 6);
    memcpy(tx_frm + 6, dev.guest_mac, 6);
    tx_frm[12] = 0x08; tx_frm[13] = 0x00;
    const uint8_t fake_ip[20] = {0x45,0,0,20, 0,1,0,0, 64,17,0,0, 10,0,2,15, 8,8,8,8};
    memcpy(tx_frm + 14, fake_ip, 20);
    tx_descs[1].len = 34;
    ta = 2;
    memcpy(tx_avail + 6, &th, 2);
    memcpy(tx_avail + 2, &ta, 2);
    uke_vnet_mmio_write(&dev, VMMIO_QUEUE_NOTIFY, 4, 1);
    uint8_t got[64] = {0};
    ssize_t n = read(sv[1], got, sizeof(got));
    assert(n == 24 && memcmp(got + 4, fake_ip, 20) == 0);

    // 3. IPv4 RX from sv[1] -> uke_vnet_poll_rx injects into RX[1]
    assert(write(sv[1], got, 24) == 24);
    assert(uke_vnet_poll_rx(&dev) == 1);
    assert(dev.rx_pkts == 2);
    uint8_t *rx1 = shm + 0x9000 + UKE_VNET_HDR_LEN;
    assert(rx1[12] == 0x08 && rx1[13] == 0x00 && memcmp(rx1 + 14, fake_ip, 20) == 0);

    uke_vnet_close(&dev);
    close(sv[1]);
    free(shm);
    printf("PASS: virtio_net host ASan/UBSan test (ARP/IPv4-TX/IPv4-RX/utun-loop/irq=%d)\n", g_irqs);
    return 0;
}
