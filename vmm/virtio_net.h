// SPDX-License-Identifier: BSD-2-Clause-Patent
// Self-contained VirtIO-MMIO v2 (modern) + VirtIO-NET backend for uke-vmm on SM7675 Gunyah.
// Bridges Guest L2 Ethernet frames <-> macOS L3 utun + pf NAT (10.0.2.15/24 -> gw 10.0.2.2)
// with built-in ARP responder and zero-copy restricted-dma-pool + Gunyah Doorbell SPI 17.
#ifndef UKE_VIRTIO_NET_H
#define UKE_VIRTIO_NET_H

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __APPLE__
#include <net/if.h>
#include <net/if_utun.h>
#include <sys/kern_control.h>
#include <sys/sys_domain.h>
#endif

#include "virtio_blk.h"

#define UKE_VIRTIO_NET_BASE        0x0a000200ULL
#define UKE_VIRTIO_NET_SIZE        0x00000200ULL
#define UKE_VIRTIO_NET_SPI         17u
#define UKE_VIRTIO_NET_BELL_LABEL  0x4e455430u // "NET0"

#define VIRTIO_DEV_ID_NET          1u
#define VIRTIO_NET_F_MAC           (1ULL << 5)
#define VIRTIO_NET_F_STATUS        (1ULL << 16)
#define VIRTIO_NET_S_LINK_UP       1u
#define UKE_VNET_Q_MAX             64u // >= 2 + MAX_SKB_FRAGS (19); deeper ring with 4 MiB SHM prevents TX drops
#define UKE_VNET_HDR_LEN           12u // struct virtio_net_hdr_v1

typedef struct {
    uint32_t num;
    uint32_t ready;
    uint64_t desc_ipa;
    uint64_t avail_ipa;
    uint64_t used_ipa;
    uint16_t last_avail_idx;
} uke_vnet_queue_t;

typedef struct {
    int       active;
    int       utun_fd;
    char      ifname[32];
    uint8_t   guest_mac[6];
    uint8_t   gw_mac[6];
    uint32_t  gw_ip_be;    // 10.0.2.2 (network byte order)
    uint32_t  guest_ip_be; // 10.0.2.15 (network byte order)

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

    // Queue 0 = RX, Queue 1 = TX
    uke_vnet_queue_t q[2];

    // IRQ callback (Gunyah doorbell SPI 17)
    uke_virtio_irq_fn raise_irq;
    void     *irq_ctx;

    // Stats
    uint64_t  tx_pkts;
    uint64_t  rx_pkts;
    uint64_t  arp_replies;
    uint64_t  drops;
} uke_virtio_net_dev_t;

static inline void *uke_vnet_gpa_to_va(const uke_virtio_net_dev_t *d, uint64_t ipa, uint64_t len) {
    if (!d || !d->shm_va || len == 0 || ipa < d->shm_ipa) return NULL;
    uint64_t off = ipa - d->shm_ipa;
    if (off > d->shm_size || len > d->shm_size - off) return NULL;
    return d->shm_va + off;
}

static inline void uke_vnet_reset(uke_virtio_net_dev_t *d) {
    d->driver_features = 0;
    d->device_features_sel = 0;
    d->driver_features_sel = 0;
    d->queue_sel = 0;
    d->status = 0;
    d->interrupt_status = 0;
    memset(d->q, 0, sizeof(d->q));
}

