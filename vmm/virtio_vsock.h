// SPDX-License-Identifier: BSD-2-Clause-Patent
// Self-contained VirtIO-MMIO v2 (modern) + VirtIO-VSOCK stream backend for uke-vmm / libGunyahVZ.
// Maps Guest (CID 3) <-> Host (CID 2) AF_VSOCK stream sockets to local AF_UNIX socketpairs
// over Gunyah restricted-dma-pool (MEM_SHARE) + shared Doorbell SPI 16.
#ifndef UKE_VIRTIO_VSOCK_H
#define UKE_VIRTIO_VSOCK_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "virtio_blk.h"

#define UKE_VIRTIO_VSOCK_BASE      0x0a000600ULL
#define UKE_VIRTIO_VSOCK_SIZE      0x00000200ULL
#define UKE_VIRTIO_VSOCK_SPI       16u
#define VIRTIO_DEV_ID_VSOCK        19u

#define UKE_VSOCK_Q_RX             0u
#define UKE_VSOCK_Q_TX             1u
#define UKE_VSOCK_Q_EVENT          2u
#define UKE_VSOCK_Q_MAX            32u

#define UKE_VSOCK_HOST_CID         2ULL
#define UKE_VSOCK_GUEST_CID        3ULL
#define UKE_VSOCK_MAX_CONNS        32u
#define UKE_VSOCK_BUF_ALLOC        65536u
#define UKE_VSOCK_MAX_CHUNK        4096u
#define UKE_VSOCK_MAX_TX_PAYLOAD   65536u

#define VIRTIO_VSOCK_TYPE_STREAM   1u

#define VIRTIO_VSOCK_OP_INVALID        0u
#define VIRTIO_VSOCK_OP_REQUEST        1u
#define VIRTIO_VSOCK_OP_RESPONSE       2u
#define VIRTIO_VSOCK_OP_RST            3u
#define VIRTIO_VSOCK_OP_SHUTDOWN       4u
#define VIRTIO_VSOCK_OP_RW             5u
#define VIRTIO_VSOCK_OP_CREDIT_UPDATE  6u
#define VIRTIO_VSOCK_OP_CREDIT_REQUEST 7u

#define VIRTIO_VSOCK_SHUTDOWN_RCV      1u
#define VIRTIO_VSOCK_SHUTDOWN_SEND     2u

struct uke_vsock_hdr {
    uint64_t src_cid;
    uint64_t dst_cid;
    uint32_t src_port;
    uint32_t dst_port;
    uint32_t len;
    uint16_t type;
    uint16_t op;
    uint32_t flags;
    uint32_t buf_alloc;
    uint32_t fwd_cnt;
} __attribute__((packed));

typedef struct {
    uint32_t num;
    uint32_t ready;
    uint64_t desc_ipa;
    uint64_t avail_ipa;
    uint64_t used_ipa;
    uint16_t last_avail_idx;
} uke_vsock_queue_t;

typedef enum {
    UKE_VSOCK_CONN_FREE = 0,
    UKE_VSOCK_CONN_CONNECTING = 1,
    UKE_VSOCK_CONN_ESTABLISHED = 2,
    UKE_VSOCK_CONN_CLOSING = 3,
} uke_vsock_conn_state_t;

typedef struct {
    uke_vsock_conn_state_t state;
    uint32_t host_port;
    uint32_t guest_port;
    int      vmm_fd;
    uint32_t peer_buf_alloc;
    uint32_t peer_fwd_cnt;
    uint32_t tx_cnt;
    uint32_t rx_fwd_cnt;
    uint32_t rx_last_credit_cnt;
    int      host_eof;
    int      guest_eof;
    void    *connect_ctx;
} uke_vsock_conn_t;

// Callback invoked when Guest initiates a stream connection to Host port `dst_port`.
// Return 0 to accept (callback takes ownership of `app_fd`); non-zero to reject (caller closes `app_fd`).
typedef int (*uke_vsock_accept_fn)(void *ctx, uint32_t dst_port, uint32_t src_port, int app_fd);

// Callback invoked when a Host-initiated connect completes (`err == 0` -> established, else errno).
typedef void (*uke_vsock_connect_cb)(void *ctx, void *connect_ctx, uint32_t dst_port,
                                     uint32_t src_port, int app_fd, int err);

