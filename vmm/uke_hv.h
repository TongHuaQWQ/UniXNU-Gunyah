// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS Hypervisor C API-style C wrapper over UkeGunyahService (IOUserClient)
// for macOS 27.3 on Xiaomi Pad 7 (uke, SM7675).
#ifndef UKE_HV_H
#define UKE_HV_H

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "../kext/UkeGunyahAbi.h"

typedef struct {
    io_connect_t   conn;
    uint16_t       vmid;
    uint64_t       ipa_base;
    uint64_t       ram_size;
    uint64_t       shm_ipa;
    uint64_t       shm_size;
    uint64_t       dtb_ipa;
    uint64_t       vcpu_cap;
    void          *shm_va;
    mach_vm_size_t shm_map_size;
    void          *ram_va;
    mach_vm_size_t ram_map_size;
} uke_hv_vm_t;

typedef struct {
    uint64_t ready;
    uint64_t flags;
    uint64_t api_info;
    uint64_t flags0;
    uint64_t self_vmid;
    uint64_t max_ram;
} uke_hv_caps_t;

typedef struct {
    uint64_t vcpu_count;
    uint64_t doorbell_tx_count;
    uint64_t flags;
    uint64_t max_shm_size;
} uke_hv_vm_resources_t;

typedef struct {
    int64_t  hyp_err;
    uint64_t state;
    uint64_t d0;
    uint64_t d1;
    uint64_t d2;
} uke_hv_vcpu_exit_t;

static inline kern_return_t uke_hv_open(io_connect_t *conn_out) {
    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching(UKE_GUNYAH_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL) return kIOReturnNotFound;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, conn_out);
    IOObjectRelease(svc);
    return kr;
}

static inline kern_return_t uke_hv_get_caps(io_connect_t conn, uke_hv_caps_t *caps) {
    uint64_t out[6] = {0};
    uint32_t out_cnt = 6;
    kern_return_t kr = IOConnectCallScalarMethod(conn, kUkeGunyahSelGetCaps,
                                                 NULL, 0, out, &out_cnt);
    if (kr == KERN_SUCCESS && caps) {
        caps->ready     = out[0];
        caps->flags     = out[1];
        caps->api_info  = out[2];
        caps->flags0    = out[3];
        caps->self_vmid = out[4];
        caps->max_ram   = out[5];
    }
    return kr;
}

static inline kern_return_t uke_hv_vm_create(uke_hv_vm_t *vm, uint64_t ram_size,
                                             uint64_t shm_size, uint64_t ipa_base) {
    memset(vm, 0, sizeof(*vm));
    kern_return_t kr = uke_hv_open(&vm->conn);
    if (kr != KERN_SUCCESS) return kr;

    if (ram_size == 0) ram_size = UKE_GUNYAH_DEFAULT_RAM_SIZE;
    if (shm_size == 0) shm_size = UKE_GUNYAH_DEFAULT_SHM_SIZE;
    if (ipa_base == 0) ipa_base = UKE_GUNYAH_DEFAULT_IPA_BASE;

    uint64_t in[3] = {ram_size, shm_size, ipa_base};
    uint64_t out[4] = {0};
    uint32_t out_cnt = 4;
    kr = IOConnectCallScalarMethod(vm->conn, kUkeGunyahSelCreateVm, in, 3, out, &out_cnt);
    if (kr != KERN_SUCCESS) {
        IOServiceClose(vm->conn);
        vm->conn = IO_OBJECT_NULL;
        return kr;
    }

    vm->vmid     = (uint16_t)out[0];
    vm->ram_size = out[1];
    vm->shm_ipa  = out[2];
    vm->shm_size = out[3];
    vm->ipa_base = ipa_base;
    return KERN_SUCCESS;
}

static inline kern_return_t uke_hv_vm_map_shm(uke_hv_vm_t *vm) {
    mach_vm_address_t addr = 0;
    mach_vm_size_t sz = 0;
    kern_return_t kr = IOConnectMapMemory64(vm->conn, kUkeGunyahMemTypeShm,
                                            mach_task_self(), &addr, &sz,
                                            kIOMapAnywhere);
    if (kr == KERN_SUCCESS) {
        vm->shm_va = (void *)(uintptr_t)addr;
        vm->shm_map_size = sz;
    }
    return kr;
}

static inline kern_return_t uke_hv_vm_map_ram(uke_hv_vm_t *vm) {
    mach_vm_address_t addr = 0;
    mach_vm_size_t sz = 0;
    kern_return_t kr = IOConnectMapMemory64(vm->conn, kUkeGunyahMemTypeRam,
                                            mach_task_self(), &addr, &sz,
                                            kIOMapAnywhere);
    if (kr == KERN_SUCCESS) {
        vm->ram_va = (void *)(uintptr_t)addr;
        vm->ram_map_size = sz;
    }
    return kr;
}

static inline kern_return_t uke_hv_vm_load(uke_hv_vm_t *vm, uint64_t guest_offset,
                                           const void *data, size_t len) {
    uint64_t in[3] = {guest_offset, (uint64_t)(uintptr_t)data, (uint64_t)len};
    return IOConnectCallScalarMethod(vm->conn, kUkeGunyahSelLoadRegion, in, 3, NULL, NULL);
}

