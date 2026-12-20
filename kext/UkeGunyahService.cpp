// SPDX-License-Identifier: BSD-2-Clause-Patent
// Late-initialized IOService + IOUserClient exposing SM7675 Gunyah EL2 VM lifecycle
// to macOS userspace (uke-vmm / Hypervisor wrapper).
//
// Thin wrapper over UkeGunyahProbe.cpp C API; compiled with
// --remove-section=__DATA,__mod_init_func and
// --globalize-symbol=__GLOBAL__sub_I_UkeGunyahService.cpp (identical to ThermalLevel.cpp).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <stdint.h>
#include <string.h>
#include "UkeGunyahAbi.h"

extern kmod_info_t g_kernel_kmod_info;

struct UkeGunyahVm;

extern "C" {
void uke_gunyah_service_static_init(void) __asm__("__GLOBAL__sub_I_UkeGunyahService.cpp");
void uke_gunyah_service_publish(void);

void uke_gunyah_get_caps(uint64_t out6[6]);
IOReturn uke_gunyah_vm_create(uint64_t ramSize, uint64_t shmSize, uint64_t ipaBase,
                              UkeGunyahVm **vmOut, uint64_t out4[4]);
IOReturn uke_gunyah_vm_load(UkeGunyahVm *vm, uint64_t guestOffset, uint64_t userAddr, uint64_t length);
IOReturn uke_gunyah_vm_start(UkeGunyahVm *vm, uint64_t dtbOffset, uint64_t dtbSize, uint64_t entryOffset,
                             uint64_t out4[4]);
IOReturn uke_gunyah_vm_vcpu_run(UkeGunyahVm *vm, uint64_t in3[3], uint64_t out5[5]);
IOReturn uke_gunyah_vm_vcpu_run_ex(UkeGunyahVm *vm, uint32_t vcpuIdx, uint64_t in3[3], uint64_t out5[5]);
IOReturn uke_gunyah_vm_get_resources(UkeGunyahVm *vm, uint64_t out4[4]);
IOReturn uke_gunyah_vm_doorbell_ring(UkeGunyahVm *vm, uint64_t key, uint64_t mask, uint64_t *hypErrOut);
IOReturn uke_gunyah_pool_control(uint64_t targetMb, uint64_t out3[3]);
IOReturn uke_gunyah_vm_destroy(UkeGunyahVm *vm, uint64_t out2[2]);
IOBufferMemoryDescriptor *uke_gunyah_vm_retain_shm(UkeGunyahVm *vm);
}

namespace {
bool gSvcPublished = false;
} // namespace