typedef struct {
    int       active;
    uint64_t  guest_cid;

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

    uke_vsock_queue_t q[3]; // 0=RX, 1=TX, 2=EVENT

    uke_vsock_conn_t conns[UKE_VSOCK_MAX_CONNS];
    uint32_t         next_ephemeral_port;

    uke_virtio_irq_fn    raise_irq;
    void                *irq_ctx;
    uke_vsock_accept_fn  on_accept;
    void                *accept_ctx;
    uke_vsock_connect_cb on_connect;
    void                *connect_cb_ctx;

    // Pending app_fds for Host-initiated connections until Guest replies OP_RESPONSE/OP_RST
    int pending_app_fds[UKE_VSOCK_MAX_CONNS];

    // Stats
    uint64_t tx_pkts;
    uint64_t rx_pkts;
    uint64_t drops;
} uke_virtio_vsock_dev_t;

static inline void *uke_vsock_gpa_to_va(const uke_virtio_vsock_dev_t *d,
                                        uint64_t ipa, uint64_t len) {
    if (!d || !d->shm_va || len == 0 || ipa < d->shm_ipa) return NULL;
    uint64_t off = ipa - d->shm_ipa;
    if (off > d->shm_size || len > d->shm_size - off) return NULL;
    return d->shm_va + off;
}

static inline void uke_vsock_free_conn(uke_virtio_vsock_dev_t *d, uint32_t idx) {
    if (!d || idx >= UKE_VSOCK_MAX_CONNS) return;
    if (d->conns[idx].vmm_fd >= 0) {
        close(d->conns[idx].vmm_fd);
    }
    if (d->pending_app_fds[idx] >= 0) {
        close(d->pending_app_fds[idx]);
        d->pending_app_fds[idx] = -1;
    }
    memset(&d->conns[idx], 0, sizeof(d->conns[idx]));
    d->conns[idx].vmm_fd = -1;
}

static inline void uke_vsock_reset(uke_virtio_vsock_dev_t *d) {
    for (uint32_t i = 0; i < UKE_VSOCK_MAX_CONNS; ++i) {
        uke_vsock_free_conn(d, i);
    }
    d->driver_features = 0;
    d->device_features_sel = 0;
    d->driver_features_sel = 0;
    d->queue_sel = 0;
    d->status = 0;
    d->interrupt_status = 0;
    memset(d->q, 0, sizeof(d->q));
}

static inline int uke_vsock_init(uke_virtio_vsock_dev_t *d,
                                 void *shm_va, uint64_t shm_ipa, uint64_t shm_size,
                                 uke_virtio_irq_fn raise_irq, void *irq_ctx) {
    if (!d) return -1;
    memset(d, 0, sizeof(*d));
    for (uint32_t i = 0; i < UKE_VSOCK_MAX_CONNS; ++i) {
        d->conns[i].vmm_fd = -1;
        d->pending_app_fds[i] = -1;
    }
    d->active = 1;
    d->guest_cid = UKE_VSOCK_GUEST_CID;
    d->shm_va = (uint8_t *)shm_va;
    d->shm_ipa = shm_ipa;
    d->shm_size = shm_size;
    d->device_features = VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM;
    d->next_ephemeral_port = 40000u;
    d->raise_irq = raise_irq;
    d->irq_ctx = irq_ctx;
    return 0;
}

static inline void uke_vsock_close(uke_virtio_vsock_dev_t *d) {
    if (!d) return;
    for (uint32_t i = 0; i < UKE_VSOCK_MAX_CONNS; ++i) {
        uke_vsock_free_conn(d, i);
    }
    d->active = 0;
}

static inline int uke_vsock_find_conn(const uke_virtio_vsock_dev_t *d,
                                      uint32_t host_port, uint32_t guest_port) {
    for (uint32_t i = 0; i < UKE_VSOCK_MAX_CONNS; ++i) {
        if (d->conns[i].state != UKE_VSOCK_CONN_FREE &&
            d->conns[i].host_port == host_port &&
            d->conns[i].guest_port == guest_port) {
            return (int)i;
        }
    }
    return -1;
}

static inline int uke_vsock_alloc_slot(const uke_virtio_vsock_dev_t *d) {
    for (uint32_t i = 0; i < UKE_VSOCK_MAX_CONNS; ++i) {
        if (d->conns[i].state == UKE_VSOCK_CONN_FREE) return (int)i;
    }
    return -1;
}

