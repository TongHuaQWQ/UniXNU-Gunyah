// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal macOS native app demonstrating direct Apple Hypervisor.framework-style
// calls (hv_vm_create -> hv_vm_map -> hv_vcpu_create -> hv_vcpu_run -> hv_vm_destroy)
// running a real ARM64 EL1 guest on Qualcomm Gunyah via libGunyahHV.dylib.
#include "GunyahHV.h"

#include <stdio.h>
#include <string.h>

struct ShmConsole {
    uint64_t magic;
    uint64_t dtb_ipa;
    uint32_t tx_len;
    uint32_t status;
    uint64_t reserved;
    char     tx_buf[64];
};

// Verified 112-byte 8-byte-aligned ARM64 EL1 selftest Guest payload:
// writes magic (0xcafebabe1337c0de) + DTB IPA + "Hello from Gunyah EL1!\n" to SHM @ 0x80200000,
// cleans D-cache (dc cvac + dsb sy), then invokes PSCI SYSTEM_OFF.
static const uint32_t kGuestStub[28] = {
    0xd2b00403u, 0x58000262u, 0xf9000062u, 0xf9000460u,
    0x528002e4u, 0xb9001064u, 0xb900147fu, 0x580001e4u,
    0x58000205u, 0x58000226u, 0xf9001064u, 0xf9001465u,
    0xf9001866u, 0xd50b7e23u, 0xd5033f9fu, 0x52800100u,
    0x72b08000u, 0xd4000002u, 0x14000000u, 0xd503201fu,
    0x1337c0deu, 0xcafebabeu, 0x6c6c6548u, 0x7266206fu,
    0x47206d6fu, 0x61796e75u, 0x4c452068u, 0x000a2131u,
};

int main(void) {
    gh_hv_caps_t caps = {0};
    hv_return_t r = gh_hv_get_caps(&caps);
    if (r != HV_SUCCESS) {
        fprintf(stderr, "gh_hv_get_caps failed: 0x%x\n", r);
        return 1;
    }
    printf("[1] libGunyahHV ready: api=0x%llx vmid=%llu max_ram=%llu MiB\n",
           (unsigned long long)caps.api_info, (unsigned long long)caps.self_vmid,
           (unsigned long long)(caps.max_ram_bytes >> 20));

    gh_hv_vm_config_t cfg = {
        .ram_bytes = 2ULL * 1024ULL * 1024ULL,
        .shm_bytes = 16384ULL,
        .ipa_base  = 0x80000000ULL,
    };
    r = hv_vm_create(&cfg);
    if (r != HV_SUCCESS) {
        fprintf(stderr, "hv_vm_create failed: 0x%x\n", r);
        return 1;
    }

    r = hv_vm_map((void *)kGuestStub, 0x80000000ULL, sizeof(kGuestStub),
                  HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    if (r != HV_SUCCESS) {
        fprintf(stderr, "hv_vm_map failed: 0x%x\n", r);
        hv_vm_destroy();
        return 1;
    }

    hv_vcpu_t vcpu = 0;
    hv_vcpu_exit_t *exit = NULL;
    r = hv_vcpu_create(&vcpu, &exit, NULL);
    if (r != HV_SUCCESS) {
        fprintf(stderr, "hv_vcpu_create failed: 0x%x\n", r);
        hv_vm_destroy();
        return 1;
    }

    int iters = 0;
    for (; iters < 64; ++iters) {
        r = hv_vcpu_run(vcpu);
        if (r != HV_SUCCESS || exit->reason == HV_EXIT_REASON_POWERED_OFF) break;
    }
    printf("[2] hv_vcpu_run finished: r=0x%x reason=%d iters=%d\n", r, (int)exit->reason, iters + 1);

    void *shm_va = NULL;
    hv_ipa_t shm_ipa = 0;
    size_t shm_sz = 0;
    int ok = 0;
    if (gh_hv_get_shm(&shm_va, &shm_ipa, &shm_sz) == HV_SUCCESS && shm_va) {
        __sync_synchronize();
        struct ShmConsole con;
        memcpy(&con, shm_va, sizeof(con));
        uint32_t len = con.tx_len < sizeof(con.tx_buf) ? con.tx_len : (uint32_t)sizeof(con.tx_buf);
        printf("[3] SHM @ 0x%llx (%zu B): magic=0x%016llx dtb_ipa=0x%llx msg=%.*s",
               (unsigned long long)shm_ipa, shm_sz,
               (unsigned long long)con.magic, (unsigned long long)con.dtb_ipa,
               (int)len, con.tx_buf);
        if (len == 0 || con.tx_buf[len - 1] != '\n') putchar('\n');
        ok = (con.magic == 0xcafebabe1337c0deULL && exit->reason == HV_EXIT_REASON_POWERED_OFF);
    }

    hv_vcpu_destroy(vcpu);
    r = hv_vm_destroy();
    printf("[4] hv_vm_destroy: r=0x%x\n", r);
    return (r == HV_SUCCESS && ok) ? 0 : 1;
}
