// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit test for libGunyahHV state machine, ESR builder & boundary checks.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "GunyahHV.h"

int main(void) {
    gh_hv_caps_t caps = {0};
    assert(gh_hv_get_caps(&caps) == HV_SUCCESS);
    assert(caps.ready == 1);
    assert(caps.max_ram_bytes >= (64ULL << 20));

    // Verify synthetic ARM64 ESR_EL2 encoding for 4-byte MMIO write & 1-byte read
    uint64_t esr_w4 = gh_hv_build_mmio_esr(4, true);
    assert(((esr_w4 >> 26) & 0x3fu) == 0x24u); // EC = Data Abort from lower EL
    assert(((esr_w4 >> 22) & 0x3u) == 2u);     // SAS = 32-bit
    assert(((esr_w4 >> 6) & 1u) == 1u);        // WnR = Write

    uint64_t esr_r1 = gh_hv_build_mmio_esr(1, false);
    assert(((esr_r1 >> 22) & 0x3u) == 0u);     // SAS = 8-bit
    assert(((esr_r1 >> 6) & 1u) == 0u);        // WnR = Read

    gh_hv_vm_config_t cfg = {
        .ram_bytes = 2ULL * 1024ULL * 1024ULL,
        .shm_bytes = 16384ULL,
        .ipa_base  = 0x80000000ULL,
    };
    assert(hv_vm_create(&cfg) == HV_SUCCESS);
    assert(hv_vm_create(&cfg) == HV_BUSY); // Double create rejected

    uint8_t code[64] = {0xaa, 0xbb, 0xcc, 0xdd};
    assert(hv_vm_map(code, 0x80000000ULL, sizeof(code), HV_MEMORY_READ | HV_MEMORY_EXEC) == HV_SUCCESS);
    assert(hv_vm_map(code, 0x70000000ULL, sizeof(code), HV_MEMORY_READ) == HV_BAD_ARGUMENT); // OOB below IPA
    assert(hv_vm_unmap(0x80000000ULL, 4096) == HV_UNSUPPORTED);

    void *shm_va = NULL;
    hv_ipa_t shm_ipa = 0;
    size_t shm_sz = 0;
    assert(gh_hv_get_shm(&shm_va, &shm_ipa, &shm_sz) == HV_SUCCESS);
    assert(shm_va != NULL && shm_ipa == 0x80200000ULL && shm_sz == 16384u);

    hv_vcpu_t v0 = 0;
    hv_vcpu_exit_t *ex = NULL;
    assert(hv_vcpu_create(&v0, &ex, NULL) == HV_SUCCESS);
    assert(hv_vcpu_set_reg(v0, HV_REG_X0, 0x1234ULL) == HV_SUCCESS);
    assert(hv_vcpu_set_reg(v0, HV_REG_PC, 0x80000000ULL) == HV_UNSUPPORTED);
    assert(hv_vcpu_run(v0) == HV_SUCCESS);
    assert(ex->reason == HV_EXIT_REASON_POWERED_OFF);
    assert(gh_hv_ring_doorbell(0x424c4b30u, 1ULL) == HV_SUCCESS);

    assert(hv_vcpu_destroy(v0) == HV_SUCCESS);
    assert(hv_vm_destroy() == HV_SUCCESS);
    assert(hv_vm_destroy() == HV_BAD_ARGUMENT);

    printf("PASS: libGunyahHV host ASan/UBSan test (lifecycle/ESR/OOB/vCPU/doorbell)\n");
    return 0;
}