// Push one vsock packet (header + optional payload) into Guest RX queue (Queue 0)
static inline int uke_vsock_inject_rx(uke_virtio_vsock_dev_t *d,
                                      const struct uke_vsock_hdr *hdr,
                                      const uint8_t *payload, size_t payload_len) {
    uke_vsock_queue_t *rq = &d->q[UKE_VSOCK_Q_RX];
    if (!d->active || !rq->ready || rq->num == 0 || rq->num > UKE_VSOCK_Q_MAX) return -1;

    const uint64_t desc_bytes  = (uint64_t)rq->num * sizeof(struct uke_virtq_desc);
    const uint64_t avail_bytes = 6ULL + (uint64_t)rq->num * 2ULL;
    const uint64_t used_bytes  = 6ULL + (uint64_t)rq->num * sizeof(struct uke_virtq_used_elem);

    const struct uke_virtq_desc *descs =
        (const struct uke_virtq_desc *)uke_vsock_gpa_to_va(d, rq->desc_ipa, desc_bytes);
    const uint8_t *avail = (const uint8_t *)uke_vsock_gpa_to_va(d, rq->avail_ipa, avail_bytes);
    uint8_t *used = (uint8_t *)uke_vsock_gpa_to_va(d, rq->used_ipa, used_bytes);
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

    // Copy header + payload across writable descriptor chain
    const size_t total = sizeof(*hdr) + payload_len;
    size_t written = 0;
    uint16_t idx = head;
    for (uint32_t hop = 0; hop < rq->num && written < total; ++hop) {
        if (idx >= rq->num) break;
        struct uke_virtq_desc desc = descs[idx];
        if ((desc.flags & VIRTQ_DESC_F_WRITE) && desc.len > 0) {
            uint8_t *dst = (uint8_t *)uke_vsock_gpa_to_va(d, desc.addr, desc.len);
            if (!dst) break;
            size_t pos_in_desc = 0;
            while (pos_in_desc < desc.len && written < total) {
                if (written < sizeof(*hdr)) {
                    size_t n = sizeof(*hdr) - written;
                    if (n > desc.len - pos_in_desc) n = desc.len - pos_in_desc;
                    memcpy(dst + pos_in_desc, ((const uint8_t *)hdr) + written, n);
                    written += n;
                    pos_in_desc += n;
                } else {
                    size_t poff = written - sizeof(*hdr);
                    size_t n = payload_len - poff;
                    if (n > desc.len - pos_in_desc) n = desc.len - pos_in_desc;
                    if (payload && n > 0) memcpy(dst + pos_in_desc, payload + poff, n);
                    written += n;
                    pos_in_desc += n;
                }
            }
        }
        if (!(desc.flags & VIRTQ_DESC_F_NEXT)) break;
        idx = desc.next;
    }
    if (written < total) {
        d->drops++;
        return -1;
    }

    rq->last_avail_idx++;
    uint16_t used_idx = 0;
    memcpy(&used_idx, used + 2, 2);
    const uint16_t uslot = used_idx % (uint16_t)rq->num;
    struct uke_virtq_used_elem ue = {(uint32_t)head, (uint32_t)written};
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

static inline void uke_vsock_send_ctrl(uke_virtio_vsock_dev_t *d,
                                       uint32_t host_port, uint32_t guest_port,
                                       uint16_t op, uint32_t flags,
                                       uint32_t fwd_cnt) {
    struct uke_vsock_hdr h;
    memset(&h, 0, sizeof(h));
    h.src_cid   = UKE_VSOCK_HOST_CID;
    h.dst_cid   = d->guest_cid;
    h.src_port  = host_port;
    h.dst_port  = guest_port;
    h.len       = 0;
    h.type      = VIRTIO_VSOCK_TYPE_STREAM;
    h.op        = op;
    h.flags     = flags;
    h.buf_alloc = UKE_VSOCK_BUF_ALLOC;
    h.fwd_cnt   = fwd_cnt;
    (void)uke_vsock_inject_rx(d, &h, NULL, 0);
}

// Host-initiated connection to Guest port `dst_port`
static inline int uke_vsock_connect(uke_virtio_vsock_dev_t *d, uint32_t dst_port,
                                    void *connect_ctx, uint32_t *src_port_out) {
    if (!d || !d->active || !d->q[UKE_VSOCK_Q_RX].ready) return -1;
    int slot = uke_vsock_alloc_slot(d);
    if (slot < 0) return -1;

    int fds[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0) return -1;
    int fl = fcntl(fds[0], F_GETFL, 0);
    if (fl >= 0) fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);

    uint32_t sport = d->next_ephemeral_port++;
    if (d->next_ephemeral_port < 40000u || d->next_ephemeral_port > 60000u) {
        d->next_ephemeral_port = 40000u;
    }

    uke_vsock_conn_t *c = &d->conns[slot];
    memset(c, 0, sizeof(*c));
    c->state = UKE_VSOCK_CONN_CONNECTING;
    c->host_port = sport;
    c->guest_port = dst_port;
    c->vmm_fd = fds[0];
    c->peer_buf_alloc = UKE_VSOCK_BUF_ALLOC;
    c->connect_ctx = connect_ctx;
    d->pending_app_fds[slot] = fds[1];

    if (src_port_out) *src_port_out = sport;
    uke_vsock_send_ctrl(d, sport, dst_port, VIRTIO_VSOCK_OP_REQUEST, 0, 0);
    return 0;
}

