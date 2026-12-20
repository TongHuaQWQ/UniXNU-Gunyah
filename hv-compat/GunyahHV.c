// SPDX-License-Identifier: BSD-2-Clause-Patent
// libGunyahHV implementation — bridges Apple Hypervisor.framework-style C API
// to Qualcomm Gunyah EL2 via UniXNU UkeGunyahService (IOKit).
#include "GunyahHV.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifndef GUNYAH_HV_MOCK_BACKEND
#ifdef __APPLE__
#include "../vmm/uke_hv.h"
#else
#define GUNYAH_HV_MOCK_BACKEND 1
#endif
#endif

#ifdef GUNYAH_HV_MOCK_BACKEND
#define UKE_GUNYAH_DEFAULT_IPA_BASE  0x80000000ULL
#define UKE_GUNYAH_DEFAULT_RAM_SIZE  (2ULL * 1024ULL * 1024ULL)
#define UKE_GUNYAH_DEFAULT_SHM_SIZE  16384ULL
#define UKE_GUNYAH_MAX_VCPUS         4u
#define UKE_GUNYAH_BELL_BY_LABEL_BIT (1ULL << 63)
#define UKE_GUNYAH_VCPU_READY        0u
#define UKE_GUNYAH_VCPU_SLEEPING     1u
#define UKE_GUNYAH_VCPU_POWERED_OFF  2u
#define UKE_GUNYAH_VCPU_BLOCKED      3u
#define UKE_GUNYAH_VCPU_MMIO_READ    6u
#define UKE_GUNYAH_VCPU_MMIO_WRITE   7u
#endif

typedef struct {
    int            in_use;
    uint32_t       idx;
    hv_vcpu_exit_t exit;
    uint64_t       pending_mmio_rval;
    int            has_pending_rval;
} gh_vcpu_slot_t;

typedef struct {
    pthread_mutex_t lock;
    int             active;
    int             started;
    hv_ipa_t        ipa_base;
    uint64_t        ram_size;
    uint64_t        shm_size;
    hv_ipa_t        shm_ipa;
    void           *shm_va;
    uint64_t        dtb_offset;
    uint64_t        dtb_size;
    uint64_t        entry_offset;
    uint32_t        ncpus_created;
    gh_vcpu_slot_t  vcpus[UKE_GUNYAH_MAX_VCPUS];
#ifndef GUNYAH_HV_MOCK_BACKEND
    uke_hv_vm_t     vm;
#else
    uint8_t        *mock_ram;
    uint8_t        *mock_shm;
    uint64_t        mock_bell_count;
    uint32_t        mock_last_bell_label;
#endif
} gh_hv_state_t;

static gh_hv_state_t g_hv = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .active = 0,
};

uint64_t gh_hv_build_mmio_esr(uint64_t size, bool is_write) {
    uint64_t sas = 0;
    if (size == 2) sas = 1;
    else if (size == 4) sas = 2;
    else if (size == 8) sas = 3;
    // EC=0x24 (Data Abort from lower EL), IL=1 (bit25), ISV=1 (bit24), SAS (23:22), WnR (bit6)
    return (0x24ULL << 26) | (1ULL << 25) | (1ULL << 24) | (sas << 22) | (is_write ? (1ULL << 6) : 0ULL);
}

hv_return_t gh_hv_get_caps(gh_hv_caps_t *out) {
    if (!out) return HV_BAD_ARGUMENT;
    memset(out, 0, sizeof(*out));
#ifndef GUNYAH_HV_MOCK_BACKEND
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = uke_hv_open(&conn);
    if (kr != KERN_SUCCESS) return HV_NO_DEVICE;
    uke_hv_caps_t c = {0};
    kr = uke_hv_get_caps(conn, &c);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) return HV_NO_DEVICE;
    out->ready = c.ready;
    out->flags = c.flags;
    out->api_info = c.api_info;
    out->flags0 = c.flags0;
    out->self_vmid = c.self_vmid;
    out->max_ram_bytes = c.max_ram;
    return c.ready ? HV_SUCCESS : HV_NO_DEVICE;
#else
    out->ready = 1;
    out->flags = 0x2;
    out->api_info = 0x5100000000008001ULL;
    out->self_vmid = 3;
    out->max_ram_bytes = 512ULL * 1024ULL * 1024ULL;
    return HV_SUCCESS;
#endif
}