#ifdef __APPLE__
static inline int uke_vnet_open_utun(char *ifname_out, size_t ifname_cap) {
    int fd = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
    if (fd < 0) return -1;

    struct ctl_info info;
    memset(&info, 0, sizeof(info));
    strncpy(info.ctl_name, UTUN_CONTROL_NAME, sizeof(info.ctl_name) - 1);
    if (ioctl(fd, CTLIOCGINFO, &info) < 0) {
        close(fd);
        return -1;
    }

    struct sockaddr_ctl sc;
    memset(&sc, 0, sizeof(sc));
    sc.sc_len = sizeof(sc);
    sc.sc_family = AF_SYSTEM;
    sc.ss_sysaddr = AF_SYS_CONTROL;
    sc.sc_id = info.ctl_id;
    sc.sc_unit = 0; // auto-assign next free utun unit
    if (connect(fd, (struct sockaddr *)&sc, sizeof(sc)) < 0) {
        close(fd);
        return -1;
    }

    socklen_t len = (socklen_t)ifname_cap;
    if (getsockopt(fd, SYSPROTO_CONTROL, UTUN_OPT_IFNAME, ifname_out, &len) < 0) {
        close(fd);
        return -1;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    return fd;
}

static inline void uke_vnet_setup_macos_nat(const char *ifname) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "ifconfig %s inet 10.0.2.2 10.0.2.15 netmask 255.255.255.0 mtu 1500 up >/dev/null 2>&1; "
             "route -n delete -host 10.0.2.15 >/dev/null 2>&1 || true; "
             "route -n add -host 10.0.2.15 -interface %s >/dev/null 2>&1 || true; "
             "route -n delete -net 10.0.2.0/24 >/dev/null 2>&1 || true; "
             "route -n add -net 10.0.2.0/24 -interface %s >/dev/null 2>&1 || true; "
             "sysctl -w net.inet.ip.forwarding=1 >/dev/null 2>&1 || true; "
             "EXT_IF=$(route -n get default 2>/dev/null | awk '/interface:/{print $2; exit}'); "
             "if [ -n \"$EXT_IF\" ]; then "
             "  printf 'nat on %%s from 10.0.2.0/24 to any -> (%%s)\\npass all\\n' \"$EXT_IF\" \"$EXT_IF\" | pfctl -ef - >/dev/null 2>&1 || true; "
             "  pfctl -e >/dev/null 2>&1 || true; "
             "fi",
             ifname, ifname, ifname);
    (void)system(cmd);
}
#endif

static inline int uke_vnet_init_with_fd(uke_virtio_net_dev_t *d, int fd, const char *ifname,
                                        void *shm_va, uint64_t shm_ipa, uint64_t shm_size,
                                        uke_virtio_irq_fn raise_irq, void *irq_ctx) {
    memset(d, 0, sizeof(*d));
    d->utun_fd = fd;
    if (ifname) strncpy(d->ifname, ifname, sizeof(d->ifname) - 1);
    d->active = (fd >= 0) ? 1 : 0;

    static const uint8_t kGuestMac[6] = {0x02, 0x55, 0x4b, 0x45, 0x00, 0x01};
    static const uint8_t kGwMac[6]    = {0x02, 0x55, 0x4b, 0x45, 0x00, 0x02};
    memcpy(d->guest_mac, kGuestMac, 6);
    memcpy(d->gw_mac, kGwMac, 6);
    d->gw_ip_be    = htonl(0x0a000202u); // 10.0.2.2
    d->guest_ip_be = htonl(0x0a00020fu); // 10.0.2.15

    d->shm_va = (uint8_t *)shm_va;
    d->shm_ipa = shm_ipa;
    d->shm_size = shm_size;
    d->device_features = VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM |
                         VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS;
    d->raise_irq = raise_irq;
    d->irq_ctx = irq_ctx;
    return d->active ? 0 : -1;
}

static inline int uke_vnet_init(uke_virtio_net_dev_t *d,
                                void *shm_va, uint64_t shm_ipa, uint64_t shm_size,
                                uke_virtio_irq_fn raise_irq, void *irq_ctx) {
    memset(d, 0, sizeof(*d));
    d->utun_fd = -1;
#ifdef __APPLE__
    char ifname[32] = {0};
    int fd = uke_vnet_open_utun(ifname, sizeof(ifname));
    if (fd < 0) return -1;
    uke_vnet_setup_macos_nat(ifname);
    return uke_vnet_init_with_fd(d, fd, ifname, shm_va, shm_ipa, shm_size, raise_irq, irq_ctx);
#else
    (void)shm_va; (void)shm_ipa; (void)shm_size; (void)raise_irq; (void)irq_ctx;
    return -1;
#endif
}

static inline void uke_vnet_close(uke_virtio_net_dev_t *d) {
    if (d && d->utun_fd >= 0) {
        close(d->utun_fd);
        d->utun_fd = -1;
    }
    if (d) d->active = 0;
}