static inline void uke_vsock_handle_tx_pkt(uke_virtio_vsock_dev_t *d,
                                           const struct uke_vsock_hdr *h,
                                           const uint8_t *payload, size_t plen) {
    if (h->type != VIRTIO_VSOCK_TYPE_STREAM) {
        uke_vsock_send_ctrl(d, h->dst_port, h->src_port, VIRTIO_VSOCK_OP_RST, 0, 0);
        return;
    }
    const uint32_t host_port = h->dst_port;
    const uint32_t guest_port = h->src_port;
    int idx = uke_vsock_find_conn(d, host_port, guest_port);

    switch (h->op) {
    case VIRTIO_VSOCK_OP_REQUEST: {
        if (idx >= 0) {
            uke_vsock_send_ctrl(d, host_port, guest_port, VIRTIO_VSOCK_OP_RST, 0, 0);
            return;
        }
        int slot = uke_vsock_alloc_slot(d);
        if (slot < 0 || !d->on_accept) {
            uke_vsock_send_ctrl(d, host_port, guest_port, VIRTIO_VSOCK_OP_RST, 0, 0);
            return;
        }
        int fds[2] = {-1, -1};
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0) {
            uke_vsock_send_ctrl(d, host_port, guest_port, VIRTIO_VSOCK_OP_RST, 0, 0);
            return;
        }
        int sockbuf = 262144;
        (void)setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &sockbuf, sizeof(sockbuf));
        (void)setsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &sockbuf, sizeof(sockbuf));
        (void)setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &sockbuf, sizeof(sockbuf));
        (void)setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &sockbuf, sizeof(sockbuf));
        int fl = fcntl(fds[0], F_GETFL, 0);
        if (fl >= 0) fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);

        if (d->on_accept(d->accept_ctx, host_port, guest_port, fds[1]) != 0) {
            close(fds[0]);
            close(fds[1]);
            uke_vsock_send_ctrl(d, host_port, guest_port, VIRTIO_VSOCK_OP_RST, 0, 0);
            return;
        }
        uke_vsock_conn_t *c = &d->conns[slot];
        memset(c, 0, sizeof(*c));
        c->state = UKE_VSOCK_CONN_ESTABLISHED;
        c->host_port = host_port;
        c->guest_port = guest_port;
        c->vmm_fd = fds[0];
        c->peer_buf_alloc = h->buf_alloc ? h->buf_alloc : UKE_VSOCK_BUF_ALLOC;
        c->peer_fwd_cnt = h->fwd_cnt;
        uke_vsock_send_ctrl(d, host_port, guest_port, VIRTIO_VSOCK_OP_RESPONSE, 0, 0);
        break;
    }
    case VIRTIO_VSOCK_OP_RESPONSE: {
        if (idx < 0 || d->conns[idx].state != UKE_VSOCK_CONN_CONNECTING) {
            uke_vsock_send_ctrl(d, host_port, guest_port, VIRTIO_VSOCK_OP_RST, 0, 0);
            return;
        }
        uke_vsock_conn_t *c = &d->conns[idx];
        c->state = UKE_VSOCK_CONN_ESTABLISHED;
        c->peer_buf_alloc = h->buf_alloc ? h->buf_alloc : UKE_VSOCK_BUF_ALLOC;
        c->peer_fwd_cnt = h->fwd_cnt;
        int app_fd = d->pending_app_fds[idx];
        d->pending_app_fds[idx] = -1;
        void *cctx = c->connect_ctx;
        c->connect_ctx = NULL;
        if (d->on_connect) {
            d->on_connect(d->connect_cb_ctx, cctx, guest_port, host_port, app_fd, 0);
        } else if (app_fd >= 0) {
            close(app_fd);
        }
        break;
    }
    case VIRTIO_VSOCK_OP_RW: {
        if (idx < 0 || d->conns[idx].state != UKE_VSOCK_CONN_ESTABLISHED) {
            uke_vsock_send_ctrl(d, host_port, guest_port, VIRTIO_VSOCK_OP_RST, 0, 0);
            return;
        }
        uke_vsock_conn_t *c = &d->conns[idx];
        c->peer_buf_alloc = h->buf_alloc ? h->buf_alloc : c->peer_buf_alloc;
        c->peer_fwd_cnt = h->fwd_cnt;
        if (plen > 0 && c->vmm_fd >= 0) {
            size_t off = 0;
            int retries = 0;
            while (off < plen) {
                ssize_t w = write(c->vmm_fd, payload + off, plen - off);
                if (w > 0) {
                    off += (size_t)w;
                    retries = 0;
                } else if (w < 0 && errno == EINTR) {
                    continue;
                } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && retries < 200) {
                    struct pollfd wpfd = {c->vmm_fd, POLLOUT, 0};
                    (void)poll(&wpfd, 1, 10);
                    retries++;
                } else {
                    c->host_eof = 1;
                    break;
                }
            }
        }
        c->rx_fwd_cnt += (uint32_t)plen;
        if (c->rx_fwd_cnt - c->rx_last_credit_cnt >= (UKE_VSOCK_BUF_ALLOC / 4u)) {
            c->rx_last_credit_cnt = c->rx_fwd_cnt;
            uke_vsock_send_ctrl(d, host_port, guest_port,
                                VIRTIO_VSOCK_OP_CREDIT_UPDATE, 0, c->rx_fwd_cnt);
        }
        break;
    }
    case VIRTIO_VSOCK_OP_CREDIT_UPDATE: {
        if (idx >= 0) {
            d->conns[idx].peer_buf_alloc = h->buf_alloc;
            d->conns[idx].peer_fwd_cnt = h->fwd_cnt;
        }
        break;
    }
    case VIRTIO_VSOCK_OP_CREDIT_REQUEST: {
        if (idx >= 0) {
            uke_vsock_conn_t *c = &d->conns[idx];
            c->peer_buf_alloc = h->buf_alloc;
            c->peer_fwd_cnt = h->fwd_cnt;
            c->rx_last_credit_cnt = c->rx_fwd_cnt;
            uke_vsock_send_ctrl(d, host_port, guest_port,
                                VIRTIO_VSOCK_OP_CREDIT_UPDATE, 0, c->rx_fwd_cnt);
        }
        break;
    }
    case VIRTIO_VSOCK_OP_SHUTDOWN: {
        if (idx >= 0) {
            uke_vsock_conn_t *c = &d->conns[idx];
            if ((h->flags & VIRTIO_VSOCK_SHUTDOWN_SEND) && c->vmm_fd >= 0) {
                shutdown(c->vmm_fd, SHUT_WR);
                c->guest_eof = 1;
            }
            if ((h->flags & (VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND)) ==
                    (VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND) ||
                (c->guest_eof && c->host_eof)) {
                uke_vsock_send_ctrl(d, host_port, guest_port, VIRTIO_VSOCK_OP_RST, 0, 0);
                uke_vsock_free_conn(d, (uint32_t)idx);
            }
        }
        break;
    }
    case VIRTIO_VSOCK_OP_RST: {
        if (idx >= 0) {
            uke_vsock_conn_t *c = &d->conns[idx];
            if (c->state == UKE_VSOCK_CONN_CONNECTING && d->on_connect) {
                void *cctx = c->connect_ctx;
                c->connect_ctx = NULL;
                d->on_connect(d->connect_cb_ctx, cctx, guest_port, host_port, -1, ECONNREFUSED);
            }
            uke_vsock_free_conn(d, (uint32_t)idx);
        }
        break;
    }
    default:
        break;
    }
}