hv_return_t hv_vm_create(hv_vm_config_t config) {
    pthread_mutex_lock(&g_hv.lock);
    if (g_hv.active) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_BUSY;
    }

    uint64_t ram_bytes = UKE_GUNYAH_DEFAULT_RAM_SIZE;
    uint64_t shm_bytes = UKE_GUNYAH_DEFAULT_SHM_SIZE;
    hv_ipa_t ipa_base  = UKE_GUNYAH_DEFAULT_IPA_BASE;
    if (config) {
        const gh_hv_vm_config_t *cfg = (const gh_hv_vm_config_t *)config;
        if (cfg->ram_bytes > 0) ram_bytes = cfg->ram_bytes;
        if (cfg->shm_bytes > 0) shm_bytes = cfg->shm_bytes;
        if (cfg->ipa_base  > 0) ipa_base  = cfg->ipa_base;
    }

    memset(&g_hv.vcpus, 0, sizeof(g_hv.vcpus));
    g_hv.started = 0;
    g_hv.dtb_offset = 0;
    g_hv.dtb_size = 0;
    g_hv.entry_offset = 0;
    g_hv.ncpus_created = 0;

#ifndef GUNYAH_HV_MOCK_BACKEND
    memset(&g_hv.vm, 0, sizeof(g_hv.vm));
    kern_return_t kr = uke_hv_vm_create(&g_hv.vm, ram_bytes, shm_bytes, ipa_base);
    if (kr != KERN_SUCCESS) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_NO_RESOURCES;
    }
    kr = uke_hv_vm_map_shm(&g_hv.vm);
    if (kr != KERN_SUCCESS) {
        uint64_t mask = 0; int64_t err = 0;
        uke_hv_vm_destroy(&g_hv.vm, &mask, &err);
        pthread_mutex_unlock(&g_hv.lock);
        return HV_ERROR;
    }
    g_hv.ipa_base = g_hv.vm.ipa_base;
    g_hv.ram_size = g_hv.vm.ram_size;
    g_hv.shm_ipa  = g_hv.vm.shm_ipa;
    g_hv.shm_size = g_hv.vm.shm_size;
    g_hv.shm_va   = g_hv.vm.shm_va;
#else
    g_hv.mock_ram = (uint8_t *)calloc(1, ram_bytes);
    g_hv.mock_shm = (uint8_t *)calloc(1, shm_bytes);
    if (!g_hv.mock_ram || !g_hv.mock_shm) {
        free(g_hv.mock_ram); free(g_hv.mock_shm);
        g_hv.mock_ram = g_hv.mock_shm = NULL;
        pthread_mutex_unlock(&g_hv.lock);
        return HV_NO_RESOURCES;
    }
    g_hv.ipa_base = ipa_base;
    g_hv.ram_size = ram_bytes;
    g_hv.shm_ipa  = ipa_base + ram_bytes;
    g_hv.shm_size = shm_bytes;
    g_hv.shm_va   = g_hv.mock_shm;
    g_hv.mock_bell_count = 0;
    g_hv.mock_last_bell_label = 0;
#endif

    g_hv.active = 1;
    pthread_mutex_unlock(&g_hv.lock);
    return HV_SUCCESS;
}

hv_return_t hv_vm_destroy(void) {
    pthread_mutex_lock(&g_hv.lock);
    if (!g_hv.active) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_BAD_ARGUMENT;
    }
#ifndef GUNYAH_HV_MOCK_BACKEND
    uint64_t mask = 0;
    int64_t last_err = 0;
    kern_return_t kr = uke_hv_vm_destroy(&g_hv.vm, &mask, &last_err);
    g_hv.active = 0;
    g_hv.started = 0;
    g_hv.shm_va = NULL;
    pthread_mutex_unlock(&g_hv.lock);
    return (kr == KERN_SUCCESS && mask == 0) ? HV_SUCCESS : HV_ERROR;
#else
    free(g_hv.mock_ram);
    free(g_hv.mock_shm);
    g_hv.mock_ram = g_hv.mock_shm = NULL;
    g_hv.active = 0;
    g_hv.started = 0;
    g_hv.shm_va = NULL;
    pthread_mutex_unlock(&g_hv.lock);
    return HV_SUCCESS;
#endif
}

hv_return_t hv_vm_map(void *addr, hv_ipa_t ipa, size_t size, hv_memory_flags_t flags) {
    (void)flags;
    if (!addr || size == 0) return HV_BAD_ARGUMENT;
    pthread_mutex_lock(&g_hv.lock);
    if (!g_hv.active || g_hv.started) {
        pthread_mutex_unlock(&g_hv.lock);
        return g_hv.started ? HV_BUSY : HV_BAD_ARGUMENT;
    }
    if (ipa < g_hv.ipa_base) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_BAD_ARGUMENT;
    }
    uint64_t off = ipa - g_hv.ipa_base;
    if (off > g_hv.ram_size || size > g_hv.ram_size - off) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_BAD_ARGUMENT;
    }
