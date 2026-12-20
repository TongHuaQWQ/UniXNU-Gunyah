// SPDX-License-Identifier: BSD-2-Clause-Patent
// Self-contained VirtIO-MMIO v2 (modern) 9P2000.L host directory sharing device
// for UniXNU-Gunyah (uke-vmm).
//
// Mount inside Linux guest:
//   mount -t 9p -o trans=virtio,version=9p2000.L,msize=65536 hostshare /mnt/mac
#ifndef UKE_VIRTIO_9P_H
#define UKE_VIRTIO_9P_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>

#include "virtio_blk.h" // Reuse VMMIO_* register offsets & struct uke_virtq_desc

#define UKE_VIRTIO_9P_BASE        0x0a000400ULL
#define UKE_VIRTIO_9P_SIZE        0x00000200ULL
#define UKE_VIRTIO_9P_SPI         18u
#define UKE_VIRTIO_9P_BELL_LABEL  0x39503030u // "9P00"

#define VIRTIO_DEV_ID_9P          9u
#define VIRTIO_9P_F_MOUNT_TAG     (1ULL << 0)
#define UKE_V9P_Q_MAX             32u
#define UKE_V9P_MAX_FIDS          256u
#define UKE_V9P_MAX_MSIZE         65536u
#define UKE_V9P_MAX_TAG           64u

// 9P2000.L message types
#define P9_RLERROR     7u
#define P9_TSTATFS     8u
#define P9_RSTATFS     9u
#define P9_TLOPEN      12u
#define P9_RLOPEN      13u
#define P9_TLCREATE    14u
#define P9_RLCREATE    15u
#define P9_TGETATTR    24u
#define P9_RGETATTR    25u
#define P9_TSETATTR    26u
#define P9_RSETATTR    27u
#define P9_TREADDIR    40u
#define P9_RREADDIR    41u
#define P9_TFSYNC      50u
#define P9_RFSYNC      51u
#define P9_TMKDIR      72u
#define P9_RMKDIR      73u
#define P9_TRENAMEAT   74u
#define P9_RRENAMEAT   75u
#define P9_TUNLINKAT   76u
#define P9_RUNLINKAT   77u
#define P9_TVERSION    100u
#define P9_RVERSION    101u
#define P9_TATTACH     104u
#define P9_RATTACH     105u
#define P9_TFLUSH      108u
#define P9_RFLUSH      109u
#define P9_TWALK       110u
#define P9_RWALK       111u
#define P9_TREAD       116u
#define P9_RREAD       117u
#define P9_TWRITE      118u
#define P9_RWRITE      119u
#define P9_TCLUNK      120u
#define P9_RCLUNK      121u

// 9P QID types
#define P9_QTDIR       0x80u
#define P9_QTSYMLINK   0x02u
#define P9_QTFILE      0x00u

// Linux open flags (9P2000.L wire format)
#define P9_DOTL_RDONLY    00000000u
#define P9_DOTL_WRONLY    00000001u
#define P9_DOTL_RDWR      00000002u
#define P9_DOTL_CREATE    00000100u
#define P9_DOTL_EXCL      00000200u
#define P9_DOTL_TRUNC     00001000u
#define P9_DOTL_APPEND    00002000u
#define P9_DOTL_DIRECTORY 00200000u

// 9P2000.L setattr valid bitmask
#define P9_SETATTR_MODE      0x00000001u
#define P9_SETATTR_SIZE      0x00000008u
#define P9_SETATTR_ATIME     0x00000010u
#define P9_SETATTR_MTIME     0x00000020u
#define P9_SETATTR_ATIME_SET 0x00000080u
#define P9_SETATTR_MTIME_SET 0x00000100u

typedef struct {
    int      in_use;
    uint32_t fid;
    int      fd;
    DIR     *dir;
    char     relpath[PATH_MAX]; // relative to root_dir, "" means root_dir itself
} uke_v9p_fid_t;

typedef struct {
    int       active;
    char      root_dir[PATH_MAX];
    char      tag[UKE_V9P_MAX_TAG];
    uint16_t  tag_len;
    uint32_t  msize;

    uint8_t  *shm_va;
    uint64_t  shm_ipa;
    uint64_t  shm_size;

    uint32_t  device_features_sel;
    uint32_t  driver_features_sel;
    uint64_t  device_features;
    uint64_t  driver_features;
    uint32_t  status;
    uint32_t  interrupt_status;

    uint32_t  queue_sel;
    uint32_t  q_num;
    uint32_t  q_ready;
    uint64_t  q_desc_ipa;
    uint64_t  q_avail_ipa;
    uint64_t  q_used_ipa;
    uint16_t  q_last_avail_idx;

    void    (*raise_irq)(void *ctx);
    void     *irq_ctx;

    uke_v9p_fid_t fids[UKE_V9P_MAX_FIDS];

    // Staging buffers for single-request 9P processing (under mmio_lock)
    uint8_t   req_buf[UKE_V9P_MAX_MSIZE];
    uint8_t   resp_buf[UKE_V9P_MAX_MSIZE];

    uint64_t  stat_reqs;
    uint64_t  stat_reads;
    uint64_t  stat_writes;
    uint64_t  stat_errs;
} uke_virtio_9p_dev_t;

static inline uint32_t uke_v9p_host_errno_to_linux(int e) {
    if (e <= 0) return 5u; // EIO
    if (e <= 34) return (uint32_t)e; // POSIX 1..34 identical on Linux & macOS
    switch (e) {
        case ENAMETOOLONG: return 36u;
        case ENOSYS:       return 38u;
        case ENOTEMPTY:    return 39u;
        case ELOOP:        return 40u;
        case EOPNOTSUPP:   return 95u;
        default:           return 5u;
    }
}