// Process Guest TX queue (Queue 1)
static inline void uke_vsock_process_tx(uke_virtio_vsock_dev_t *d) {
    uke_vsock_queue_t *tq = &d->q[UKE_VSOCK_Q_TX];
    if (!d->active || !tq->ready || tq->num == 0 || tq->num > UKE_VSOCK_Q_MAX) return;

    const uint64_t desc_bytes  = (uint64_t)tq->num * sizeof(struct uke_virtq_desc);
    const uint64_t avail_bytes = 6ULL + (uint64_t)tq->num * 2ULL;
    const uint64_t used_bytes  = 6ULL + (uint64_t)tq->num * sizeof(struct uke_virtq_used_elem);

    const struct uke_virtq_desc *descs =
        (const struct uke_virtq_desc *)uke_vsock_gpa_to_va(d, tq->desc_ipa, desc_bytes);
    const uint8_t *avail = (const uint8_t *)uke_vsock_gpa_to_va(d, tq->avail_ipa, avail_bytes);
    uint8_t *used = (uint8_t *)uke_vsock_gpa_to_va(d, tq->used_ipa, used_bytes);
    if (!descs || !avail || !used) return;

    __sync_synchronize();
    uint16_t avail_idx = 0, used_idx = 0;
    memcpy(&avail_idx, avail + 2, 2);
    memcpy(&used_idx, used + 2, 2);

    int did_work = 0;
    const size_t pkt_cap = sizeof(struct uke_vsock_hdr) + UKE_VSOCK_MAX_TX_PAYLOAD;
    uint8_t *pkt = (uint8_t *)malloc(pkt_cap);
    if (!pkt) return;
    while (tq->last_avail_idx != avail_idx) {
        const uint16_t slot = tq->last_avail_idx % (uint16_t)tq->num;
        uint16_t head = 0;
        memcpy(&head, avail + 4 + (size_t)slot * 2, 2);
        tq->last_avail_idx++;

        size_t total = 0;
        uint16_t idx = head;
        for (uint32_t hop = 0; hop < tq->num; ++hop) {
            if (idx >= tq->num) break;
            struct uke_virtq_desc desc = descs[idx];
            if (!(desc.flags & VIRTQ_DESC_F_WRITE) && desc.len > 0) {
                const uint8_t *src = (const uint8_t *)uke_vsock_gpa_to_va(d, desc.addr, desc.len);
                if (src && total < pkt_cap) {
                    size_t n = desc.len;
                    if (total + n > pkt_cap) n = pkt_cap - total;
                    memcpy(pkt + total, src, n);
                    total += n;
                }
            }
            if (!(desc.flags & VIRTQ_DESC_F_NEXT)) break;
            idx = desc.next;
        }

        if (total >= sizeof(struct uke_vsock_hdr)) {
            struct uke_vsock_hdr hdr;
            memcpy(&hdr, pkt, sizeof(hdr));
            size_t plen = total - sizeof(hdr);
            if (hdr.len < plen) plen = hdr.len;
            d->tx_pkts++;
            uke_vsock_handle_tx_pkt(d, &hdr, pkt + sizeof(hdr), plen);
        }

        const uint16_t uslot = used_idx % (uint16_t)tq->num;
        struct uke_virtq_used_elem ue = {(uint32_t)head, 0u};
        memcpy(used + 4 + (size_t)uslot * sizeof(ue), &ue, sizeof(ue));
        used_idx++;
        did_work = 1;
    }
    free(pkt);

    if (did_work) {
        __sync_synchronize();
        memcpy(used + 2, &used_idx, 2);
        __sync_synchronize();
        d->interrupt_status |= 1u;
        if (d->raise_irq) d->raise_irq(d->irq_ctx);
    }
}