static inline kern_return_t uke_hv_vm_start(uke_hv_vm_t *vm, uint64_t dtb_offset,
                                            uint64_t dtb_size, uint64_t entry_offset,
                                            uint64_t *err_stage_out) {
    uint64_t in[3] = {dtb_offset, dtb_size, entry_offset};
    uint64_t out[4] = {0};
    uint32_t out_cnt = 4;
    kern_return_t kr = IOConnectCallScalarMethod(vm->conn, kUkeGunyahSelStartVm,
                                                 in, 3, out, &out_cnt);
    vm->vcpu_cap = out[0];
    if (err_stage_out) *err_stage_out = out[1];
    vm->dtb_ipa  = out[2];
    vm->shm_ipa  = out[3];
    return kr;
}

static inline kern_return_t uke_hv_vcpu_run(uke_hv_vm_t *vm,
                                            uint64_t in_d0, uint64_t in_d1, uint64_t in_d2,
                                            uke_hv_vcpu_exit_t *ex) {
    uint64_t in[3] = {in_d0, in_d1, in_d2};
    uint64_t out[5] = {0};
    uint32_t out_cnt = 5;
    kern_return_t kr = IOConnectCallScalarMethod(vm->conn, kUkeGunyahSelVcpuRun,
                                                 in, 3, out, &out_cnt);
    if (kr == KERN_SUCCESS && ex) {
        ex->hyp_err = (int64_t)out[0];
        ex->state   = out[1];
        ex->d0      = out[2];
        ex->d1      = out[3];
        ex->d2      = out[4];
    }
    return kr;
}

static inline kern_return_t uke_hv_vcpu_run_ex(uke_hv_vm_t *vm, uint32_t vcpu_idx,
                                               uint64_t in_d0, uint64_t in_d1, uint64_t in_d2,
                                               uke_hv_vcpu_exit_t *ex) {
    uint64_t in[4] = {(uint64_t)vcpu_idx, in_d0, in_d1, in_d2};
    uint64_t out[5] = {0};
    uint32_t out_cnt = 5;
    kern_return_t kr = IOConnectCallScalarMethod(vm->conn, kUkeGunyahSelVcpuRunEx,
                                                 in, 4, out, &out_cnt);
    if (kr == KERN_SUCCESS && ex) {
        ex->hyp_err = (int64_t)out[0];
        ex->state   = out[1];
        ex->d0      = out[2];
        ex->d1      = out[3];
        ex->d2      = out[4];
    }
    return kr;
}

static inline kern_return_t uke_hv_get_vm_resources(uke_hv_vm_t *vm, uke_hv_vm_resources_t *res) {
    uint64_t out[4] = {0};
    uint32_t out_cnt = 4;
    kern_return_t kr = IOConnectCallScalarMethod(vm->conn, kUkeGunyahSelGetVmResources,
                                                 NULL, 0, out, &out_cnt);
    if (kr == KERN_SUCCESS && res) {
        res->vcpu_count        = out[0];
        res->doorbell_tx_count = out[1];
        res->flags             = out[2];
        res->max_shm_size      = out[3];
    }
    return kr;
}

static inline kern_return_t uke_hv_doorbell_ring(uke_hv_vm_t *vm, uint64_t label_or_idx,
                                                 uint64_t irq_mask, int64_t *hyp_err_out) {
    uint64_t in[2] = {label_or_idx, irq_mask ? irq_mask : 1ULL};
    uint64_t out[1] = {0};
    uint32_t out_cnt = 1;
    kern_return_t kr = IOConnectCallScalarMethod(vm->conn, kUkeGunyahSelDoorbellRing,
                                                 in, 2, out, &out_cnt);
    if (hyp_err_out) *hyp_err_out = (int64_t)out[0];
    return kr;
}

static inline kern_return_t uke_hv_pool_control(io_connect_t conn, uint64_t target_mb,
                                                uint64_t *pool_bytes_out,
                                                uint64_t *chunk_count_out,
                                                uint64_t *in_use_out) {
    uint64_t in[1] = {target_mb};
    uint64_t out[3] = {0};
    uint32_t out_cnt = 3;
    kern_return_t kr = IOConnectCallScalarMethod(conn, kUkeGunyahSelPoolControl,
                                                 in, 1, out, &out_cnt);
    if (pool_bytes_out)  *pool_bytes_out  = out[0];
    if (chunk_count_out) *chunk_count_out = out[1];
    if (in_use_out)      *in_use_out      = out[2];
    return kr;
}

static inline kern_return_t uke_hv_vm_destroy(uke_hv_vm_t *vm,
                                              uint64_t *mask_out, int64_t *last_err_out) {
    if (vm->ram_va) {
        IOConnectUnmapMemory64(vm->conn, kUkeGunyahMemTypeRam,
                               mach_task_self(), (mach_vm_address_t)(uintptr_t)vm->ram_va);
        vm->ram_va = NULL;
        vm->ram_map_size = 0;
    }
    if (vm->shm_va) {
        IOConnectUnmapMemory64(vm->conn, kUkeGunyahMemTypeShm,
                               mach_task_self(), (mach_vm_address_t)(uintptr_t)vm->shm_va);
        vm->shm_va = NULL;
        vm->shm_map_size = 0;
    }
    uint64_t out[2] = {0};
    uint32_t out_cnt = 2;
    kern_return_t kr = IOConnectCallScalarMethod(vm->conn, kUkeGunyahSelDestroyVm,
                                                 NULL, 0, out, &out_cnt);
    if (mask_out) *mask_out = out[0];
    if (last_err_out) *last_err_out = (int64_t)out[1];
    if (vm->conn != IO_OBJECT_NULL) {
        IOServiceClose(vm->conn);
        vm->conn = IO_OBJECT_NULL;
    }
    return kr;
}

#endif // UKE_HV_H