class UkeGunyahService : public IOService {
    OSDeclareDefaultStructors(UkeGunyahService)
public:
    bool publish() {
        setProperty("IOUserClientClass", UKE_GUNYAH_USERCLIENT_CLASS);
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(UkeGunyahService, IOService)

class UkeGunyahUserClient : public IOUserClient {
    OSDeclareDefaultStructors(UkeGunyahUserClient)

    UkeGunyahService *fOwner = nullptr;
    IOLock *fLock = nullptr;
    UkeGunyahVm *fVm = nullptr;
    volatile uint32_t fActiveHypCalls = 0;
    volatile bool fStopping = false;

    void destroyVmLocked(uint64_t out2[2]) {
        if (!fVm) {
            if (out2) { out2[0] = 0; out2[1] = 0; }
            return;
        }
        __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
        UkeGunyahVm *vm = fVm;
        fVm = nullptr;
        IOLockUnlock(fLock);
        for (int i = 0; i < 200 && __atomic_load_n(&fActiveHypCalls, __ATOMIC_ACQUIRE) > 0; ++i) {
            IOSleep(5);
        }
        IOLockLock(fLock);
        uke_gunyah_vm_destroy(vm, out2);
        __atomic_store_n(&fStopping, false, __ATOMIC_RELEASE);
    }

    static IOReturn sGetCaps(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args || args->scalarOutputCount < 6) return kIOReturnBadArgument;
        uke_gunyah_get_caps(args->scalarOutput);
        return kIOReturnSuccess;
    }

    static IOReturn sCreateVm(OSObject *target, void *, IOExternalMethodArguments *args) {
        auto *self = static_cast<UkeGunyahUserClient *>(target);
        if (!self || !self->fLock || !args || args->scalarInputCount < 3 || args->scalarOutputCount < 4)
            return kIOReturnBadArgument;
        IOLockLock(self->fLock);
        if (self->fVm) {
            IOLockUnlock(self->fLock);
            return kIOReturnExclusiveAccess;
        }
        UkeGunyahVm *vm = nullptr;
        IOReturn kr = uke_gunyah_vm_create(args->scalarInput[0], args->scalarInput[1],
                                           args->scalarInput[2], &vm, args->scalarOutput);
        if (kr == kIOReturnSuccess) self->fVm = vm;
        IOLockUnlock(self->fLock);
        return kr;
    }

    static IOReturn sLoadRegion(OSObject *target, void *, IOExternalMethodArguments *args) {
        auto *self = static_cast<UkeGunyahUserClient *>(target);
        if (!self || !self->fLock || !args || args->scalarInputCount < 3)
            return kIOReturnBadArgument;
        IOLockLock(self->fLock);
        if (!self->fVm) {
            IOLockUnlock(self->fLock);
            return kIOReturnNotOpen;
        }
        IOReturn kr = uke_gunyah_vm_load(self->fVm, args->scalarInput[0],
                                         args->scalarInput[1], args->scalarInput[2]);
        IOLockUnlock(self->fLock);
        return kr;
    }

    static IOReturn sStartVm(OSObject *target, void *, IOExternalMethodArguments *args) {
        auto *self = static_cast<UkeGunyahUserClient *>(target);
        if (!self || !self->fLock || !args || args->scalarInputCount < 3 || args->scalarOutputCount < 4)
            return kIOReturnBadArgument;
        IOLockLock(self->fLock);
        if (!self->fVm) {
            IOLockUnlock(self->fLock);
            return kIOReturnNotOpen;
        }
        IOReturn kr = uke_gunyah_vm_start(self->fVm, args->scalarInput[0],
                                          args->scalarInput[1], args->scalarInput[2],
                                          args->scalarOutput);
        IOLockUnlock(self->fLock);
        return kr;
    }

    static IOReturn sVcpuRun(OSObject *target, void *, IOExternalMethodArguments *args) {
        auto *self = static_cast<UkeGunyahUserClient *>(target);
        if (!self || !self->fLock || !args || args->scalarInputCount < 3 || args->scalarOutputCount < 5)
            return kIOReturnBadArgument;
        IOLockLock(self->fLock);
        UkeGunyahVm *vm = self->fVm;
        if (!vm || __atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) {
            IOLockUnlock(self->fLock);
            return kIOReturnNotOpen;
        }
        __atomic_add_fetch(&self->fActiveHypCalls, 1u, __ATOMIC_ACQ_REL);
        IOLockUnlock(self->fLock);
        IOReturn kr = uke_gunyah_vm_vcpu_run(vm, const_cast<uint64_t *>(args->scalarInput), args->scalarOutput);
        __atomic_sub_fetch(&self->fActiveHypCalls, 1u, __ATOMIC_ACQ_REL);
        return kr;
    }

    static IOReturn sVcpuRunEx(OSObject *target, void *, IOExternalMethodArguments *args) {
        auto *self = static_cast<UkeGunyahUserClient *>(target);
        if (!self || !self->fLock || !args || args->scalarInputCount < 4 || args->scalarOutputCount < 5)
            return kIOReturnBadArgument;
        IOLockLock(self->fLock);
        UkeGunyahVm *vm = self->fVm;
        if (!vm || __atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) {
            IOLockUnlock(self->fLock);
            return kIOReturnNotOpen;
        }
        __atomic_add_fetch(&self->fActiveHypCalls, 1u, __ATOMIC_ACQ_REL);
        IOLockUnlock(self->fLock);
        uint64_t in3[3] = {args->scalarInput[1], args->scalarInput[2], args->scalarInput[3]};
        IOReturn kr = uke_gunyah_vm_vcpu_run_ex(vm, static_cast<uint32_t>(args->scalarInput[0]),
                                                in3, args->scalarOutput);
        __atomic_sub_fetch(&self->fActiveHypCalls, 1u, __ATOMIC_ACQ_REL);
        return kr;
    }

    static IOReturn sGetVmResources(OSObject *target, void *, IOExternalMethodArguments *args) {
        auto *self = static_cast<UkeGunyahUserClient *>(target);
        if (!self || !self->fLock || !args || args->scalarOutputCount < 4)
            return kIOReturnBadArgument;
        IOLockLock(self->fLock);
        if (!self->fVm) {
            IOLockUnlock(self->fLock);
            return kIOReturnNotOpen;
        }
        IOReturn kr = uke_gunyah_vm_get_resources(self->fVm, args->scalarOutput);
        IOLockUnlock(self->fLock);
        return kr;
    }

    static IOReturn sDoorbellRing(OSObject *target, void *, IOExternalMethodArguments *args) {
        auto *self = static_cast<UkeGunyahUserClient *>(target);
        if (!self || !self->fLock || !args || args->scalarInputCount < 2 || args->scalarOutputCount < 1)
            return kIOReturnBadArgument;
        IOLockLock(self->fLock);
        UkeGunyahVm *vm = self->fVm;
        if (!vm || __atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) {
            IOLockUnlock(self->fLock);
            return kIOReturnNotOpen;
        }
        __atomic_add_fetch(&self->fActiveHypCalls, 1u, __ATOMIC_ACQ_REL);
        IOLockUnlock(self->fLock);
        IOReturn kr = uke_gunyah_vm_doorbell_ring(vm, args->scalarInput[0], args->scalarInput[1],
                                                  &args->scalarOutput[0]);
        __atomic_sub_fetch(&self->fActiveHypCalls, 1u, __ATOMIC_ACQ_REL);
        return kr;
    }

    static IOReturn sPoolControl(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args || args->scalarInputCount < 1 || args->scalarOutputCount < 3)
            return kIOReturnBadArgument;
        return uke_gunyah_pool_control(args->scalarInput[0], args->scalarOutput);
    }

