// SPDX-License-Identifier: BSD-2-Clause-Patent
// libGunyahHV — Apple Hypervisor.framework-compatible C API backed by Qualcomm Gunyah EL2
// (via UniXNU UkeGunyahService IOUserClient).
//
// Design Boundary:
//   Qualcomm Gunyah EL2 uses a Resource Manager (RM) Proxy-VM model where:
//     - Guest RAM is lent via MEM_LEND and initialized from a Guest FDT (DTB) before VM_START.
//     - vCPU execution & MMIO traps map 1:1 to hv_vcpu_run() + HV_EXIT_REASON_EXCEPTION (EC_DATA_ABORT).
//     - Virtual interrupts are injected via Gunyah Doorbells (gh_hv_ring_doorbell()).
//     - Arbitrary mid-flight register mutation (hv_vcpu_set_reg outside MMIO writeback) is not
//       exposed by retail Gunyah EL2 and returns HV_UNSUPPORTED.
#ifndef UNIXNU_GUNYAH_HV_H
#define UNIXNU_GUNYAH_HV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Apple Hypervisor.framework-compatible return codes & types (ARM64)
// ---------------------------------------------------------------------------
typedef int32_t  hv_return_t;
typedef uint64_t hv_ipa_t;
typedef uint64_t hv_vcpu_t;
typedef uint64_t hv_memory_flags_t;
typedef void    *hv_vm_config_t;
typedef void    *hv_vcpu_config_t;

enum {
    HV_SUCCESS      = 0,
    HV_ERROR        = (int32_t)0xfae94001,
    HV_BUSY         = (int32_t)0xfae94002,
    HV_BAD_ARGUMENT = (int32_t)0xfae94003,
    HV_NO_RESOURCES = (int32_t)0xfae94005,
    HV_NO_DEVICE    = (int32_t)0xfae94006,
    HV_DENIED       = (int32_t)0xfae94007,
    HV_UNSUPPORTED  = (int32_t)0xfae9400f,
};

enum {
    HV_MEMORY_READ  = (1ULL << 0),
    HV_MEMORY_WRITE = (1ULL << 1),
    HV_MEMORY_EXEC  = (1ULL << 2),
};

typedef enum {
    HV_EXIT_REASON_CANCELED          = 0,
    HV_EXIT_REASON_EXCEPTION         = 1, // MMIO trap (EC=0x24 data abort)
    HV_EXIT_REASON_VTIMER_ACTIVATED  = 2,
    HV_EXIT_REASON_UNKNOWN           = 3,
    HV_EXIT_REASON_POWERED_OFF       = 4, // Gunyah PSCI SYSTEM_OFF / vCPU powered off
    HV_EXIT_REASON_SLEEPING          = 5, // Gunyah vCPU WFI / sleeping
} hv_exit_reason_t;

typedef struct {
    uint64_t syndrome;          // Synthetic ARM64 ESR_EL2 for MMIO (EC=0x24, SAS, WnR, SRT=0)
    uint64_t virtual_address;
    hv_ipa_t physical_address;  // Faulting MMIO IPA
} hv_vcpu_exit_exception_t;

typedef struct {
    hv_exit_reason_t         reason;
    hv_vcpu_exit_exception_t exception;
    // Gunyah raw MMIO details for zero-overhead VMM dispatch
    uint64_t                 mmio_addr;
    uint64_t                 mmio_size;
    uint64_t                 mmio_val;
    bool                     mmio_is_write;
    int64_t                  hyp_err;
} hv_vcpu_exit_t;

typedef enum {
    HV_REG_X0  = 0,
    HV_REG_X1  = 1,
    HV_REG_PC  = 31,
} hv_reg_t;

// ---------------------------------------------------------------------------
// Apple Hypervisor.framework-compatible core lifecycle API
// ---------------------------------------------------------------------------
hv_return_t hv_vm_create(hv_vm_config_t config);
hv_return_t hv_vm_destroy(void);

// Maps/loads host buffer into Guest IPA before first hv_vcpu_run().
hv_return_t hv_vm_map(void *addr, hv_ipa_t ipa, size_t size, hv_memory_flags_t flags);
hv_return_t hv_vm_unmap(hv_ipa_t ipa, size_t size);

// Creates a vCPU handle (vCPU 0..max_vcpus-1). The first hv_vcpu_run() commits VM_START.
hv_return_t hv_vcpu_create(hv_vcpu_t *vcpu, hv_vcpu_exit_t **exit, hv_vcpu_config_t config);
hv_return_t hv_vcpu_destroy(hv_vcpu_t vcpu);
hv_return_t hv_vcpu_run(hv_vcpu_t vcpu);

// MMIO read completion: write return value into synthetic X0 before next hv_vcpu_run().
hv_return_t hv_vcpu_get_reg(hv_vcpu_t vcpu, hv_reg_t reg, uint64_t *value);
hv_return_t hv_vcpu_set_reg(hv_vcpu_t vcpu, hv_reg_t reg, uint64_t value);

// ---------------------------------------------------------------------------
// Gunyah Proxy-VM extensions (explicit RAM/SHM sizing, DTB, Doorbell vIRQ)
// ---------------------------------------------------------------------------
typedef struct {
    uint64_t ram_bytes;   // Default: 2 MiB (up to 512 MiB via MEM_APPEND)
    uint64_t shm_bytes;   // Default: 16 KiB (512 KiB recommended for VirtIO DMA)
    hv_ipa_t ipa_base;    // Default: 0x80000000
} gh_hv_vm_config_t;

typedef struct {
    uint64_t ready;
    uint64_t flags;
    uint64_t api_info;
    uint64_t flags0;
    uint64_t self_vmid;
    uint64_t max_ram_bytes;
} gh_hv_caps_t;

hv_return_t gh_hv_get_caps(gh_hv_caps_t *out);
hv_return_t gh_hv_set_dtb(hv_ipa_t dtb_ipa, size_t dtb_size, uint64_t entry_offset);
hv_return_t gh_hv_get_shm(void **va_out, hv_ipa_t *ipa_out, size_t *size_out);
hv_return_t gh_hv_ring_doorbell(uint32_t label, uint64_t irq_mask);

// Synthetic ARM64 ESR_EL2 builder for MMIO exits (EC=0x24, ISV=1, SRT=0)
uint64_t gh_hv_build_mmio_esr(uint64_t size, bool is_write);

#ifdef __cplusplus
}
#endif

#endif // UNIXNU_GUNYAH_HV_H