// Inspect next available Guest RX descriptor chain and return max payload bytes
// it can hold (excluding struct uke_vsock_hdr), or 0 if RX ring is empty / too small.
static inline size_t uke_vsock_rx_avail_payload_cap(const uke_virtio_vsock_dev_t *d) {
    const uke_vsock_queue_t *rq = &d->q[UKE_VSOCK_Q_RX];
    if (!d->active || !rq->ready || rq->num == 0 || rq->num > UKE_VSOCK_Q_MAX) return 0;

    const uint64_t desc_bytes  = (uint64_t)rq->num * sizeof(struct uke_virtq_desc);
    const uint64_t avail_bytes = 6ULL + (uint64_t)rq->num * 2ULL;
    const struct uke_virtq_desc *descs =
        (const struct uke_virtq_desc *)uke_vsock_gpa_to_va(d, rq->desc_ipa, desc_bytes);
    const uint8_t *avail = (const uint8_t *)uke_vsock_gpa_to_va(d, rq->avail_ipa, avail_bytes);
    if (!descs || !avail) return 0;

    __sync_synchronize();
    uint16_t avail_idx = 0;
    memcpy(&avail_idx, avail + 2, 2);
    if (rq->last_avail_idx == avail_idx) return 0;

    const uint16_t slot = rq->last_avail_idx % (uint16_t)rq->num;
    uint16_t head = 0;
    memcpy(&head, avail + 4 + (size_t)slot * 2, 2);

    size_t cap = 0;
    uint16_t idx = head;
    for (uint32_t hop = 0; hop < rq->num; ++hop) {
        if (idx >= rq->num) break;
        struct uke_virtq_desc desc = descs[idx];
        if ((desc.flags & VIRTQ_DESC_F_WRITE) && desc.len > 0) {
            cap += desc.len;
        }
        if (!(desc.flags & VIRTQ_DESC_F_NEXT)) break;
        idx = desc.next;
    }
    return (cap > sizeof(struct uke_vsock_hdr)) ? (cap - sizeof(struct uke_vsock_hdr)) : 0;
}