static inline void *uke_v9p_ipa_ptr(const uke_virtio_9p_dev_t *d, uint64_t ipa, uint64_t len) {
    if (!d->shm_va || ipa < d->shm_ipa) return NULL;
    uint64_t off = ipa - d->shm_ipa;
    if (off > d->shm_size || len > d->shm_size - off) return NULL;
    return d->shm_va + off;
}

static inline uint16_t uke_v9p_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t uke_v9p_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t uke_v9p_rd64(const uint8_t *p) {
    return (uint64_t)uke_v9p_rd32(p) | ((uint64_t)uke_v9p_rd32(p + 4) << 32);
}
static inline void uke_v9p_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)(v >> 8);
}
static inline void uke_v9p_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu); p[3] = (uint8_t)(v >> 24);
}
static inline void uke_v9p_wr64(uint8_t *p, uint64_t v) {
    uke_v9p_wr32(p, (uint32_t)(v & 0xffffffffu));
    uke_v9p_wr32(p + 4, (uint32_t)(v >> 32));
}

static inline void uke_v9p_wr_qid(uint8_t *p, const struct stat *st) {
    uint8_t qtype = P9_QTFILE;
    if (S_ISDIR(st->st_mode)) qtype = P9_QTDIR;
    else if (S_ISLNK(st->st_mode)) qtype = P9_QTSYMLINK;
    p[0] = qtype;
    uke_v9p_wr32(p + 1, (uint32_t)st->st_mtime);
    uke_v9p_wr64(p + 5, (uint64_t)st->st_ino);
}

static inline int uke_v9p_fullpath(const uke_virtio_9p_dev_t *d, const char *rel,
                                   char *out, size_t out_sz) {
    if (!rel || rel[0] == '\0') {
        int n = snprintf(out, out_sz, "%s", d->root_dir);
        return (n > 0 && (size_t)n < out_sz) ? 0 : -1;
    }
    int n = snprintf(out, out_sz, "%s/%s", d->root_dir, rel);
    return (n > 0 && (size_t)n < out_sz) ? 0 : -1;
}

// Safely append one path component to relpath (prevents '/' injection and escaping root_dir)
static inline int uke_v9p_join_rel(const char *base, const char *name, size_t nlen,
                                   char *out, size_t out_sz) {
    if (nlen == 0 || nlen >= 256) return -1;
    for (size_t i = 0; i < nlen; ++i) {
        if (name[i] == '/' || name[i] == '\0') return -1;
    }
    if (nlen == 1 && name[0] == '.') {
        int n = snprintf(out, out_sz, "%s", base);
        return (n >= 0 && (size_t)n < out_sz) ? 0 : -1;
    }
    if (nlen == 2 && name[0] == '.' && name[1] == '.') {
        if (!base[0]) {
            out[0] = '\0'; // Stay clamped at root_dir
            return 0;
        }
        const char *slash = strrchr(base, '/');
        if (!slash) {
            out[0] = '\0';
            return 0;
        }
        size_t keep = (size_t)(slash - base);
        if (keep >= out_sz) return -1;
        memcpy(out, base, keep);
        out[keep] = '\0';
        return 0;
    }
    if (!base[0]) {
        if (nlen >= out_sz) return -1;
        memcpy(out, name, nlen);
        out[nlen] = '\0';
        return 0;
    }
    size_t blen = strlen(base);
    if (blen + 1 + nlen >= out_sz) return -1;
    memcpy(out, base, blen);
    out[blen] = '/';
    memcpy(out + blen + 1, name, nlen);
    out[blen + 1 + nlen] = '\0';
    return 0;
}

static inline uke_v9p_fid_t *uke_v9p_fid_find(uke_virtio_9p_dev_t *d, uint32_t fid) {
    for (uint32_t i = 0; i < UKE_V9P_MAX_FIDS; ++i) {
        if (d->fids[i].in_use && d->fids[i].fid == fid) return &d->fids[i];
    }
    return NULL;
}

static inline void uke_v9p_fid_close(uke_v9p_fid_t *f) {
    if (!f || !f->in_use) return;
    if (f->dir) { closedir(f->dir); f->dir = NULL; }
    if (f->fd >= 0) { close(f->fd); f->fd = -1; }
    f->in_use = 0;
}

static inline uke_v9p_fid_t *uke_v9p_fid_alloc(uke_virtio_9p_dev_t *d, uint32_t fid, const char *rel) {
    uke_v9p_fid_t *old = uke_v9p_fid_find(d, fid);
    if (old) uke_v9p_fid_close(old);
    for (uint32_t i = 0; i < UKE_V9P_MAX_FIDS; ++i) {
        if (!d->fids[i].in_use) {
            d->fids[i].in_use = 1;
            d->fids[i].fid = fid;
            d->fids[i].fd = -1;
            d->fids[i].dir = NULL;
            snprintf(d->fids[i].relpath, sizeof(d->fids[i].relpath), "%s", rel ? rel : "");
            return &d->fids[i];
        }
    }
    return NULL;
}

static inline uint32_t uke_v9p_err_resp(uint8_t *resp, uint16_t tag, int host_errno) {
    uke_v9p_wr32(resp + 0, 11u);
    resp[4] = P9_RLERROR;
    uke_v9p_wr16(resp + 5, tag);
    uke_v9p_wr32(resp + 7, uke_v9p_host_errno_to_linux(host_errno));
    return 11u;
}