// Push a complete L2 Ethernet frame into Guest RX queue (Queue 0)
static inline int uke_vnet_inject_rx(uke_virtio_net_dev_t *d, const uint8_t *eth_frame, size_t eth_len) {
    uke_vnet_queue_t *rq = &d->q[0];
    if (!d->active || !rq->ready || rq->num == 0 || rq->num > UKE_VNET_Q_MAX) return -1;

    const uint64_t desc_bytes  = (uint64_t)rq->num * sizeof(struct uke_virtq_desc);
    const uint64_t avail_bytes = 6ULL + (uint64_t)rq->num * 2ULL;
    const uint64_t used_bytes  = 6ULL + (uint64_t)rq->num * sizeof(struct uke_virtq_used_elem);

    const struct uke_virtq_desc *descs =
        (const struct uke_virtq_desc *)uke_vnet_gpa_to_va(d, rq->desc_ipa, desc_bytes);
    const uint8_t *avail = (const uint8_t *)uke_vnet_gpa_to_va(d, rq->avail_ipa, avail_bytes);
    uint8_t *used = (uint8_t *)uke_vnet_gpa_to_va(d, rq->used_ipa, used_bytes);
    if (!descs || !avail || !used) {
        d->drops++;
        return -1;
    }

    __sync_synchronize();
    uint16_t avail_idx = 0;
    memcpy(&avail_idx, avail + 2, 2);
    if (rq->last_avail_idx == avail_idx) {
        d->drops++;
        return -1; // RX ring empty
    }

    const uint16_t slot = rq->last_avail_idx % (uint16_t)rq->num;
    uint16_t head = 0;
    memcpy(&head, avail + 4 + (size_t)slot * 2, 2);
    rq->last_avail_idx++;

    uint8_t pkt[UKE_VNET_HDR_LEN + 1600];
    if (eth_len > 1600) eth_len = 1600;
    memset(pkt, 0, UKE_VNET_HDR_LEN);
    memcpy(pkt + UKE_VNET_HDR_LEN, eth_frame, eth_len);
    size_t total = UKE_VNET_HDR_LEN + eth_len;

    size_t copied = 0;
    uint16_t cur = head;
    uint16_t guard = 0;
    while (cur < rq->num && guard < rq->num && copied < total) {
        struct uke_virtq_desc seg = descs[cur];
        if ((seg.flags & VIRTQ_DESC_F_WRITE) && seg.len > 0) {
            uint8_t *dst = (uint8_t *)uke_vnet_gpa_to_va(d, seg.addr, seg.len);
            if (!dst) break;
            size_t n = total - copied;
            if (n > seg.len) n = seg.len;
            memcpy(dst, pkt + copied, n);
            copied += n;
        }
        if (!(seg.flags & VIRTQ_DESC_F_NEXT)) break;
        cur = seg.next;
        guard++;
    }

    uint16_t used_idx = 0;
    memcpy(&used_idx, used + 2, 2);
    const uint16_t uslot = used_idx % (uint16_t)rq->num;
    struct uke_virtq_used_elem ue = { (uint32_t)head, (uint32_t)copied };
    memcpy(used + 4 + (size_t)uslot * sizeof(ue), &ue, sizeof(ue));
    used_idx++;
    __sync_synchronize();
    memcpy(used + 2, &used_idx, 2);
    __sync_synchronize();

    d->rx_pkts++;
    d->interrupt_status |= 1u;
    if (d->raise_irq) d->raise_irq(d->irq_ctx);
    return 0;
}

static inline void uke_vnet_handle_arp(uke_virtio_net_dev_t *d, const uint8_t *eth, size_t len) {
    // Minimal ARP responder for gateway 10.0.2.2 (Ethernet + ARP = 14 + 28 = 42 bytes)
    if (len < 42) return;
    const uint8_t *arp = eth + 14;
    uint16_t oper = (uint16_t)((arp[6] << 8) | arp[7]);
    if (oper != 1u) return; // only ARP Request
    uint32_t tpa = 0;
    memcpy(&tpa, arp + 24, 4);
    if (tpa != d->gw_ip_be) return;

    uint8_t rep[42];
    memcpy(rep + 0,  eth + 6, 6);    // dst MAC = requester
    memcpy(rep + 6,  d->gw_mac, 6);  // src MAC = gateway
    rep[12] = 0x08; rep[13] = 0x06;  // EtherType ARP
    rep[14] = 0x00; rep[15] = 0x01;  // HTYPE Ethernet
    rep[16] = 0x08; rep[17] = 0x00;  // PTYPE IPv4
    rep[18] = 6;    rep[19] = 4;     // HLEN/PLEN
    rep[20] = 0x00; rep[21] = 0x02;  // OPER Reply
    memcpy(rep + 22, d->gw_mac, 6);  // SHA = gateway MAC
    memcpy(rep + 28, &d->gw_ip_be, 4); // SPA = 10.0.2.2
    memcpy(rep + 32, arp + 8, 6);    // THA = requester MAC
    memcpy(rep + 38, arp + 14, 4);   // TPA = requester IP

    d->arp_replies++;
    (void)uke_vnet_inject_rx(d, rep, sizeof(rep));
}