#ifndef GUNYAH_HV_MOCK_BACKEND
    kern_return_t kr = uke_hv_vm_load(&g_hv.vm, off, addr, size);
    pthread_mutex_unlock(&g_hv.lock);
    return (kr == KERN_SUCCESS) ? HV_SUCCESS : HV_ERROR;
#else
    memcpy(g_hv.mock_ram + off, addr, size);
    pthread_mutex_unlock(&g_hv.lock);
    return HV_SUCCESS;
#endif
}

hv_return_t hv_vm_unmap(hv_ipa_t ipa, size_t size) {
    (void)ipa; (void)size;
    // Retail Gunyah EL2 manages stage-2 lifecycle via RM memparcels, not dynamic unmap.
    return HV_UNSUPPORTED;
}

hv_return_t gh_hv_set_dtb(hv_ipa_t dtb_ipa, size_t dtb_size, uint64_t entry_offset) {
    pthread_mutex_lock(&g_hv.lock);
    if (!g_hv.active || g_hv.started) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_BUSY;
    }
    if (dtb_size > 0) {
        if (dtb_ipa < g_hv.ipa_base || (dtb_ipa - g_hv.ipa_base) + dtb_size > g_hv.ram_size) {
            pthread_mutex_unlock(&g_hv.lock);
            return HV_BAD_ARGUMENT;
        }
        g_hv.dtb_offset = dtb_ipa - g_hv.ipa_base;
        g_hv.dtb_size   = dtb_size;
    } else {
        g_hv.dtb_offset = 0;
        g_hv.dtb_size   = 0;
    }
    g_hv.entry_offset = entry_offset;
    pthread_mutex_unlock(&g_hv.lock);
    return HV_SUCCESS;
}

hv_return_t gh_hv_get_shm(void **va_out, hv_ipa_t *ipa_out, size_t *size_out) {
    pthread_mutex_lock(&g_hv.lock);
    if (!g_hv.active) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_BAD_ARGUMENT;
    }
    if (va_out)   *va_out   = g_hv.shm_va;
    if (ipa_out)  *ipa_out  = g_hv.shm_ipa;
    if (size_out) *size_out = (size_t)g_hv.shm_size;
    pthread_mutex_unlock(&g_hv.lock);
    return HV_SUCCESS;
}

hv_return_t gh_hv_ring_doorbell(uint32_t label, uint64_t irq_mask) {
    pthread_mutex_lock(&g_hv.lock);
    if (!g_hv.active || !g_hv.started) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_BAD_ARGUMENT;
    }
#ifndef GUNYAH_HV_MOCK_BACKEND
    int64_t herr = 0;
    kern_return_t kr = uke_hv_doorbell_ring(&g_hv.vm, UKE_GUNYAH_BELL_BY_LABEL_BIT | label,
                                            irq_mask, &herr);
    pthread_mutex_unlock(&g_hv.lock);
    return (kr == KERN_SUCCESS && herr == 0) ? HV_SUCCESS : HV_ERROR;
#else
    (void)irq_mask;
    g_hv.mock_bell_count++;
    g_hv.mock_last_bell_label = label;
    pthread_mutex_unlock(&g_hv.lock);
    return HV_SUCCESS;
#endif
}

hv_return_t hv_vcpu_create(hv_vcpu_t *vcpu, hv_vcpu_exit_t **exit, hv_vcpu_config_t config) {
    (void)config;
    if (!vcpu || !exit) return HV_BAD_ARGUMENT;
    pthread_mutex_lock(&g_hv.lock);
    if (!g_hv.active) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_BAD_ARGUMENT;
    }
    for (uint32_t i = 0; i < UKE_GUNYAH_MAX_VCPUS; ++i) {
        if (!g_hv.vcpus[i].in_use) {
            memset(&g_hv.vcpus[i], 0, sizeof(g_hv.vcpus[i]));
            g_hv.vcpus[i].in_use = 1;
            g_hv.vcpus[i].idx = i;
            g_hv.ncpus_created++;
            *vcpu = i;
            *exit = &g_hv.vcpus[i].exit;
            pthread_mutex_unlock(&g_hv.lock);
            return HV_SUCCESS;
        }
    }
    pthread_mutex_unlock(&g_hv.lock);
    return HV_NO_RESOURCES;
}