static inline uint32_t uke_v9p_handle_msg(uke_virtio_9p_dev_t *d,
                                          const uint8_t *req, uint32_t req_len,
                                          uint8_t *resp, uint32_t resp_cap) {
    if (req_len < 7u || resp_cap < 16u) return 0u;
    uint8_t  type = req[4];
    uint16_t tag  = uke_v9p_rd16(req + 5);
    const uint8_t *p = req + 7;
    uint32_t rem = req_len - 7u;

    d->stat_reqs++;

    switch (type) {
        case P9_TVERSION: {
            if (rem < 6u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t msize = uke_v9p_rd32(p);
            if (msize > UKE_V9P_MAX_MSIZE) msize = UKE_V9P_MAX_MSIZE;
            if (msize < 4096u) msize = 4096u;
            d->msize = msize;
            const char *ver = "9P2000.L";
            uint16_t vlen = (uint16_t)strlen(ver);
            uint32_t rlen = 7u + 4u + 2u + vlen;
            uke_v9p_wr32(resp, rlen);
            resp[4] = P9_RVERSION;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr32(resp + 7, msize);
            uke_v9p_wr16(resp + 11, vlen);
            memcpy(resp + 13, ver, vlen);
            return rlen;
        }
        case P9_TATTACH: {
            if (rem < 8u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid = uke_v9p_rd32(p);
            struct stat st;
            if (stat(d->root_dir, &st) != 0) return uke_v9p_err_resp(resp, tag, errno);
            if (!uke_v9p_fid_alloc(d, fid, "")) return uke_v9p_err_resp(resp, tag, ENFILE);
            uint32_t rlen = 7u + 13u;
            uke_v9p_wr32(resp, rlen);
            resp[4] = P9_RATTACH;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr_qid(resp + 7, &st);
            return rlen;
        }
        case P9_TWALK: {
            if (rem < 10u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid    = uke_v9p_rd32(p);
            uint32_t newfid = uke_v9p_rd32(p + 4);
            uint16_t nwname = uke_v9p_rd16(p + 8);
            uke_v9p_fid_t *f = uke_v9p_fid_find(d, fid);
            if (!f) return uke_v9p_err_resp(resp, tag, EBADF);

            char cur_rel[PATH_MAX];
            snprintf(cur_rel, sizeof(cur_rel), "%s", f->relpath);
            uint32_t off = 10u;
            uint16_t nwqid = 0;
            uint8_t *qout = resp + 9;

            for (uint16_t i = 0; i < nwname; ++i) {
                if (off + 2u > rem) return uke_v9p_err_resp(resp, tag, EINVAL);
                uint16_t nlen = uke_v9p_rd16(p + off);
                off += 2u;
                if (off + nlen > rem) return uke_v9p_err_resp(resp, tag, EINVAL);
                char next_rel[PATH_MAX], full[PATH_MAX];
                if (uke_v9p_join_rel(cur_rel, (const char *)(p + off), nlen,
                                     next_rel, sizeof(next_rel)) != 0 ||
                    uke_v9p_fullpath(d, next_rel, full, sizeof(full)) != 0) {
                    if (i == 0) return uke_v9p_err_resp(resp, tag, ENOENT);
                    break;
                }
                off += nlen;
                struct stat st;
                if (lstat(full, &st) != 0) {
                    if (i == 0) return uke_v9p_err_resp(resp, tag, errno);
                    break;
                }
                if (9u + (uint32_t)(nwqid + 1u) * 13u > resp_cap) break;
                uke_v9p_wr_qid(qout + (uint32_t)nwqid * 13u, &st);
                snprintf(cur_rel, sizeof(cur_rel), "%s", next_rel);
                nwqid++;
            }
            if (nwqid == nwname) {
                if (!uke_v9p_fid_alloc(d, newfid, cur_rel)) return uke_v9p_err_resp(resp, tag, ENFILE);
            }
            uint32_t rlen = 7u + 2u + (uint32_t)nwqid * 13u;
            uke_v9p_wr32(resp, rlen);
            resp[4] = P9_RWALK;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr16(resp + 7, nwqid);
            return rlen;
        }
        case P9_TGETATTR: {
            if (rem < 12u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid = uke_v9p_rd32(p);
            uint64_t req_mask = uke_v9p_rd64(p + 4);
            uke_v9p_fid_t *f = uke_v9p_fid_find(d, fid);
            if (!f) return uke_v9p_err_resp(resp, tag, EBADF);
            char full[PATH_MAX];
            if (uke_v9p_fullpath(d, f->relpath, full, sizeof(full)) != 0)
                return uke_v9p_err_resp(resp, tag, ENAMETOOLONG);
            struct stat st;
            if (lstat(full, &st) != 0) return uke_v9p_err_resp(resp, tag, errno);
            uint32_t rlen = 7u + 152u;
            if (rlen > resp_cap) return uke_v9p_err_resp(resp, tag, EIO);
            memset(resp + 7, 0, 152u);
            uke_v9p_wr32(resp, rlen);
            resp[4] = P9_RGETATTR;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr64(resp + 7,   req_mask & 0x7ffULL); // valid mask (basic attrs)
            uke_v9p_wr_qid(resp + 15, &st);
            uke_v9p_wr32(resp + 28,  (uint32_t)st.st_mode);
            uke_v9p_wr32(resp + 32,  0u); // map host uid/gid to root inside guest
            uke_v9p_wr32(resp + 36,  0u);
            uke_v9p_wr64(resp + 40,  (uint64_t)st.st_nlink);
            uke_v9p_wr64(resp + 48,  (uint64_t)st.st_rdev);
            uke_v9p_wr64(resp + 56,  (uint64_t)st.st_size);
            uke_v9p_wr64(resp + 64,  (uint64_t)(st.st_blksize > 0 ? st.st_blksize : 4096));
            uke_v9p_wr64(resp + 72,  (uint64_t)st.st_blocks);
            uke_v9p_wr64(resp + 80,  (uint64_t)st.st_atime);
            uke_v9p_wr64(resp + 96,  (uint64_t)st.st_mtime);
            uke_v9p_wr64(resp + 112, (uint64_t)st.st_ctime);
            return rlen;
        }
        case P9_TSETATTR: {
            if (rem < 68u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid   = uke_v9p_rd32(p);
            uint32_t valid = uke_v9p_rd32(p + 4);
            uint32_t mode  = uke_v9p_rd32(p + 8);
            uint64_t size  = uke_v9p_rd64(p + 20);
            uke_v9p_fid_t *f = uke_v9p_fid_find(d, fid);
            if (!f) return uke_v9p_err_resp(resp, tag, EBADF);
            char full[PATH_MAX];
            if (uke_v9p_fullpath(d, f->relpath, full, sizeof(full)) != 0)
                return uke_v9p_err_resp(resp, tag, ENAMETOOLONG);
            if ((valid & P9_SETATTR_MODE) && chmod(full, (mode_t)(mode & 07777u)) != 0)
                return uke_v9p_err_resp(resp, tag, errno);
            if ((valid & P9_SETATTR_SIZE) && truncate(full, (off_t)size) != 0)
                return uke_v9p_err_resp(resp, tag, errno);
            if (valid & (P9_SETATTR_ATIME | P9_SETATTR_MTIME)) {
                struct timeval tv[2];
                gettimeofday(&tv[0], NULL);
                tv[1] = tv[0];
                if (valid & P9_SETATTR_ATIME_SET) {
                    tv[0].tv_sec  = (time_t)uke_v9p_rd64(p + 28);
                    tv[0].tv_usec = (suseconds_t)(uke_v9p_rd64(p + 36) / 1000ULL);
                }
                if (valid & P9_SETATTR_MTIME_SET) {
                    tv[1].tv_sec  = (time_t)uke_v9p_rd64(p + 44);
                    tv[1].tv_usec = (suseconds_t)(uke_v9p_rd64(p + 52) / 1000ULL);
                }
                (void)utimes(full, tv);
            }
            uke_v9p_wr32(resp, 7u);
            resp[4] = P9_RSETATTR;
            uke_v9p_wr16(resp + 5, tag);
            return 7u;
        }
        case P9_TLOPEN: {
            if (rem < 8u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid   = uke_v9p_rd32(p);
            uint32_t flags = uke_v9p_rd32(p + 4);
            uke_v9p_fid_t *f = uke_v9p_fid_find(d, fid);
            if (!f) return uke_v9p_err_resp(resp, tag, EBADF);
            char full[PATH_MAX];
            if (uke_v9p_fullpath(d, f->relpath, full, sizeof(full)) != 0)
                return uke_v9p_err_resp(resp, tag, ENAMETOOLONG);
            struct stat st;
            if (stat(full, &st) != 0) return uke_v9p_err_resp(resp, tag, errno);
            if (f->dir) { closedir(f->dir); f->dir = NULL; }
            if (f->fd >= 0) { close(f->fd); f->fd = -1; }
            if (S_ISDIR(st.st_mode)) {
                f->dir = opendir(full);
                if (!f->dir) return uke_v9p_err_resp(resp, tag, errno);
            } else {
                int hflags = 0;
                uint32_t acc = flags & 3u;
                if (acc == P9_DOTL_WRONLY) hflags = O_WRONLY;
                else if (acc == P9_DOTL_RDWR) hflags = O_RDWR;
                else hflags = O_RDONLY;
                if (flags & P9_DOTL_TRUNC)  hflags |= O_TRUNC;
                if (flags & P9_DOTL_APPEND) hflags |= O_APPEND;
                f->fd = open(full, hflags);
                if (f->fd < 0) return uke_v9p_err_resp(resp, tag, errno);
            }
            uint32_t rlen = 7u + 13u + 4u;
            uke_v9p_wr32(resp, rlen);
            resp[4] = P9_RLOPEN;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr_qid(resp + 7, &st);
            uke_v9p_wr32(resp + 20, d->msize > 24u ? d->msize - 24u : 4096u);
            return rlen;
        }
        case P9_TLCREATE: {
            if (rem < 18u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid  = uke_v9p_rd32(p);
            uint16_t nlen = uke_v9p_rd16(p + 4);
            if (6u + nlen + 12u > rem) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t flags = uke_v9p_rd32(p + 6u + nlen);
            uint32_t mode  = uke_v9p_rd32(p + 10u + nlen);
            uke_v9p_fid_t *f = uke_v9p_fid_find(d, fid);
            if (!f) return uke_v9p_err_resp(resp, tag, EBADF);
            char next_rel[PATH_MAX], full[PATH_MAX];
            if (uke_v9p_join_rel(f->relpath, (const char *)(p + 6u), nlen,
                                 next_rel, sizeof(next_rel)) != 0 ||
                uke_v9p_fullpath(d, next_rel, full, sizeof(full)) != 0)
                return uke_v9p_err_resp(resp, tag, EINVAL);
            int hflags = O_CREAT | O_RDWR;
            if (flags & P9_DOTL_EXCL)  hflags |= O_EXCL;
            if (flags & P9_DOTL_TRUNC) hflags |= O_TRUNC;
            int fd = open(full, hflags, (mode_t)(mode & 0777u));
            if (fd < 0) return uke_v9p_err_resp(resp, tag, errno);
            struct stat st;
            if (fstat(fd, &st) != 0) { int e = errno; close(fd); return uke_v9p_err_resp(resp, tag, e); }
            if (f->dir) { closedir(f->dir); f->dir = NULL; }
            if (f->fd >= 0) close(f->fd);
            f->fd = fd;
            snprintf(f->relpath, sizeof(f->relpath), "%s", next_rel);
            uint32_t rlen = 7u + 13u + 4u;
            uke_v9p_wr32(resp, rlen);
            resp[4] = P9_RLCREATE;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr_qid(resp + 7, &st);
            uke_v9p_wr32(resp + 20, d->msize > 24u ? d->msize - 24u : 4096u);
            return rlen;
        }
        case P9_TREAD: {
            if (rem < 16u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid   = uke_v9p_rd32(p);
            uint64_t off   = uke_v9p_rd64(p + 4);
            uint32_t count = uke_v9p_rd32(p + 12);
            uke_v9p_fid_t *f = uke_v9p_fid_find(d, fid);
            if (!f || f->fd < 0) return uke_v9p_err_resp(resp, tag, EBADF);
            uint32_t max_data = (resp_cap > 11u) ? (resp_cap - 11u) : 0u;
            if (count > max_data) count = max_data;
            ssize_t n = pread(f->fd, resp + 11, count, (off_t)off);
            if (n < 0) return uke_v9p_err_resp(resp, tag, errno);
            d->stat_reads++;
            uint32_t rlen = 11u + (uint32_t)n;
            uke_v9p_wr32(resp, rlen);
            resp[4] = P9_RREAD;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr32(resp + 7, (uint32_t)n);
            return rlen;
        }
        case P9_TWRITE: {
            if (rem < 16u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid   = uke_v9p_rd32(p);
            uint64_t off   = uke_v9p_rd64(p + 4);
            uint32_t count = uke_v9p_rd32(p + 12);
            if (16u + count > rem) return uke_v9p_err_resp(resp, tag, EINVAL);
            uke_v9p_fid_t *f = uke_v9p_fid_find(d, fid);
            if (!f || f->fd < 0) return uke_v9p_err_resp(resp, tag, EBADF);
            ssize_t n = pwrite(f->fd, p + 16, count, (off_t)off);
            if (n < 0) return uke_v9p_err_resp(resp, tag, errno);
            d->stat_writes++;
            uke_v9p_wr32(resp, 11u);
            resp[4] = P9_RWRITE;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr32(resp + 7, (uint32_t)n);
            return 11u;
        }
        case P9_TREADDIR: {
            if (rem < 16u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid   = uke_v9p_rd32(p);
            uint64_t off   = uke_v9p_rd64(p + 4);
            uint32_t count = uke_v9p_rd32(p + 12);
            uke_v9p_fid_t *f = uke_v9p_fid_find(d, fid);
            if (!f || !f->dir) return uke_v9p_err_resp(resp, tag, EBADF);
            uint32_t max_data = (resp_cap > 11u) ? (resp_cap - 11u) : 0u;
            if (count > max_data) count = max_data;
            if (off == 0) rewinddir(f->dir);
            else seekdir(f->dir, (long)off);
            uint32_t pos = 0;
            struct dirent *de;
            while ((de = readdir(f->dir)) != NULL) {
                uint16_t nlen = (uint16_t)strlen(de->d_name);
                uint32_t ent_sz = 13u + 8u + 1u + 2u + nlen;
                if (pos + ent_sz > count) {
                    // Rewind one step if possible via telldir? We record offset AFTER readdir:
                    break;
                }
                long next_off = telldir(f->dir);
                char erel[PATH_MAX], efull[PATH_MAX];
                struct stat st;
                memset(&st, 0, sizeof(st));
                st.st_ino = de->d_ino;
                if (uke_v9p_join_rel(f->relpath, de->d_name, nlen, erel, sizeof(erel)) == 0 &&
                    uke_v9p_fullpath(d, erel, efull, sizeof(efull)) == 0) {
                    (void)lstat(efull, &st);
                }
                uint8_t *dst = resp + 11u + pos;
                uke_v9p_wr_qid(dst, &st);
                uke_v9p_wr64(dst + 13, (uint64_t)(next_off > 0 ? next_off : (long)(off + pos + ent_sz)));
                dst[21] = (uint8_t)de->d_type;
                uke_v9p_wr16(dst + 22, nlen);
                memcpy(dst + 24, de->d_name, nlen);
                pos += ent_sz;
            }
            uint32_t rlen = 11u + pos;
            uke_v9p_wr32(resp, rlen);
            resp[4] = P9_RREADDIR;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr32(resp + 7, pos);
            return rlen;
        }
        case P9_TMKDIR: {
            if (rem < 14u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t dfid = uke_v9p_rd32(p);
            uint16_t nlen = uke_v9p_rd16(p + 4);
            if (6u + nlen + 8u > rem) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t mode = uke_v9p_rd32(p + 6u + nlen);
            uke_v9p_fid_t *df = uke_v9p_fid_find(d, dfid);
            if (!df) return uke_v9p_err_resp(resp, tag, EBADF);
            char nrel[PATH_MAX], full[PATH_MAX];
            if (uke_v9p_join_rel(df->relpath, (const char *)(p + 6u), nlen, nrel, sizeof(nrel)) != 0 ||
                uke_v9p_fullpath(d, nrel, full, sizeof(full)) != 0)
                return uke_v9p_err_resp(resp, tag, EINVAL);
            if (mkdir(full, (mode_t)(mode & 0777u)) != 0) return uke_v9p_err_resp(resp, tag, errno);
            struct stat st;
            if (lstat(full, &st) != 0) return uke_v9p_err_resp(resp, tag, errno);
            uint32_t rlen = 7u + 13u;
            uke_v9p_wr32(resp, rlen);
            resp[4] = P9_RMKDIR;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr_qid(resp + 7, &st);
            return rlen;
        }
        case P9_TUNLINKAT: {
            if (rem < 10u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t dfid = uke_v9p_rd32(p);
            uint16_t nlen = uke_v9p_rd16(p + 4);
            if (6u + nlen + 4u > rem) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t flags = uke_v9p_rd32(p + 6u + nlen);
            uke_v9p_fid_t *df = uke_v9p_fid_find(d, dfid);
            if (!df) return uke_v9p_err_resp(resp, tag, EBADF);
            char nrel[PATH_MAX], full[PATH_MAX];
            if (uke_v9p_join_rel(df->relpath, (const char *)(p + 6u), nlen, nrel, sizeof(nrel)) != 0 ||
                uke_v9p_fullpath(d, nrel, full, sizeof(full)) != 0)
                return uke_v9p_err_resp(resp, tag, EINVAL);
            int rc = (flags & 0x200u) ? rmdir(full) : unlink(full); // AT_REMOVEDIR = 0x200 on Linux
            if (rc != 0) return uke_v9p_err_resp(resp, tag, errno);
            uke_v9p_wr32(resp, 7u);
            resp[4] = P9_RUNLINKAT;
            uke_v9p_wr16(resp + 5, tag);
            return 7u;
        }
        case P9_TRENAMEAT: {
            if (rem < 12u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t olddfid = uke_v9p_rd32(p);
            uint16_t oldlen  = uke_v9p_rd16(p + 4);
            if (6u + oldlen + 6u > rem) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t newdfid = uke_v9p_rd32(p + 6u + oldlen);
            uint16_t newlen  = uke_v9p_rd16(p + 10u + oldlen);
            if (12u + oldlen + newlen > rem) return uke_v9p_err_resp(resp, tag, EINVAL);
            uke_v9p_fid_t *odf = uke_v9p_fid_find(d, olddfid);
            uke_v9p_fid_t *ndf = uke_v9p_fid_find(d, newdfid);
            if (!odf || !ndf) return uke_v9p_err_resp(resp, tag, EBADF);
            char orel[PATH_MAX], nrel[PATH_MAX], ofull[PATH_MAX], nfull[PATH_MAX];
            if (uke_v9p_join_rel(odf->relpath, (const char *)(p + 6u), oldlen, orel, sizeof(orel)) != 0 ||
                uke_v9p_join_rel(ndf->relpath, (const char *)(p + 12u + oldlen), newlen, nrel, sizeof(nrel)) != 0 ||
                uke_v9p_fullpath(d, orel, ofull, sizeof(ofull)) != 0 ||
                uke_v9p_fullpath(d, nrel, nfull, sizeof(nfull)) != 0)
                return uke_v9p_err_resp(resp, tag, EINVAL);
            if (rename(ofull, nfull) != 0) return uke_v9p_err_resp(resp, tag, errno);
            uke_v9p_wr32(resp, 7u);
            resp[4] = P9_RRENAMEAT;
            uke_v9p_wr16(resp + 5, tag);
            return 7u;
        }
        case P9_TSTATFS: {
            struct statvfs sv;
            if (statvfs(d->root_dir, &sv) != 0) return uke_v9p_err_resp(resp, tag, errno);
            uint32_t rlen = 7u + 64u;
            memset(resp + 7, 0, 64u);
            uke_v9p_wr32(resp, rlen);
            resp[4] = P9_RSTATFS;
            uke_v9p_wr16(resp + 5, tag);
            uke_v9p_wr32(resp + 7,  0x01021997u); // V9FS_MAGIC
            uke_v9p_wr32(resp + 11, (uint32_t)(sv.f_bsize ? sv.f_bsize : 4096));
            uke_v9p_wr64(resp + 15, (uint64_t)sv.f_blocks);
            uke_v9p_wr64(resp + 23, (uint64_t)sv.f_bfree);
            uke_v9p_wr64(resp + 31, (uint64_t)sv.f_bavail);
            uke_v9p_wr64(resp + 39, (uint64_t)sv.f_files);
            uke_v9p_wr64(resp + 47, (uint64_t)sv.f_ffree);
            uke_v9p_wr64(resp + 55, (uint64_t)sv.f_fsid);
            uke_v9p_wr32(resp + 63, (uint32_t)(sv.f_namemax ? sv.f_namemax : 255));
            return rlen;
        }
        case P9_TFSYNC: {
            if (rem < 4u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid = uke_v9p_rd32(p);
            uke_v9p_fid_t *f = uke_v9p_fid_find(d, fid);
            if (!f) return uke_v9p_err_resp(resp, tag, EBADF);
            if (f->fd >= 0) (void)fsync(f->fd);
            uke_v9p_wr32(resp, 7u);
            resp[4] = P9_RFSYNC;
            uke_v9p_wr16(resp + 5, tag);
            return 7u;
        }
        case P9_TFLUSH: {
            uke_v9p_wr32(resp, 7u);
            resp[4] = P9_RFLUSH;
            uke_v9p_wr16(resp + 5, tag);
            return 7u;
        }
        case P9_TCLUNK: {
            if (rem < 4u) return uke_v9p_err_resp(resp, tag, EINVAL);
            uint32_t fid = uke_v9p_rd32(p);
            uke_v9p_fid_t *f = uke_v9p_fid_find(d, fid);
            if (f) uke_v9p_fid_close(f);
            uke_v9p_wr32(resp, 7u);
            resp[4] = P9_RCLUNK;
            uke_v9p_wr16(resp + 5, tag);
            return 7u;
        }
        default:
            d->stat_errs++;
            return uke_v9p_err_resp(resp, tag, EOPNOTSUPP);
    }
}

static inline int uke_v9p_init(uke_virtio_9p_dev_t *d, const char *root_dir, const char *tag,
                               void *shm_va, uint64_t shm_ipa, uint64_t shm_size,
                               void (*raise_irq)(void *), void *irq_ctx) {
    memset(d, 0, sizeof(*d));
    if (!root_dir || !root_dir[0]) return -1;
    struct stat st;
    if (stat(root_dir, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
    if (!realpath(root_dir, d->root_dir)) {
        snprintf(d->root_dir, sizeof(d->root_dir), "%s", root_dir);
    }
    const char *t = (tag && tag[0]) ? tag : "hostshare";
    size_t tlen = strlen(t);
    if (tlen >= UKE_V9P_MAX_TAG - 1u) tlen = UKE_V9P_MAX_TAG - 1u;
    memcpy(d->tag, t, tlen);
    d->tag[tlen] = '\0';
    d->tag_len = (uint16_t)tlen;
    d->msize = UKE_V9P_MAX_MSIZE;
    d->shm_va = (uint8_t *)shm_va;
    d->shm_ipa = shm_ipa;
    d->shm_size = shm_size;
    d->device_features = VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM | VIRTIO_9P_F_MOUNT_TAG;
    d->raise_irq = raise_irq;
    d->irq_ctx = irq_ctx;
    for (uint32_t i = 0; i < UKE_V9P_MAX_FIDS; ++i) d->fids[i].fd = -1;
    d->active = 1;
    return 0;
}

static inline void uke_v9p_close(uke_virtio_9p_dev_t *d) {
    if (!d) return;
    for (uint32_t i = 0; i < UKE_V9P_MAX_FIDS; ++i) uke_v9p_fid_close(&d->fids[i]);
    d->active = 0;
}

static inline void uke_v9p_process_queue(uke_virtio_9p_dev_t *d) {
    if (!d->active || !d->q_ready || d->q_num == 0 || d->q_num > UKE_V9P_Q_MAX) return;
    uint32_t qn = d->q_num;
    struct uke_virtq_desc *descs = (struct uke_virtq_desc *)uke_v9p_ipa_ptr(
        d, d->q_desc_ipa, (uint64_t)qn * sizeof(struct uke_virtq_desc));
    uint8_t *avail = (uint8_t *)uke_v9p_ipa_ptr(d, d->q_avail_ipa, 4ULL + (uint64_t)qn * 2ULL);
    uint8_t *used  = (uint8_t *)uke_v9p_ipa_ptr(d, d->q_used_ipa,  4ULL + (uint64_t)qn * 8ULL);
    if (!descs || !avail || !used) { d->stat_errs++; return; }

    __sync_synchronize();
    uint16_t avail_idx = *(volatile uint16_t *)(avail + 2);
    int did_any = 0;

    while (d->q_last_avail_idx != avail_idx) {
        uint16_t head = *(volatile uint16_t *)(avail + 4 + (d->q_last_avail_idx % qn) * 2u);
        d->q_last_avail_idx++;
        if (head >= qn) { d->stat_errs++; continue; }

        uint32_t req_len = 0, resp_cap = 0;
        uint16_t cur = head;
        uint32_t steps = 0;
        // Gather device-readable descriptors (request) & measure device-writable capacity (response)
        while (steps++ < qn) {
            struct uke_virtq_desc desc = descs[cur];
            void *buf = uke_v9p_ipa_ptr(d, desc.addr, desc.len);
            if (!buf) { d->stat_errs++; break; }
            if (!(desc.flags & VIRTQ_DESC_F_WRITE)) {
                uint32_t take = desc.len;
                if (req_len + take > UKE_V9P_MAX_MSIZE) take = UKE_V9P_MAX_MSIZE - req_len;
                memcpy(d->req_buf + req_len, buf, take);
                req_len += take;
            } else {
                resp_cap += desc.len;
            }
            if (!(desc.flags & VIRTQ_DESC_F_NEXT)) break;
            if (desc.next >= qn) { d->stat_errs++; break; }
            cur = desc.next;
        }
        if (resp_cap > UKE_V9P_MAX_MSIZE) resp_cap = UKE_V9P_MAX_MSIZE;

        uint32_t resp_len = uke_v9p_handle_msg(d, d->req_buf, req_len, d->resp_buf, resp_cap);

        // Scatter response into device-writable descriptors
        uint32_t written = 0;
        cur = head;
        steps = 0;
        while (written < resp_len && steps++ < qn) {
            struct uke_virtq_desc desc = descs[cur];
            if (desc.flags & VIRTQ_DESC_F_WRITE) {
                void *buf = uke_v9p_ipa_ptr(d, desc.addr, desc.len);
                if (buf) {
                    uint32_t put = resp_len - written;
                    if (put > desc.len) put = desc.len;
                    memcpy(buf, d->resp_buf + written, put);
                    written += put;
                }
            }
            if (!(desc.flags & VIRTQ_DESC_F_NEXT)) break;
            if (desc.next >= qn) break;
            cur = desc.next;
        }

        uint16_t u_idx = *(volatile uint16_t *)(used + 2);
        uint8_t *ue = used + 4 + (u_idx % qn) * 8u;
        *(volatile uint32_t *)(ue + 0) = (uint32_t)head;
        *(volatile uint32_t *)(ue + 4) = written;
        __sync_synchronize();
        *(volatile uint16_t *)(used + 2) = (uint16_t)(u_idx + 1u);
        did_any = 1;
    }

    if (did_any) {
        d->interrupt_status |= 1u;
        __sync_synchronize();
        if (d->raise_irq) d->raise_irq(d->irq_ctx);
    }
}

static inline uint64_t uke_v9p_mmio_read(uke_virtio_9p_dev_t *d, uint64_t off, uint64_t sz) {
    if (!d || !d->active) return 0;
    if (off >= VMMIO_CONFIG_BASE) {
        uint8_t cfg[2 + UKE_V9P_MAX_TAG];
        memset(cfg, 0, sizeof(cfg));
        uke_v9p_wr16(cfg, d->tag_len);
        memcpy(cfg + 2, d->tag, d->tag_len);
        uint64_t coff = off - VMMIO_CONFIG_BASE;
        uint64_t val = 0;
        for (uint64_t i = 0; i < sz && i < 8u && (coff + i) < sizeof(cfg); ++i) {
            val |= ((uint64_t)cfg[coff + i]) << (i * 8u);
        }
        return val;
    }
    switch ((uint32_t)off) {
        case VMMIO_MAGIC_VALUE:       return VIRTIO_MMIO_MAGIC_VAL;
        case VMMIO_VERSION:           return VIRTIO_MMIO_VERSION_MODERN;
        case VMMIO_DEVICE_ID:         return VIRTIO_DEV_ID_9P;
        case VMMIO_VENDOR_ID:         return VIRTIO_MMIO_VENDOR_UKE;
        case VMMIO_DEVICE_FEATURES:
            return (d->device_features_sel == 0)
                ? (uint32_t)(d->device_features & 0xffffffffu)
                : (d->device_features_sel == 1 ? (uint32_t)(d->device_features >> 32) : 0u);
        case VMMIO_QUEUE_NUM_MAX:     return (d->queue_sel == 0u) ? UKE_V9P_Q_MAX : 0u;
        case VMMIO_QUEUE_READY:       return (d->queue_sel == 0u) ? d->q_ready : 0u;
        case VMMIO_INTERRUPT_STATUS:  return d->interrupt_status;
        case VMMIO_STATUS:            return d->status;
        case VMMIO_CONFIG_GENERATION: return 0u;
        default:                      return 0u;
    }
}

static inline void uke_v9p_mmio_write(uke_virtio_9p_dev_t *d, uint64_t off, uint64_t sz, uint64_t val) {
    (void)sz;
    if (!d || !d->active) return;
    uint32_t v = (uint32_t)val;
    switch ((uint32_t)off) {
        case VMMIO_DEVICE_FEATURES_SEL: d->device_features_sel = v; break;
        case VMMIO_DRIVER_FEATURES_SEL: d->driver_features_sel = v; break;
        case VMMIO_DRIVER_FEATURES:
            if (d->driver_features_sel == 0) d->driver_features = (d->driver_features & 0xffffffff00000000ULL) | v;
            else if (d->driver_features_sel == 1) d->driver_features = (d->driver_features & 0xffffffffULL) | ((uint64_t)v << 32);
            break;
        case VMMIO_QUEUE_SEL: d->queue_sel = v; break;
        case VMMIO_QUEUE_NUM: if (d->queue_sel == 0u) d->q_num = v; break;
        case VMMIO_QUEUE_READY: if (d->queue_sel == 0u) d->q_ready = v & 1u; break;
        case VMMIO_QUEUE_DESC_LOW:   if (d->queue_sel == 0u) d->q_desc_ipa  = (d->q_desc_ipa  & 0xffffffff00000000ULL) | v; break;
        case VMMIO_QUEUE_DESC_HIGH:  if (d->queue_sel == 0u) d->q_desc_ipa  = (d->q_desc_ipa  & 0xffffffffULL) | ((uint64_t)v << 32); break;
        case VMMIO_QUEUE_AVAIL_LOW: if (d->queue_sel == 0u) d->q_avail_ipa = (d->q_avail_ipa & 0xffffffff00000000ULL) | v; break;
        case VMMIO_QUEUE_AVAIL_HIGH:if (d->queue_sel == 0u) d->q_avail_ipa = (d->q_avail_ipa & 0xffffffffULL) | ((uint64_t)v << 32); break;
        case VMMIO_QUEUE_USED_LOW: if (d->queue_sel == 0u) d->q_used_ipa  = (d->q_used_ipa  & 0xffffffff00000000ULL) | v; break;
        case VMMIO_QUEUE_USED_HIGH:if (d->queue_sel == 0u) d->q_used_ipa  = (d->q_used_ipa  & 0xffffffffULL) | ((uint64_t)v << 32); break;
        case VMMIO_QUEUE_NOTIFY: if (v == 0u) uke_v9p_process_queue(d); break;
        case VMMIO_INTERRUPT_ACK: d->interrupt_status &= ~v; break;
        case VMMIO_STATUS:
            d->status = v;
            if (v == 0u) {
                d->q_ready = 0; d->q_num = 0; d->q_last_avail_idx = 0; d->interrupt_status = 0;
            }
            break;
        default: break;
    }
}

#endif // UKE_VIRTIO_9P_H