static inline void uke_vnet_process_tx(uke_virtio_net_dev_t *d) {
    uke_vnet_queue_t *tq = &d->q[1];
    if (!d->active || !tq->ready || tq->num == 0 || tq->num > UKE_VNET_Q_MAX) return;

    const uint64_t desc_bytes  = (uint64_t)tq->num * sizeof(struct uke_virtq_desc);
    const uint64_t avail_bytes = 6ULL + (uint64_t)tq->num * 2ULL;
    const uint64_t used_bytes  = 6ULL + (uint64_t)tq->num * sizeof(struct uke_virtq_used_elem);

    const struct uke_virtq_desc *descs =
        (const struct uke_virtq_desc *)uke_vnet_gpa_to_va(d, tq->desc_ipa, desc_bytes);
    const uint8_t *avail = (const uint8_t *)uke_vnet_gpa_to_va(d, tq->avail_ipa, avail_bytes);
    uint8_t *used = (uint8_t *)uke_vnet_gpa_to_va(d, tq->used_ipa, used_bytes);
    if (!descs || !avail || !used) {
        d->drops++;
        return;
    }

    __sync_synchronize();
    uint16_t avail_idx = 0;
    memcpy(&avail_idx, avail + 2, 2);
    uint16_t used_idx = 0;
    memcpy(&used_idx, used + 2, 2);
    int did_work = 0;

    while (tq->last_avail_idx != avail_idx) {
        const uint16_t slot = tq->last_avail_idx % (uint16_t)tq->num;
        uint16_t head = 0;
        memcpy(&head, avail + 4 + (size_t)slot * 2, 2);
        tq->last_avail_idx++;

        uint8_t frame[UKE_VNET_HDR_LEN + 1600];
        size_t flen = 0;
        uint16_t cur = head;
        uint16_t guard = 0;
        while (cur < tq->num && guard < tq->num) {
            struct uke_virtq_desc seg = descs[cur];
            if (seg.len > 0) {
                const uint8_t *src = (const uint8_t *)uke_vnet_gpa_to_va(d, seg.addr, seg.len);
                if (src && flen + seg.len <= sizeof(frame)) {
                    memcpy(frame + flen, src, seg.len);
                    flen += seg.len;
                }
            }
            if (!(seg.flags & VIRTQ_DESC_F_NEXT)) break;
            cur = seg.next;
            guard++;
        }

        const uint16_t uslot = used_idx % (uint16_t)tq->num;
        struct uke_virtq_used_elem ue = { (uint32_t)head, 0u };
        memcpy(used + 4 + (size_t)uslot * sizeof(ue), &ue, sizeof(ue));
        used_idx++;
        did_work = 1;

        if (flen >= UKE_VNET_HDR_LEN + 14) {
            const uint8_t *eth = frame + UKE_VNET_HDR_LEN;
            size_t eth_len = flen - UKE_VNET_HDR_LEN;
            uint16_t etype = (uint16_t)((eth[12] << 8) | eth[13]);
            d->tx_pkts++;
            if (etype == 0x0806u) {
                uke_vnet_handle_arp(d, eth, eth_len);
            } else if (etype == 0x0800u && eth_len > 14 && d->utun_fd >= 0) {
                uint8_t tun_pkt[4 + 1600];
                uint32_t af = htonl(AF_INET);
                memcpy(tun_pkt, &af, 4);
                size_t ip_len = eth_len - 14;
                if (ip_len > 1600) ip_len = 1600;
                memcpy(tun_pkt + 4, eth + 14, ip_len);
                (void)write(d->utun_fd, tun_pkt, 4 + ip_len);
            }
        }
    }

    if (did_work) {
        __sync_synchronize();
        memcpy(used + 2, &used_idx, 2);
        __sync_synchronize();
        d->interrupt_status |= 1u;
        if (d->raise_irq) d->raise_irq(d->irq_ctx);
    }
}

// Drain pending IPv4 packets from macOS utun fd into Guest RX queue
static inline int uke_vnet_poll_rx(uke_virtio_net_dev_t *d) {
    if (!d || !d->active || d->utun_fd < 0 || !d->q[0].ready) return 0;
    int count = 0;
    for (int i = 0; i < 16; ++i) {
        uint8_t tun_pkt[4 + 1600];
        ssize_t n = read(d->utun_fd, tun_pkt, sizeof(tun_pkt));
        if (n <= 4) break;
        uint32_t af = 0;
        memcpy(&af, tun_pkt, 4);
        if (ntohl(af) != AF_INET) continue;
        size_t ip_len = (size_t)(n - 4);
        if (ip_len > 1514) continue;

        uint8_t eth[14 + 1514];
        memcpy(eth + 0, d->guest_mac, 6);
        memcpy(eth + 6, d->gw_mac, 6);
        eth[12] = 0x08; eth[13] = 0x00; // IPv4
        memcpy(eth + 14, tun_pkt + 4, ip_len);
        if (uke_vnet_inject_rx(d, eth, 14 + ip_len) == 0) count++;
    }
    return count;
}