// Poll all established host socketpair fds and push data into Guest RX queue
static inline int uke_vsock_poll_rx(uke_virtio_vsock_dev_t *d) {
    if (!d || !d->active || !d->q[UKE_VSOCK_Q_RX].ready) return 0;
    int delivered = 0;
    uint8_t buf[UKE_VSOCK_MAX_CHUNK];

    for (uint32_t i = 0; i < UKE_VSOCK_MAX_CONNS; ++i) {
        uke_vsock_conn_t *c = &d->conns[i];
        if (c->state != UKE_VSOCK_CONN_ESTABLISHED || c->vmm_fd < 0 || c->host_eof) continue;

        for (int burst = 0; burst < 16; ++burst) {
            uint32_t in_flight = c->tx_cnt - c->peer_fwd_cnt;
            uint32_t credit = (c->peer_buf_alloc > in_flight) ? (c->peer_buf_alloc - in_flight) : 0u;
            if (credit == 0) break;

            size_t rx_cap = uke_vsock_rx_avail_payload_cap(d);
            if (rx_cap == 0) break; // Never read from vmm_fd if Guest RX ring has no room

            struct pollfd pfd = {c->vmm_fd, POLLIN, 0};
            if (poll(&pfd, 1, 0) <= 0) break;
            if (!(pfd.revents & (POLLIN | POLLHUP | POLLERR))) break;

            size_t want = sizeof(buf);
            if (credit < want) want = credit;
            if (rx_cap < want) want = rx_cap;

            ssize_t n = read(c->vmm_fd, buf, want);
            if (n > 0) {
                struct uke_vsock_hdr h;
                memset(&h, 0, sizeof(h));
                h.src_cid   = UKE_VSOCK_HOST_CID;
                h.dst_cid   = d->guest_cid;
                h.src_port  = c->host_port;
                h.dst_port  = c->guest_port;
                h.len       = (uint32_t)n;
                h.type      = VIRTIO_VSOCK_TYPE_STREAM;
                h.op        = VIRTIO_VSOCK_OP_RW;
                h.buf_alloc = UKE_VSOCK_BUF_ALLOC;
                h.fwd_cnt   = c->rx_fwd_cnt;
                if (uke_vsock_inject_rx(d, &h, buf, (size_t)n) == 0) {
                    c->tx_cnt += (uint32_t)n;
                    delivered++;
                } else {
                    break;
                }
            } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                c->host_eof = 1;
                uke_vsock_send_ctrl(d, c->host_port, c->guest_port, VIRTIO_VSOCK_OP_SHUTDOWN,
                                    VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND,
                                    c->rx_fwd_cnt);
                if (c->guest_eof) {
                    uke_vsock_free_conn(d, i);
                }
                break;
            } else {
                break;
            }
        }
    }
    return delivered;
}

static inline uint32_t uke_vsock_read_cfg(const uke_virtio_vsock_dev_t *d, uint32_t off) {
    uint8_t cfg[8];
    memcpy(cfg, &d->guest_cid, 8);
    if (off >= sizeof(cfg)) return 0;
    uint32_t v = 0;
    size_t n = (sizeof(cfg) - off >= 4) ? 4 : (sizeof(cfg) - off);
    memcpy(&v, cfg + off, n);
    return v;
}