hv_return_t hv_vcpu_destroy(hv_vcpu_t vcpu) {
    pthread_mutex_lock(&g_hv.lock);
    if (vcpu >= UKE_GUNYAH_MAX_VCPUS || !g_hv.vcpus[vcpu].in_use) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_BAD_ARGUMENT;
    }
    g_hv.vcpus[vcpu].in_use = 0;
    pthread_mutex_unlock(&g_hv.lock);
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_get_reg(hv_vcpu_t vcpu, hv_reg_t reg, uint64_t *value) {
    if (!value || vcpu >= UKE_GUNYAH_MAX_VCPUS || !g_hv.vcpus[vcpu].in_use) return HV_BAD_ARGUMENT;
    if (reg == HV_REG_X0) {
        *value = g_hv.vcpus[vcpu].exit.mmio_val;
        return HV_SUCCESS;
    }
    return HV_UNSUPPORTED;
}

hv_return_t hv_vcpu_set_reg(hv_vcpu_t vcpu, hv_reg_t reg, uint64_t value) {
    if (vcpu >= UKE_GUNYAH_MAX_VCPUS || !g_hv.vcpus[vcpu].in_use) return HV_BAD_ARGUMENT;
    if (reg == HV_REG_X0) {
        g_hv.vcpus[vcpu].pending_mmio_rval = value;
        g_hv.vcpus[vcpu].has_pending_rval = 1;
        return HV_SUCCESS;
    }
    return HV_UNSUPPORTED;
}

hv_return_t hv_vcpu_run(hv_vcpu_t vcpu) {
    if (vcpu >= UKE_GUNYAH_MAX_VCPUS) return HV_BAD_ARGUMENT;

    pthread_mutex_lock(&g_hv.lock);
    if (!g_hv.active || !g_hv.vcpus[vcpu].in_use) {
        pthread_mutex_unlock(&g_hv.lock);
        return HV_BAD_ARGUMENT;
    }
    if (!g_hv.started) {
#ifndef GUNYAH_HV_MOCK_BACKEND
        uint64_t err_stage = 0;
        kern_return_t kr = uke_hv_vm_start(&g_hv.vm, g_hv.dtb_offset, g_hv.dtb_size,
                                           g_hv.entry_offset, &err_stage);
        if (kr != KERN_SUCCESS) {
            pthread_mutex_unlock(&g_hv.lock);
            return HV_ERROR;
        }
#endif
        g_hv.started = 1;
    }
    uint64_t in_d0 = g_hv.vcpus[vcpu].has_pending_rval ? g_hv.vcpus[vcpu].pending_mmio_rval : 0;
    g_hv.vcpus[vcpu].has_pending_rval = 0;
    g_hv.vcpus[vcpu].pending_mmio_rval = 0;
    pthread_mutex_unlock(&g_hv.lock);

    hv_vcpu_exit_t *ex_out = &g_hv.vcpus[vcpu].exit;
    memset(ex_out, 0, sizeof(*ex_out));

#ifndef GUNYAH_HV_MOCK_BACKEND
    uke_hv_vcpu_exit_t raw = {0};
    kern_return_t kr = (g_hv.ncpus_created > 1u)
        ? uke_hv_vcpu_run_ex(&g_hv.vm, (uint32_t)vcpu, in_d0, 0, 0, &raw)
        : uke_hv_vcpu_run(&g_hv.vm, in_d0, 0, 0, &raw);
    if (kr != KERN_SUCCESS) return HV_ERROR;
    ex_out->hyp_err = raw.hyp_err;
    if (raw.hyp_err != 0) {
        ex_out->reason = HV_EXIT_REASON_UNKNOWN;
        return HV_ERROR;
    }
    if (raw.state == UKE_GUNYAH_VCPU_MMIO_WRITE || raw.state == UKE_GUNYAH_VCPU_MMIO_READ) {
        bool is_w = (raw.state == UKE_GUNYAH_VCPU_MMIO_WRITE);
        ex_out->reason = HV_EXIT_REASON_EXCEPTION;
        ex_out->exception.syndrome = gh_hv_build_mmio_esr(raw.d1, is_w);
        ex_out->exception.physical_address = raw.d0;
        ex_out->mmio_addr = raw.d0;
        ex_out->mmio_size = raw.d1;
        ex_out->mmio_val  = is_w ? raw.d2 : 0;
        ex_out->mmio_is_write = is_w;
    } else if (raw.state == UKE_GUNYAH_VCPU_POWERED_OFF) {
        ex_out->reason = HV_EXIT_REASON_POWERED_OFF;
    } else if (raw.state == UKE_GUNYAH_VCPU_SLEEPING || raw.state == UKE_GUNYAH_VCPU_BLOCKED) {
        ex_out->reason = HV_EXIT_REASON_SLEEPING;
    } else {
        ex_out->reason = HV_EXIT_REASON_CANCELED;
    }
    return HV_SUCCESS;
#else
    (void)in_d0;
    ex_out->reason = HV_EXIT_REASON_POWERED_OFF;
    return HV_SUCCESS;
#endif
}