static inline uint32_t uke_vnet_read_cfg(const uke_virtio_net_dev_t *d, uint32_t off) {
    uint8_t cfg[16];
    memset(cfg, 0, sizeof(cfg));
    memcpy(cfg + 0, d->guest_mac, 6);
    uint16_t st = VIRTIO_NET_S_LINK_UP;
    memcpy(cfg + 6, &st, 2);
    if (off >= sizeof(cfg)) return 0;
    uint32_t v = 0;
    size_t n = (sizeof(cfg) - off >= 4) ? 4 : (sizeof(cfg) - off);
    memcpy(&v, cfg + off, n);
    return v;
}

static inline uint64_t uke_vnet_mmio_read(uke_virtio_net_dev_t *d, uint64_t off, uint64_t sz) {
    (void)sz;
    if (!d || !d->active) return 0;
    if (off >= VMMIO_CONFIG_BASE) {
        return uke_vnet_read_cfg(d, (uint32_t)(off - VMMIO_CONFIG_BASE));
    }
    switch ((uint32_t)off) {
        case VMMIO_MAGIC_VALUE:       return VIRTIO_MMIO_MAGIC_VAL;
        case VMMIO_VERSION:           return VIRTIO_MMIO_VERSION_MODERN;
        case VMMIO_DEVICE_ID:         return VIRTIO_DEV_ID_NET;
        case VMMIO_VENDOR_ID:         return VIRTIO_MMIO_VENDOR_UKE;
        case VMMIO_DEVICE_FEATURES:
            return (d->device_features_sel == 0)
                ? (uint32_t)(d->device_features & 0xffffffffu)
                : (d->device_features_sel == 1 ? (uint32_t)(d->device_features >> 32) : 0u);
        case VMMIO_QUEUE_NUM_MAX:     return (d->queue_sel < 2u) ? UKE_VNET_Q_MAX : 0u;
        case VMMIO_QUEUE_READY:       return (d->queue_sel < 2u) ? d->q[d->queue_sel].ready : 0u;
        case VMMIO_INTERRUPT_STATUS:  return d->interrupt_status;
        case VMMIO_STATUS:            return d->status;
        case VMMIO_CONFIG_GENERATION: return 0u;
        default:                      return 0u;
    }
}

static inline void uke_vnet_mmio_write(uke_virtio_net_dev_t *d, uint64_t off, uint64_t sz, uint64_t val) {
    (void)sz;
    if (!d || !d->active) return;
    uint32_t v = (uint32_t)val;
    uke_vnet_queue_t *q = (d->queue_sel < 2u) ? &d->q[d->queue_sel] : NULL;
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
        case VMMIO_QUEUE_NUM:           if (q) q->num = v; break;
        case VMMIO_QUEUE_READY:         if (q) q->ready = v & 1u; break;
        case VMMIO_QUEUE_DESC_LOW:      if (q) q->desc_ipa = (q->desc_ipa & 0xffffffff00000000ULL) | v; break;
        case VMMIO_QUEUE_DESC_HIGH:     if (q) q->desc_ipa = (q->desc_ipa & 0x00000000ffffffffULL) | ((uint64_t)v << 32); break;
        case VMMIO_QUEUE_AVAIL_LOW:     if (q) q->avail_ipa = (q->avail_ipa & 0xffffffff00000000ULL) | v; break;
        case VMMIO_QUEUE_AVAIL_HIGH:    if (q) q->avail_ipa = (q->avail_ipa & 0x00000000ffffffffULL) | ((uint64_t)v << 32); break;
        case VMMIO_QUEUE_USED_LOW:      if (q) q->used_ipa = (q->used_ipa & 0xffffffff00000000ULL) | v; break;
        case VMMIO_QUEUE_USED_HIGH:     if (q) q->used_ipa = (q->used_ipa & 0x00000000ffffffffULL) | ((uint64_t)v << 32); break;
        case VMMIO_QUEUE_NOTIFY:
            if (v == 1u) uke_vnet_process_tx(d);
            else if (v == 0u) (void)uke_vnet_poll_rx(d);
            break;
        case VMMIO_INTERRUPT_ACK:       d->interrupt_status &= ~v; break;
        case VMMIO_STATUS:
            if (v == 0) uke_vnet_reset(d);
            else d->status = v;
            break;
        default: break;
    }
}

#endif // UKE_VIRTIO_NET_H