static inline uint64_t uke_vsock_mmio_read(uke_virtio_vsock_dev_t *d, uint64_t off, uint64_t sz) {
    (void)sz;
    if (!d || !d->active) return 0;
    if (off >= VMMIO_CONFIG_BASE) {
        return uke_vsock_read_cfg(d, (uint32_t)(off - VMMIO_CONFIG_BASE));
    }
    switch ((uint32_t)off) {
    case VMMIO_MAGIC_VALUE:      return VIRTIO_MMIO_MAGIC_VAL;
    case VMMIO_VERSION:          return VIRTIO_MMIO_VERSION_MODERN;
    case VMMIO_DEVICE_ID:        return VIRTIO_DEV_ID_VSOCK;
    case VMMIO_VENDOR_ID:        return VIRTIO_MMIO_VENDOR_UKE;
    case VMMIO_DEVICE_FEATURES:
        return (d->device_features_sel == 0)
            ? (uint32_t)(d->device_features & 0xffffffffu)
            : (d->device_features_sel == 1 ? (uint32_t)(d->device_features >> 32) : 0u);
    case VMMIO_QUEUE_NUM_MAX:    return (d->queue_sel < 3u) ? UKE_VSOCK_Q_MAX : 0u;
    case VMMIO_QUEUE_READY:      return (d->queue_sel < 3u) ? d->q[d->queue_sel].ready : 0u;
    case VMMIO_INTERRUPT_STATUS: return d->interrupt_status;
    case VMMIO_STATUS:           return d->status;
    case 0x0fc:                  return 0u; // ConfigGeneration
    default:                     return 0u;
    }
}

static inline void uke_vsock_mmio_write(uke_virtio_vsock_dev_t *d, uint64_t off,
                                        uint64_t sz, uint64_t val) {
    (void)sz;
    if (!d || !d->active) return;
    uint32_t v = (uint32_t)(val & 0xffffffffu);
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
        if (d->queue_sel < 3u) d->q[d->queue_sel].num = v;
        break;
    case VMMIO_QUEUE_READY:
        if (d->queue_sel < 3u) {
            d->q[d->queue_sel].ready = v;
            if (v) d->q[d->queue_sel].last_avail_idx = 0;
        }
        break;
    case VMMIO_QUEUE_NOTIFY:
        if (v == UKE_VSOCK_Q_TX) uke_vsock_process_tx(d);
        else if (v == UKE_VSOCK_Q_RX) (void)uke_vsock_poll_rx(d);
        break;
    case VMMIO_INTERRUPT_ACK: d->interrupt_status &= ~v; break;
    case VMMIO_STATUS:
        if (v == 0) uke_vsock_reset(d);
        else d->status = v;
        break;
    case VMMIO_QUEUE_DESC_LOW:
        if (d->queue_sel < 3u)
            d->q[d->queue_sel].desc_ipa = (d->q[d->queue_sel].desc_ipa & 0xffffffff00000000ULL) | v;
        break;
    case VMMIO_QUEUE_DESC_HIGH:
        if (d->queue_sel < 3u)
            d->q[d->queue_sel].desc_ipa = (d->q[d->queue_sel].desc_ipa & 0xffffffffULL) | ((uint64_t)v << 32);
        break;
    case VMMIO_QUEUE_AVAIL_LOW:
        if (d->queue_sel < 3u)
            d->q[d->queue_sel].avail_ipa = (d->q[d->queue_sel].avail_ipa & 0xffffffff00000000ULL) | v;
        break;
    case VMMIO_QUEUE_AVAIL_HIGH:
        if (d->queue_sel < 3u)
            d->q[d->queue_sel].avail_ipa = (d->q[d->queue_sel].avail_ipa & 0xffffffffULL) | ((uint64_t)v << 32);
        break;
    case VMMIO_QUEUE_USED_LOW:
        if (d->queue_sel < 3u)
            d->q[d->queue_sel].used_ipa = (d->q[d->queue_sel].used_ipa & 0xffffffff00000000ULL) | v;
        break;
    case VMMIO_QUEUE_USED_HIGH:
        if (d->queue_sel < 3u)
            d->q[d->queue_sel].used_ipa = (d->q[d->queue_sel].used_ipa & 0xffffffffULL) | ((uint64_t)v << 32);
        break;
    default:
        break;
    }
}

#endif // UKE_VIRTIO_VSOCK_H