    static IOReturn sDestroyVm(OSObject *target, void *, IOExternalMethodArguments *args) {
        auto *self = static_cast<UkeGunyahUserClient *>(target);
        if (!self || !self->fLock || !args || args->scalarOutputCount < 2)
            return kIOReturnBadArgument;
        IOLockLock(self->fLock);
        self->destroyVmLocked(args->scalarOutput);
        IOLockUnlock(self->fLock);
        return kIOReturnSuccess;
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
        fLock = IOLockAlloc();
        return fLock != nullptr;
    }

    bool start(IOService *provider) override {
        fOwner = OSDynamicCast(UkeGunyahService, provider);
        if (!fOwner || !IOUserClient::start(provider)) return false;
        // Do not set kIOUserClientDefaultLockingKey: multi-vCPU threads & doorbell rings
        // must execute concurrently; fLock + fActiveHypCalls serialize VM lifecycle safely.
        return true;
    }

    void stop(IOService *provider) override {
        if (fLock) {
            IOLockLock(fLock);
            destroyVmLocked(nullptr);
            IOLockUnlock(fLock);
        }
        fOwner = nullptr;
        IOUserClient::stop(provider);
    }

    void free() override {
        if (fLock) {
            IOLockFree(fLock);
            fLock = nullptr;
        }
        IOUserClient::free();
    }

    IOReturn clientClose() override {
        if (fLock) {
            IOLockLock(fLock);
            destroyVmLocked(nullptr);
            IOLockUnlock(fLock);
        }
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override {
        if (type != kUkeGunyahMemTypeShm || !memory || !fLock) return kIOReturnBadArgument;
        IOLockLock(fLock);
        IOBufferMemoryDescriptor *shm = uke_gunyah_vm_retain_shm(fVm);
        IOLockUnlock(fLock);
        if (!shm) return kIOReturnNotReady;
        *memory = shm;
        if (options) *options = 0;
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        static const IOExternalMethodDispatch methods[kUkeGunyahSelCount] = {
            {&UkeGunyahUserClient::sGetCaps,        0, 0, 6, 0},
            {&UkeGunyahUserClient::sCreateVm,       3, 0, 4, 0},
            {&UkeGunyahUserClient::sLoadRegion,     3, 0, 0, 0},
            {&UkeGunyahUserClient::sStartVm,        3, 0, 4, 0},
            {&UkeGunyahUserClient::sVcpuRun,        3, 0, 5, 0},
            {&UkeGunyahUserClient::sDestroyVm,      0, 0, 2, 0},
            {&UkeGunyahUserClient::sVcpuRunEx,      4, 0, 5, 0},
            {&UkeGunyahUserClient::sGetVmResources, 0, 0, 4, 0},
            {&UkeGunyahUserClient::sDoorbellRing,   2, 0, 1, 0},
            {&UkeGunyahUserClient::sPoolControl,    1, 0, 3, 0},
        };
        if (!fOwner) return kIOReturnNotAttached;
        if (selector >= kUkeGunyahSelCount) return kIOReturnUnsupported;
        return IOUserClient::externalMethod(selector, args,
                                            const_cast<IOExternalMethodDispatch *>(&methods[selector]),
                                            this, nullptr);
    }
};
OSDefineMetaClassAndStructors(UkeGunyahUserClient, IOUserClient)

extern "C" void uke_gunyah_service_publish(void) {
    if (gSvcPublished) return;

    static const char *const kClassNames[2] = {UKE_GUNYAH_SERVICE_NAME, UKE_GUNYAH_USERCLIENT_CLASS};
    for (const char *name : kClassNames) {
        const OSSymbol *sym = OSSymbol::withCString(name);
        const bool taken = sym && OSMetaClass::getMetaClassWithName(sym);
        OSSafeReleaseNULL(sym);
        if (taken) return;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    uke_gunyah_service_static_init();
    if (OSMetaClass::postModLoad(handle)) return;

    UkeGunyahService *svc = OSTypeAlloc(UkeGunyahService);
    if (!svc || !svc->init()) {
        OSSafeReleaseNULL(svc);
        return;
    }
    IOService *plat = IOService::getPlatform();
    if (!plat) plat = IOService::getServiceRoot();
    if (!svc->attach(plat)) {
        svc->release();
        return;
    }
    if (!svc->start(plat) || !svc->publish()) {
        svc->detach(plat);
        svc->release();
        return;
    }
    gSvcPublished = true;
    svc->release();
    IOLog("UKE GUNYAH: UkeGunyahService published for userspace VMM\n");
}
