// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gunyah EL1 hypercall, Resource Manager RPC, and reusable VM lifecycle engine for SM7675 (uke).
// Activated by boot-arg `gunyah-probe=1` (boot self-test + publish UkeGunyahService)
// or `gunyah-probe=2` (skip boot self-test, directly publish UkeGunyahService).
//
// Locates the live ABL-passed FDT in the reserved handoff window (0xB2000000..0xB8000000)
// to extract the per-boot dynamically generated Gunyah RM TX/RX capability IDs.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "Sm7675Scm.h"
#include "UkeGunyahAbi.h"

extern "C" void uke_gunyah_service_publish(void) __attribute__((weak_import));
extern "C" uint64_t uke_gunyah_cma_info(void) __attribute__((weak_import));
extern "C" kern_return_t uke_gunyah_cma_alloc_contig(uint64_t size_bytes,
                                                     uint64_t *phys_out,
                                                     uint64_t *va_out,
                                                     void **handle_out) __attribute__((weak_import));
extern "C" void uke_gunyah_cma_free_contig(void *handle) __attribute__((weak_import));

static constexpr unsigned kMaxGuestChunks = 512u;
static constexpr unsigned kMaxPoolChunks  = 64u;

struct UkeGunyahChunk {
    IOBufferMemoryDescriptor *buf;
    void *cmaHandle;
    uint64_t phys;
    uint8_t *va;
    uint64_t size;
    uint64_t guestOff;
    bool prepared;
    bool scmAssigned;
    bool fromPool;
    bool fromCma;
};

struct UkeGunyahVm {
    uint16_t vmid;
    uint32_t selfVmid;
    uint32_t selfScm;
    uint32_t guestScm;

    uint64_t ipaBase;
    uint64_t ramSize;
    uint64_t shmIpa;
    uint64_t shmSize;

    UkeGunyahChunk chunks[kMaxGuestChunks];
    unsigned chunkCount;
    bool usesPool;

    IOBufferMemoryDescriptor *shmBuf;
    uint64_t shmPhys;
    uint8_t *shmVa;
    bool shmPrepared;

    bool mainLent;
    uint32_t mainMemHandle;

    bool shmScmAssigned;
    bool shmShared;
    uint32_t shmMemHandle;

    bool configured;
    bool initialized;
    bool started;
    uint64_t vcpuCapId;
    uint64_t vcpuCaps[UKE_GUNYAH_MAX_VCPUS];
    uint32_t vcpuCount;
    uint64_t doorbellTxCaps[UKE_GUNYAH_MAX_DOORBELLS];
    uint32_t doorbellTxLabels[UKE_GUNYAH_MAX_DOORBELLS];
    uint32_t doorbellTxCount;
    uint64_t lastVcpuState;
};

namespace {

// SMCCC 64-bit Fast Vendor-Specific Hypervisor Calls (Gunyah API v1)
constexpr uint64_t kSmcccVendorHypUid   = 0x8600ff01ULL;
constexpr uint64_t kGhHypIdentify       = 0xc6008000ULL;
constexpr uint64_t kGhDoorbellSend      = 0xc6008012ULL;
constexpr uint64_t kGhMsgqSend          = 0xc600801bULL;
constexpr uint64_t kGhMsgqRecv          = 0xc600801cULL;
constexpr uint64_t kGhVcpuRun           = 0xc6008065ULL;
constexpr uint64_t kGhMsgqTxPush        = 1ULL;

// Gunyah error codes
constexpr int64_t kGhErrOk              = 0;
constexpr int64_t kGhErrMsgqEmpty       = 60;

// Fallback RM caps from reference live.dts (used only if live FDT scan misses)
constexpr uint64_t kFallbackRmTxCapId   = 0xac5bc680d5732746ULL;
constexpr uint64_t kFallbackRmRxCapId   = 0xac5bc680d573b03dULL;
constexpr uint16_t kHlosVmid            = 3;
constexpr uint32_t kScmRmManagedVmid    = 0x3au; // QCOM_SCM_RM_MANAGED_VMID (bit 58)
constexpr uint32_t kScmSvcMp            = 0x0cu; // QCOM_SCM_SVC_MP
constexpr uint32_t kScmMpAssign         = 0x16u; // QCOM_SCM_MP_ASSIGN
constexpr uint32_t kScmAssignArgInfo    = 7u | (1u << 4) | (1u << 8) | (1u << 12);

// ABL initrd/DTB handoff window (reserved in UEFI MemoryMapLib.c: 0xB2000000..0xB8000000)
constexpr uint64_t kAblHandoffBase      = 0xb2000000ULL;
constexpr uint64_t kAblHandoffSize      = 0x06000000ULL; // 96 MiB
constexpr uint64_t kScanChunkSize       = 0x00400000ULL; // 4 MiB chunks
constexpr uint32_t kFdtMagicBe          = 0xd00dfeedU;

// Gunyah RM RPC header & message IDs
constexpr uint8_t kRmApiV1Hdr2          = 0x21;
constexpr uint8_t kRmTypeReq            = 0x01;
constexpr uint8_t kRmTypeReply          = 0x02;
constexpr uint8_t kRmTypeNotif          = 0x03;

constexpr uint32_t kRmMsgMemLend        = 0x51000012u;
constexpr uint32_t kRmMsgMemShare       = 0x51000013u;
constexpr uint32_t kRmMsgMemReclaim     = 0x51000015u;
constexpr uint32_t kRmMsgMemAppend      = 0x51000018u;
constexpr uint8_t  kRmMemCreateAppend   = 0x02u;
constexpr uint8_t  kRmMemAppendDone     = 0x01u;

constexpr uint32_t kRmMsgVmAllocate     = 0x56000001u;
constexpr uint32_t kRmMsgVmDeallocate   = 0x56000002u;
constexpr uint32_t kRmMsgVmStart        = 0x56000004u;
constexpr uint32_t kRmMsgVmStop         = 0x56000005u;
constexpr uint32_t kRmMsgVmReset        = 0x56000006u;
constexpr uint32_t kRmMsgVmConfigImage  = 0x56000009u;
constexpr uint32_t kRmMsgVmInit         = 0x5600000bu;
constexpr uint32_t kRmMsgVmGetHypRes    = 0x56000020u;
constexpr uint32_t kRmMsgVmGetVmid      = 0x56000024u;

struct __attribute__((packed)) RmRpcHdr {
    uint8_t api;
    uint8_t type;
    uint16_t seq;
    uint32_t msg_id;
};

struct SmcccRes {
    uint64_t a0, a1, a2, a3, a4, a5;
};

struct __attribute__((packed)) ScmMemMapInfo {
    uint64_t mem_addr;
    uint64_t mem_size;
};

struct __attribute__((packed)) ScmCurPermInfo {
    uint32_t vmid;
    uint32_t perm;
    uint64_t ctx;
    uint32_t ctx_size;
    uint32_t unused;
};

struct GunyahEnv {
    IOLock *lock;
    bool ready;
    bool useSmc;
    bool liveCapOk;
    uint64_t txCap;
    uint64_t rxCap;
    uint64_t apiInfo;
    uint64_t flags0;
    uint32_t hostVmid;
    IOBufferMemoryDescriptor *scmBuf;
    uint64_t scmPhys;
    uint8_t *scmVa;
    UkeGunyahChunk pool[kMaxPoolChunks];
    unsigned poolCount;
    uint64_t poolBytes;
    bool poolInUse;
};

GunyahEnv gEnv = {};
alignas(4096) uint8_t gTxBuf[256];
alignas(4096) uint8_t gRxBuf[2048];
alignas(4096) uint8_t gRxFrag[256];
bool gStarted = false;
uint16_t gSeq = 1;
uint32_t gLastNotifId = 0;
uint32_t gLastNotifW0 = 0;
uint32_t gLastNotifW1 = 0;

inline uint32_t scmMappedVmid(uint32_t vmid) {
    return (vmid <= 0x3Fu) ? vmid : kScmRmManagedVmid;
}

inline uint32_t rdBe32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

inline uint64_t rdBe64(const uint8_t *p) {
    return (static_cast<uint64_t>(rdBe32(p)) << 32) | rdBe32(p + 4);
}

inline size_t align4(size_t v) {
    return (v + 3u) & ~static_cast<size_t>(3u);
}

inline void wrBe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 8)  & 0xffu);
    p[3] = static_cast<uint8_t>(v & 0xffu);
}

inline void cleanInvalidateRange(const void *va, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~static_cast<uintptr_t>(63u);
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + len;
    while (p < end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += 64u;
    }
    __asm__ volatile("dsb sy\n isb\n" ::: "memory");
}

// Build a valid Gunyah Guest Configuration FDT for a 1-vCPU proxy VM with a /reserved-memory
// shared region mapped at fixed IPA shmBase (size shmSize) via qcom,label.
size_t buildMinimalGuestFdt(uint8_t *out, size_t maxLen, uint64_t ipaBase, uint64_t memSize,
                            uint32_t shmLabel, uint64_t shmBase, uint64_t shmSize,
                            uint64_t entryOffset) {
    if (!out || maxLen < 2048) return 0;
    memset(out, 0, 2048);

    const char strings[] =
        "#address-cells\0"      // 0
        "#size-cells\0"         // 15
        "compatible\0"          // 27
        "device_type\0"         // 38
        "reg\0"                 // 50
        "enable-method\0"       // 54
        "method\0"              // 68
        "image-name\0"          // 75
        "vm-type\0"             // 86
        "os-type\0"             // 94
        "kernel-entry-offset\0" // 102
        "base-address\0"        // 122
        "size-min\0"            // 135
        "size-max\0"            // 144
        "affinity\0"            // 153
        "config\0"              // 162
        "sched-timeslice\0"     // 169
        "sched-priority\0"      // 185
        "interrupt-parent\0"    // 200
        "interrupt-controller\0"// 217
        "#interrupt-cells\0"    // 238
        "phandle\0"             // 255
        "ranges\0"              // 263
        "qcom,label\0";         // 270

    constexpr uint32_t offAddrCells   = 0;
    constexpr uint32_t offSizeCells   = 15;
    constexpr uint32_t offCompat      = 27;
    constexpr uint32_t offDevType     = 38;
    constexpr uint32_t offReg         = 50;
    constexpr uint32_t offEnableMeth  = 54;
    constexpr uint32_t offMethod      = 68;
    constexpr uint32_t offImageName   = 75;
    constexpr uint32_t offVmType      = 86;
    constexpr uint32_t offOsType      = 94;
    constexpr uint32_t offKernEntry   = 102;
    constexpr uint32_t offBaseAddr    = 122;
    constexpr uint32_t offSizeMin     = 135;
    constexpr uint32_t offSizeMax     = 144;
    constexpr uint32_t offAffinity    = 153;
    constexpr uint32_t offConfig      = 162;
    constexpr uint32_t offTimeslice   = 169;
    constexpr uint32_t offPriority    = 185;
    constexpr uint32_t offIntParent   = 200;
    constexpr uint32_t offIntCtrl     = 217;
    constexpr uint32_t offIntCells    = 238;
    constexpr uint32_t offPhandle     = 255;
    constexpr uint32_t offRanges      = 263;
    constexpr uint32_t offQcomLabel   = 270;
    const uint32_t strSize            = sizeof(strings);

    uint8_t *s = out + 56;
    auto putU32 = [&](uint32_t v) { wrBe32(s, v); s += 4; };
    auto beginNode = [&](const char *name) {
        putU32(1u);
        size_t len = strlen(name) + 1;
        memcpy(s, name, len);
        s += align4(len);
    };
    auto endNode = [&]() { putU32(2u); };
    auto propEmpty = [&](uint32_t nameOff) {
        putU32(3u); putU32(0u); putU32(nameOff);
    };
    auto propU32 = [&](uint32_t nameOff, uint32_t val) {
        putU32(3u); putU32(4u); putU32(nameOff); putU32(val);
    };
    auto propU64 = [&](uint32_t nameOff, uint64_t val) {
        putU32(3u); putU32(8u); putU32(nameOff);
        putU32(static_cast<uint32_t>(val >> 32));
        putU32(static_cast<uint32_t>(val & 0xffffffffu));
    };
    auto propStr = [&](uint32_t nameOff, const char *val) {
        size_t len = strlen(val) + 1;
        putU32(3u); putU32(static_cast<uint32_t>(len)); putU32(nameOff);
        memcpy(s, val, len);
        s += align4(len);
    };
    auto propReg2x2 = [&](uint32_t nameOff, uint64_t base, uint64_t sz) {
        putU32(3u); putU32(16u); putU32(nameOff);
        putU32(static_cast<uint32_t>(base >> 32));
        putU32(static_cast<uint32_t>(base & 0xffffffffu));
        putU32(static_cast<uint32_t>(sz >> 32));
        putU32(static_cast<uint32_t>(sz & 0xffffffffu));
    };

    char shmNodeName[32];
    snprintf(shmNodeName, sizeof(shmNodeName), "shm@%llx", (unsigned long long)shmBase);

    beginNode("");
        propU32(offAddrCells, 2u);
        propU32(offSizeCells, 2u);
        propStr(offCompat, "linux,dummy-virt");
        propU32(offIntParent, 1u);
        beginNode("memory");
            propStr(offDevType, "memory");
            propReg2x2(offReg, ipaBase, memSize);
        endNode();
        beginNode("interrupt-controller");
            propU32(offPhandle, 1u);
            propStr(offCompat, "arm,gic-v3");
            propEmpty(offIntCtrl);
            propU32(offIntCells, 3u);
        endNode();
        beginNode("cpus");
            propU32(offAddrCells, 1u);
            propU32(offSizeCells, 0u);
            beginNode("cpu@0");
                propStr(offDevType, "cpu");
                propStr(offCompat, "arm,armv8");
                propU32(offReg, 0u);
                propStr(offEnableMeth, "psci");
            endNode();
        endNode();
        beginNode("psci");
            propStr(offCompat, "arm,psci-1.0");
            propStr(offMethod, "hvc");
        endNode();
        beginNode("gunyah-vm-config");
            propStr(offImageName, "uke-vm");
            propStr(offVmType, "aarch64-guest");
            propStr(offOsType, "linux");
            propU64(offKernEntry, entryOffset);
            beginNode("memory");
                propU32(offAddrCells, 2u);
                propU32(offSizeCells, 2u);
                propU64(offBaseAddr, ipaBase);
                propU64(offSizeMin, memSize);
                propU64(offSizeMax, memSize);
            endNode();
            beginNode("vcpus");
                propStr(offAffinity, "proxy");
                propStr(offConfig, "/cpus");
                propU32(offTimeslice, 5000u);
                propU32(offPriority, 0xffffffffu);
            endNode();
        endNode();
        if (shmSize > 0) {
            beginNode("reserved-memory");
                propU32(offAddrCells, 2u);
                propU32(offSizeCells, 2u);
                propEmpty(offRanges);
                beginNode(shmNodeName);
                    propU32(offQcomLabel, shmLabel);
                    propReg2x2(offReg, shmBase, shmSize);
                endNode();
            endNode();
        }
        beginNode("chosen");
        endNode();
    endNode();
    putU32(9u); // FDT_END

    const uint32_t offStruct  = 56u;
    const uint32_t sizeStruct = static_cast<uint32_t>(s - (out + offStruct));
    const uint32_t offStrings = offStruct + sizeStruct;
    memcpy(out + offStrings, strings, strSize);
    const uint32_t totalSize  = static_cast<uint32_t>(align4(offStrings + strSize));

    wrBe32(out + 0,  kFdtMagicBe);
    wrBe32(out + 4,  totalSize);
    wrBe32(out + 8,  offStruct);
    wrBe32(out + 12, offStrings);
    wrBe32(out + 16, 40u);
    wrBe32(out + 20, 17u);
    wrBe32(out + 24, 16u);
    wrBe32(out + 28, 0u);
    wrBe32(out + 32, strSize);
    wrBe32(out + 36, sizeStruct);
    return totalSize;
}

bool parseGunyahRmFromFdt(const uint8_t *fdt, size_t maxAvail,
                          uint64_t *txCapOut, uint64_t *rxCapOut) {
    if (!fdt || maxAvail < 40) return false;
    if (rdBe32(fdt + 0) != kFdtMagicBe) return false;

    const uint32_t totalSize = rdBe32(fdt + 4);
    const uint32_t offStruct = rdBe32(fdt + 8);
    const uint32_t offStrings = rdBe32(fdt + 12);
    const uint32_t sizeStrings = rdBe32(fdt + 32);
    const uint32_t sizeStruct = rdBe32(fdt + 36);

    if (totalSize < 64 || totalSize > 0x400000u || totalSize > maxAvail) return false;
    if (offStruct < 40 || offStruct >= totalSize) return false;
    if (offStrings < 40 || offStrings >= totalSize) return false;
    if (sizeStruct > totalSize - offStruct) return false;
    if (sizeStrings > totalSize - offStrings) return false;

    const uint8_t *structBase = fdt + offStruct;
    const uint8_t *structEnd  = structBase + sizeStruct;
    const char *strBase       = reinterpret_cast<const char *>(fdt + offStrings);
    const size_t strLen       = sizeStrings;

    constexpr int kMaxDepth = 32;
    bool nodeMatch[kMaxDepth] = {};
    bool nodeHasReg[kMaxDepth] = {};
    uint64_t nodeTx[kMaxDepth] = {};
    uint64_t nodeRx[kMaxDepth] = {};
    int depth = -1;

    const uint8_t *cur = structBase;
    while (cur + 4 <= structEnd) {
        const uint32_t tok = rdBe32(cur);
        cur += 4;
        if (tok == 1u) {
            const uint8_t *nameStart = cur;
            while (cur < structEnd && *cur != 0) ++cur;
            if (cur >= structEnd) return false;
            const size_t nlen = static_cast<size_t>(cur - nameStart);
            ++cur;
            const size_t step = align4(nlen + 1u) - (nlen + 1u);
            if (step > static_cast<size_t>(structEnd - cur)) return false;
            cur += step;

            ++depth;
            if (depth >= 0 && depth < kMaxDepth) {
                nodeMatch[depth] = false;
                nodeHasReg[depth] = false;
                nodeTx[depth] = 0;
                nodeRx[depth] = 0;
                const char *cname = reinterpret_cast<const char *>(nameStart);
                if (nlen >= 25 && memcmp(cname, "qcom,resource-manager-rpc", 25) == 0) {
                    nodeMatch[depth] = true;
                }
            }
        } else if (tok == 2u) {
            if (depth >= 0 && depth < kMaxDepth) {
                if (nodeMatch[depth] && nodeHasReg[depth] &&
                    nodeTx[depth] != 0 && nodeRx[depth] != 0) {
                    *txCapOut = nodeTx[depth];
                    *rxCapOut = nodeRx[depth];
                    return true;
                }
            }
            if (depth < 0) return false;
            --depth;
        } else if (tok == 3u) {
            if (cur + 8 > structEnd) return false;
            const uint32_t plen = rdBe32(cur);
            const uint32_t nameoff = rdBe32(cur + 4);
            cur += 8;
            const size_t alignedLen = align4(plen);
            if (alignedLen > static_cast<size_t>(structEnd - cur)) return false;
            const uint8_t *pdata = cur;
            cur += alignedLen;

            if (depth >= 0 && depth < kMaxDepth && nameoff < strLen) {
                const char *pname = strBase + nameoff;
                const size_t maxPname = strLen - nameoff;
                if (maxPname >= 4 && strncmp(pname, "reg", 4) == 0 && plen >= 16) {
                    nodeTx[depth] = rdBe64(pdata + 0);
                    nodeRx[depth] = rdBe64(pdata + 8);
                    nodeHasReg[depth] = true;
                } else if (maxPname >= 11 && strncmp(pname, "compatible", 11) == 0) {
                    size_t off = 0;
                    while (off < plen) {
                        const char *s = reinterpret_cast<const char *>(pdata + off);
                        size_t sl = 0;
                        while (off + sl < plen && s[sl] != '\0') ++sl;
                        if (sl == 23 && memcmp(s, "gunyah-resource-manager", 23) == 0) {
                            nodeMatch[depth] = true;
                        }
                        off += sl + 1;
                    }
                }
            }
        } else if (tok == 4u) {
            continue;
        } else if (tok == 9u) {
            break;
        } else {
            return false;
        }
    }
    return false;
}

bool scanAblHandoffForRmCaps(uint64_t *txCapOut, uint64_t *rxCapOut, uint64_t *fdtPhysOut) {
    for (uint64_t chunkBase = kAblHandoffBase;
         chunkBase < kAblHandoffBase + kAblHandoffSize;
         chunkBase += kScanChunkSize) {
        const uint64_t mapLen = (chunkBase + kScanChunkSize + 0x400000ULL <= kAblHandoffBase + kAblHandoffSize)
                                  ? (kScanChunkSize + 0x400000ULL)
                                  : (kAblHandoffBase + kAblHandoffSize - chunkBase);
        IODeviceMemory *mem = IODeviceMemory::withRange(chunkBase, mapLen);
        if (!mem) continue;
        IOMemoryMap *map = mem->map(kIOMapAnywhere | kIOMapReadOnly);
        if (map) {
            const uint8_t *baseVa = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
            for (uint64_t off = 0; off < kScanChunkSize && off + 64 <= mapLen; off += 4096ULL) {
                if (rdBe32(baseVa + off) == kFdtMagicBe) {
                    uint64_t tx = 0, rx = 0;
                    if (parseGunyahRmFromFdt(baseVa + off, static_cast<size_t>(mapLen - off), &tx, &rx)) {
                        *txCapOut = tx;
                        *rxCapOut = rx;
                        if (fdtPhysOut) *fdtPhysOut = chunkBase + off;
                        map->release();
                        mem->release();
                        return true;
                    }
                }
            }
            map->release();
        }
        mem->release();
    }
    return false;
}

SmcccRes callHvc(uint64_t a0, uint64_t a1 = 0, uint64_t a2 = 0,
                 uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    __asm__ volatile("hvc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5)
        :
        : "memory", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17");
    return {x0, x1, x2, x3, x4, x5};
}

SmcccRes callSmc(uint64_t a0, uint64_t a1 = 0, uint64_t a2 = 0,
                 uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    __asm__ volatile("smc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5)
        :
        : "memory", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17");
    return {x0, x1, x2, x3, x4, x5};
}

SmcccRes callHyp(bool useSmc, uint64_t a0, uint64_t a1 = 0, uint64_t a2 = 0,
                 uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0) {
    return useSmc ? callSmc(a0, a1, a2, a3, a4, a5)
                  : callHvc(a0, a1, a2, a3, a4, a5);
}

void publishProp(const char *key, const char *val) {
    IOService *target = IOService::getPlatform();
    if (!target) target = IOService::getServiceRoot();
    if (target) target->setProperty(key, val);
    IOLog("UKE GUNYAH: %s = %s\n", key, val);
}

bool loadLiveRmCaps(uint64_t *txCapOut, uint64_t *rxCapOut,
                    uint64_t *fdtPhysOut, const char **srcOut) {
    uint64_t tx = kFallbackRmTxCapId;
    uint64_t rx = kFallbackRmRxCapId;
    uint64_t fdtPhys = 0;
    const char *src = "fallback";
    bool ok = false;

    if (scanAblHandoffForRmCaps(&tx, &rx, &fdtPhys)) {
        src = "live-fdt";
        ok = true;
    }

    char argBuf[64] = {0};
    if (PE_parse_boot_argn("gunyah-tx-cap", argBuf, sizeof(argBuf))) {
        uint64_t v = static_cast<uint64_t>(strtoul(argBuf, nullptr, 0));
        if (v != 0) { tx = v; src = "bootarg"; ok = true; }
    }
    memset(argBuf, 0, sizeof(argBuf));
    if (PE_parse_boot_argn("gunyah-rx-cap", argBuf, sizeof(argBuf))) {
        uint64_t v = static_cast<uint64_t>(strtoul(argBuf, nullptr, 0));
        if (v != 0) { rx = v; src = "bootarg"; ok = true; }
    }

    if (txCapOut) *txCapOut = tx;
    if (rxCapOut) *rxCapOut = rx;
    if (fdtPhysOut) *fdtPhysOut = fdtPhys;
    if (srcOut) *srcOut = src;
    return ok;
}

// Caller must hold gEnv.lock (or be in single-threaded boot probe before publish).
int rmRpcCallLocked(uint32_t msgId, const void *reqPayload, size_t reqLen,
                    size_t *replyLenOut, int64_t *sendErrOut, int64_t *recvErrOut,
                    unsigned *notifsSeenOut) {
    if (sizeof(RmRpcHdr) + reqLen > 240) return -1;

    for (unsigned d = 0; d < 8; ++d) {
        SmcccRes dr = callHyp(gEnv.useSmc, kGhMsgqRecv, gEnv.rxCap,
                              reinterpret_cast<uintptr_t>(gRxBuf), 240, 0);
        if (static_cast<int64_t>(dr.a0) != kGhErrOk) break;
    }

    const uint16_t seq = gSeq++;
    memset(gTxBuf, 0, sizeof(gTxBuf));
    RmRpcHdr hdr = {kRmApiV1Hdr2, kRmTypeReq, seq, msgId};
    memcpy(gTxBuf, &hdr, sizeof(hdr));
    if (reqLen && reqPayload) memcpy(gTxBuf + sizeof(hdr), reqPayload, reqLen);

    const size_t totalTx = sizeof(hdr) + reqLen;
    SmcccRes sr = callHyp(gEnv.useSmc, kGhMsgqSend, gEnv.txCap, totalTx,
                          reinterpret_cast<uintptr_t>(gTxBuf), kGhMsgqTxPush, 0);
    if (sendErrOut) *sendErrOut = static_cast<int64_t>(sr.a0);
    if (static_cast<int64_t>(sr.a0) != kGhErrOk) return -2;

    unsigned notifs = 0;
    int64_t lastRecvErr = kGhErrMsgqEmpty;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        memset(gRxBuf, 0, sizeof(gRxBuf));
        SmcccRes rr = callHyp(gEnv.useSmc, kGhMsgqRecv, gEnv.rxCap,
                              reinterpret_cast<uintptr_t>(gRxBuf), 240, 0);
        lastRecvErr = static_cast<int64_t>(rr.a0);
        if (lastRecvErr == kGhErrOk) {
            const size_t got = static_cast<size_t>(rr.a1);
            if (got >= sizeof(RmRpcHdr)) {
                RmRpcHdr rh;
                memcpy(&rh, gRxBuf, sizeof(rh));
                const uint8_t rtype = rh.type & 0x3u;
                if (rtype == kRmTypeNotif) {
                    gLastNotifId = rh.msg_id;
                    gLastNotifW0 = 0;
                    gLastNotifW1 = 0;
                    if (got >= sizeof(RmRpcHdr) + 4) memcpy(&gLastNotifW0, gRxBuf + sizeof(RmRpcHdr), 4);
                    if (got >= sizeof(RmRpcHdr) + 8) memcpy(&gLastNotifW1, gRxBuf + sizeof(RmRpcHdr) + 4, 4);
                    ++notifs;
                    continue;
                }
                if (rtype == kRmTypeReply && rh.seq == seq) {
                    size_t totalLen = got;
                    const uint8_t remFrags = static_cast<uint8_t>((rh.type >> 2) & 0x3fu);
                    uint8_t gotFrags = 0;
                    for (unsigned fa = 0; gotFrags < remFrags && fa < 100; ++fa) {
                        memset(gRxFrag, 0, sizeof(gRxFrag));
                        SmcccRes fr = callHyp(gEnv.useSmc, kGhMsgqRecv, gEnv.rxCap,
                                              reinterpret_cast<uintptr_t>(gRxFrag), 240, 0);
                        const int64_t fErr = static_cast<int64_t>(fr.a0);
                        if (fErr == kGhErrOk) {
                            const size_t fgot = static_cast<size_t>(fr.a1);
                            if (fgot >= sizeof(RmRpcHdr)) {
                                RmRpcHdr fh;
                                memcpy(&fh, gRxFrag, sizeof(fh));
                                const uint8_t ftype = fh.type & 0x3u;
                                if (ftype == 0u && fh.seq == seq) { // RM_RPC_MSG_TYPE_CONTINUED
                                    const size_t pay = fgot - sizeof(RmRpcHdr);
                                    if (totalLen + pay <= sizeof(gRxBuf)) {
                                        memcpy(gRxBuf + totalLen, gRxFrag + sizeof(RmRpcHdr), pay);
                                        totalLen += pay;
                                    }
                                    ++gotFrags;
                                    continue;
                                }
                            }
                            ++notifs;
                            continue;
                        }
                        if (fErr != kGhErrMsgqEmpty) break;
                        IOSleep(5);
                    }
                    if (replyLenOut) *replyLenOut = totalLen;
                    if (recvErrOut) *recvErrOut = kGhErrOk;
                    if (notifsSeenOut) *notifsSeenOut = notifs;
                    return 0;
                }
            }
            ++notifs;
            continue;
        }
        if (lastRecvErr != kGhErrMsgqEmpty) break;
        IOSleep(10);
    }
    if (recvErrOut) *recvErrOut = lastRecvErr;
    if (notifsSeenOut) *notifsSeenOut = notifs;
    return -3;
}

Sm7675ScmResult doScmAssignMultiLocked(uint64_t pa, uint64_t sz,
                                       const uint32_t *srcVmids, unsigned nSrc,
                                       const uint32_t *dstVmids, const uint32_t *dstPerms,
                                       unsigned nDst) {
    if (!gEnv.scmVa || gEnv.scmPhys == 0 || nSrc == 0 || nSrc > 8 || nDst == 0 || nDst > 4)
        return {-999, 0, 0, 0};
    memset(gEnv.scmVa, 0, 4096u);

    auto *mi = reinterpret_cast<ScmMemMapInfo *>(gEnv.scmVa + 0x000);
    mi->mem_addr = pa;
    mi->mem_size = sz;

    auto *src = reinterpret_cast<uint32_t *>(gEnv.scmVa + 0x040);
    for (unsigned i = 0; i < nSrc; ++i) src[i] = srcVmids[i];

    auto *dst = reinterpret_cast<ScmCurPermInfo *>(gEnv.scmVa + 0x080);
    for (unsigned i = 0; i < nDst; ++i) {
        dst[i].vmid = dstVmids[i];
        dst[i].perm = dstPerms[i];
        dst[i].ctx = 0;
        dst[i].ctx_size = 0;
        dst[i].unused = 0;
    }

    auto *ext = reinterpret_cast<uint64_t *>(gEnv.scmVa + 0x100);
    ext[0] = sizeof(uint32_t) * nSrc;
    ext[1] = gEnv.scmPhys + 0x080ULL;
    ext[2] = sizeof(ScmCurPermInfo) * nDst;
    ext[3] = 0ULL;

    cleanInvalidateRange(gEnv.scmVa, 4096u);
    return sm7675_scm_call(kScmSvcMp, kScmMpAssign, kScmAssignArgInfo,
                           gEnv.scmPhys + 0x000ULL, sizeof(ScmMemMapInfo),
                           gEnv.scmPhys + 0x040ULL, gEnv.scmPhys + 0x100ULL);
}

Sm7675ScmResult doScmAssignLocked(uint64_t pa, uint64_t sz,
                                  uint32_t srcVmid, uint32_t dstVmid, uint32_t dstPerm) {
    return doScmAssignMultiLocked(pa, sz, &srcVmid, 1u, &dstVmid, &dstPerm, 1u);
}

int rmMemLendMultiLocked(uint16_t guestVmid, uint8_t perms,
                         const UkeGunyahChunk *chunks, unsigned nChunks,
                         int32_t *errOut, uint32_t *handleOut) {
    if (!chunks || nChunks == 0 || nChunks > kMaxGuestChunks) return -1;
    // First packet: MEM_LEND supports up to 12 SGL entries (24B overhead + 12*16B = 216B <= 240B).
    // If nChunks > 12, set MEM_CREATE_FLAG_APPEND (0x02) and stream the rest via MEM_APPEND (0x51000018).
    const unsigned firstBatch = (nChunks > 12u) ? 12u : nChunks;
    const bool needAppend = (nChunks > 12u);

    uint8_t req[232];
    memset(req, 0, sizeof(req));
    // Header (8B): mem_type=0, pad0=0, flags, pad1=0, label=0
    req[2] = needAppend ? kRmMemCreateAppend : 0u;
    // ACL (8B): acl_n=1, acl_pad=0, acl_vmid, acl_perms, acl_rsvd=0
    uint16_t aclN = 1u;
    memcpy(req + 8,  &aclN, 2);
    memcpy(req + 12, &guestVmid, 2);
    req[14] = perms;
    // Mem entries header (4B): mem_n, mem_pad=0
    uint16_t memN = static_cast<uint16_t>(firstBatch);
    memcpy(req + 16, &memN, 2);
    size_t pos = 20u;
    for (unsigned i = 0; i < firstBatch; ++i) {
        memcpy(req + pos,     &chunks[i].phys, 8);
        memcpy(req + pos + 8, &chunks[i].size, 8);
        pos += 16u;
    }
    // attr_n (4B) = 0
    pos += 4u;

    size_t rl = 0; int64_t se = 0, re = 0; unsigned nf = 0;
    int rc = rmRpcCallLocked(kRmMsgMemLend, req, pos, &rl, &se, &re, &nf);
    int32_t err = -999;
    uint32_t h = 0;
    if (rc == 0 && rl >= sizeof(RmRpcHdr) + 4) {
        memcpy(&err, gRxBuf + sizeof(RmRpcHdr), 4);
        if (err == 0 && rl >= sizeof(RmRpcHdr) + 8) memcpy(&h, gRxBuf + sizeof(RmRpcHdr) + 4, 4);
    }
    if (rc != 0 || err != 0 || !needAppend) {
        if (errOut) *errOut = err;
        if (handleOut) *handleOut = h;
        return rc;
    }

    // Stream remaining chunks via MEM_APPEND (up to 13 SGL entries/packet: 12B hdr + 13*16B = 220B <= 240B).
    unsigned sent = firstBatch;
    while (sent < nChunks) {
        const unsigned rem = nChunks - sent;
        const unsigned batch = (rem > 13u) ? 13u : rem;
        const bool isLast = (sent + batch >= nChunks);

        uint8_t areq[232];
        memset(areq, 0, sizeof(areq));
        memcpy(areq + 0, &h, 4);
        areq[4] = isLast ? kRmMemAppendDone : 0u;
        uint16_t sglN = static_cast<uint16_t>(batch);
        memcpy(areq + 8, &sglN, 2);
        size_t apos = 12u;
        for (unsigned i = 0; i < batch; ++i) {
            memcpy(areq + apos,     &chunks[sent + i].phys, 8);
            memcpy(areq + apos + 8, &chunks[sent + i].size, 8);
            apos += 16u;
        }
        rl = 0; se = 0; re = 0; nf = 0;
        rc = rmRpcCallLocked(kRmMsgMemAppend, areq, apos, &rl, &se, &re, &nf);
        err = -999;
        if (rc == 0 && rl >= sizeof(RmRpcHdr) + 4) {
            memcpy(&err, gRxBuf + sizeof(RmRpcHdr), 4);
        }
        if (rc != 0 || err != 0) {
            if (errOut) *errOut = err;
            if (handleOut) *handleOut = h;
            return rc;
        }
        sent += batch;
    }

    if (errOut) *errOut = 0;
    if (handleOut) *handleOut = h;
    return 0;
}

uint8_t *guestVaForRange(UkeGunyahVm *vm, uint64_t off, uint64_t len) {
    if (!vm) return nullptr;
    for (unsigned i = 0; i < vm->chunkCount; ++i) {
        const UkeGunyahChunk &c = vm->chunks[i];
        if (off >= c.guestOff && off + len <= c.guestOff + c.size) {
            return c.va + (off - c.guestOff);
        }
    }
    return nullptr;
}

int rmMemShareLocked(uint16_t guestVmid, uint16_t selfVmid, uint8_t perms, uint32_t label,
                     uint64_t pa, uint64_t sz, int32_t *errOut, uint32_t *handleOut) {
    struct __attribute__((packed)) {
        uint8_t  mem_type, pad0, flags, pad1;
        uint32_t label;
        uint16_t acl_n, acl_pad;
        uint16_t acl0_vmid; uint8_t acl0_perms, acl0_rsvd;
        uint16_t acl1_vmid; uint8_t acl1_perms, acl1_rsvd;
        uint16_t mem_n, mem_pad;
        uint64_t phys_addr, size;
        uint32_t attr_n;
    } req = {0, 0, 0, 0, label, 2, 0, guestVmid, perms, 0, selfVmid, perms, 0, 1, 0, pa, sz, 0};

    size_t rl = 0; int64_t se = 0, re = 0; unsigned nf = 0;
    int rc = rmRpcCallLocked(kRmMsgMemShare, &req, sizeof(req), &rl, &se, &re, &nf);
    int32_t err = -999;
    uint32_t h = 0;
    if (rc == 0 && rl >= sizeof(RmRpcHdr) + 4) {
        memcpy(&err, gRxBuf + sizeof(RmRpcHdr), 4);
        if (err == 0 && rl >= sizeof(RmRpcHdr) + 8) memcpy(&h, gRxBuf + sizeof(RmRpcHdr) + 4, 4);
    }
    if (errOut) *errOut = err;
    if (handleOut) *handleOut = h;
    return rc;
}

int rmMemReclaimLocked(uint32_t handle, int32_t *errOut) {
    struct __attribute__((packed)) {
        uint32_t mem_handle;
        uint8_t  flags, pad0;
        uint16_t pad1;
    } req = {handle, 0, 0, 0};

    size_t rl = 0; int64_t se = 0, re = 0; unsigned nf = 0;
    int rc = rmRpcCallLocked(kRmMsgMemReclaim, &req, sizeof(req), &rl, &se, &re, &nf);
    int32_t err = -999;
    if (rc == 0 && rl >= sizeof(RmRpcHdr) + 4) memcpy(&err, gRxBuf + sizeof(RmRpcHdr), 4);
    if (errOut) *errOut = err;
    return rc;
}

int rmVmSimpleLocked(uint32_t msgId, uint16_t vmid, int32_t *errOut) {
    struct __attribute__((packed)) {
        uint16_t vmid;
        uint16_t reserved;
    } req = {vmid, 0};
    size_t rl = 0; int64_t se = 0, re = 0; unsigned nf = 0;
    int rc = rmRpcCallLocked(msgId, &req, sizeof(req), &rl, &se, &re, &nf);
    int32_t err = -999;
    if (rc == 0 && rl >= sizeof(RmRpcHdr) + 4) memcpy(&err, gRxBuf + sizeof(RmRpcHdr), 4);
    if (errOut) *errOut = err;
    return rc;
}

void teardownVmLocked(UkeGunyahVm *vm, uint64_t *maskOut, int32_t *lastErrOut) {
    uint64_t mask = 0;
    int32_t lastErr = 0;

    if (vm->started && vm->lastVcpuState != UKE_GUNYAH_VCPU_POWERED_OFF) {
        // Linux gh_rm_vm_stop: { u16 vmid; u16 flags (1=FORCE_STOP); u32 stop_reason (1=FORCE_STOP); }
        struct __attribute__((packed)) {
            uint16_t vmid;
            uint16_t flags;
            uint32_t stop_reason;
        } stopReq = {vm->vmid, 1u, 1u};
        size_t sl = 0; int64_t ss = 0, sr = 0; unsigned sn = 0;
        (void)rmRpcCallLocked(kRmMsgVmStop, &stopReq, sizeof(stopReq), &sl, &ss, &sr, &sn);
        IOSleep(20);
    }
    if (vm->configured) {
        int32_t e = 0;
        int rc = 0;
        for (int attempt = 0; attempt < 10; ++attempt) {
            rc = rmVmSimpleLocked(kRmMsgVmReset, vm->vmid, &e);
            if (rc == 0 && e == 0) break;
            if (e != 20) break; // retry only on GH_RM_ERROR_BUSY (20)
            IOSleep(20);
        }
        if (rc != 0 || e != 0) { mask |= (1ULL << 0); lastErr = (rc != 0) ? rc : e; }
    }
    if (vm->vmid != 0) {
        int32_t e = 0;
        int rc = 0;
        for (int attempt = 0; attempt < 10; ++attempt) {
            rc = rmVmSimpleLocked(kRmMsgVmDeallocate, vm->vmid, &e);
            if (rc == 0 && e == 0) break;
            if (e != 20) break; // retry only on GH_RM_ERROR_BUSY (20)
            IOSleep(20);
        }
        if (rc != 0 || e != 0) { mask |= (1ULL << 1); lastErr = (rc != 0) ? rc : e; }
        vm->vmid = 0;
    }

    bool mainReclaimed = !vm->mainLent;
    if (vm->mainLent) {
        int32_t e = 0;
        int rc = rmMemReclaimLocked(vm->mainMemHandle, &e);
        if (rc == 0 && e == 0) {
            mainReclaimed = true;
            vm->mainLent = false;
        } else {
            mask |= (1ULL << 2);
            lastErr = (rc != 0) ? rc : e;
        }
    }
    bool allMainUnassigned = true;
    for (unsigned i = 0; i < vm->chunkCount; ++i) {
        UkeGunyahChunk &c = vm->chunks[i];
        bool chunkUnassigned = !c.scmAssigned;
        if (c.scmAssigned && mainReclaimed) {
            Sm7675ScmResult r = doScmAssignLocked(c.phys, c.size, vm->guestScm, vm->selfScm, 7u);
            if (r.x0 == 0 && r.x1 == 0) {
                chunkUnassigned = true;
                c.scmAssigned = false;
            } else {
                mask |= (1ULL << 3);
                lastErr = static_cast<int32_t>(r.x1 ? r.x1 : r.x0);
            }
        }
        if (!chunkUnassigned) allMainUnassigned = false;
        if (c.fromCma && c.cmaHandle && mainReclaimed && chunkUnassigned) {
            if (uke_gunyah_cma_free_contig) uke_gunyah_cma_free_contig(c.cmaHandle);
            c.cmaHandle = nullptr;
            c.va = nullptr;
            c.phys = 0;
        } else if (!c.fromPool && c.buf && mainReclaimed && chunkUnassigned) {
            if (c.prepared) c.buf->complete();
            c.buf->release();
            c.buf = nullptr;
            c.va = nullptr;
            c.phys = 0;
        }
    }
    if (vm->usesPool && mainReclaimed && allMainUnassigned) {
        gEnv.poolInUse = false;
        vm->usesPool = false;
    }

    bool shmReclaimed = !vm->shmShared;
    if (vm->shmShared) {
        int32_t e = 0;
        int rc = rmMemReclaimLocked(vm->shmMemHandle, &e);
        if (rc == 0 && e == 0) {
            shmReclaimed = true;
            vm->shmShared = false;
        } else {
            mask |= (1ULL << 4);
            lastErr = (rc != 0) ? rc : e;
        }
    }
    bool shmUnassigned = !vm->shmScmAssigned;
    if (vm->shmScmAssigned && shmReclaimed) {
        const uint32_t src[2] = {vm->guestScm, vm->selfScm};
        const uint32_t dst[1] = {vm->selfScm};
        const uint32_t perm[1] = {7u};
        Sm7675ScmResult r = doScmAssignMultiLocked(vm->shmPhys, vm->shmSize, src, 2u, dst, perm, 1u);
        if (r.x0 == 0 && r.x1 == 0) {
            shmUnassigned = true;
            vm->shmScmAssigned = false;
        } else {
            mask |= (1ULL << 5);
            lastErr = static_cast<int32_t>(r.x1 ? r.x1 : r.x0);
        }
    }

    // Only release physical shm buffer if Stage-2 ownership is safely back in HLOS
    if (vm->shmBuf && shmReclaimed && shmUnassigned) {
        if (vm->shmPrepared) vm->shmBuf->complete();
        vm->shmBuf->release();
        vm->shmBuf = nullptr;
    }

    vm->configured = false;
    vm->initialized = false;
    vm->started = false;
    vm->vcpuCapId = 0;
    vm->vcpuCount = 0;
    vm->doorbellTxCount = 0;
    if (maskOut) *maskOut = mask;
    if (lastErrOut) *lastErrOut = lastErr;
}

} // namespace

// ============================================================================
// Exported C API consumed by UkeGunyahService.cpp (IOUserClient) & boot selftest
// ============================================================================
extern "C" {

void uke_gunyah_get_caps(uint64_t out6[6]) {
    if (!out6) return;
    out6[0] = gEnv.ready ? 1ULL : 0ULL;
    out6[1] = (gEnv.useSmc ? 1ULL : 0ULL) | (gEnv.liveCapOk ? 2ULL : 0ULL);
    out6[2] = gEnv.apiInfo;
    out6[3] = gEnv.flags0;
    out6[4] = gEnv.hostVmid ? gEnv.hostVmid : kHlosVmid;
    out6[5] = UKE_GUNYAH_MAX_RAM_SIZE;
}

IOReturn uke_gunyah_vm_create(uint64_t ramSize, uint64_t shmSize, uint64_t ipaBase,
                              UkeGunyahVm **vmOut, uint64_t out4[4]) {
    if (!vmOut || !out4 || !gEnv.ready || !gEnv.lock) return kIOReturnNotReady;

    if (ramSize == 0) ramSize = UKE_GUNYAH_DEFAULT_RAM_SIZE;
    const uint64_t hostPage = (page_size >= 4096u) ? static_cast<uint64_t>(page_size) : 4096ULL;
    if (shmSize == 0) shmSize = (UKE_GUNYAH_DEFAULT_SHM_SIZE >= hostPage) ? UKE_GUNYAH_DEFAULT_SHM_SIZE : hostPage;
    if (ipaBase == 0) ipaBase = UKE_GUNYAH_DEFAULT_IPA_BASE;

    // Validate alignments & bounds
    if (ramSize < UKE_GUNYAH_DEFAULT_RAM_SIZE || ramSize > UKE_GUNYAH_MAX_RAM_SIZE ||
        (ramSize & 0x1fffffULL) != 0) {
        return kIOReturnBadArgument;
    }
    if (shmSize < hostPage || shmSize > UKE_GUNYAH_MAX_SHM_SIZE || (shmSize & (hostPage - 1ULL)) != 0) {
        return kIOReturnBadArgument;
    }
    if ((ipaBase & 0x1fffffULL) != 0) return kIOReturnBadArgument;

    auto *vm = static_cast<UkeGunyahVm *>(IOMalloc(sizeof(UkeGunyahVm)));
    if (!vm) return kIOReturnNoMemory;
    memset(vm, 0, sizeof(*vm));
    vm->ipaBase = ipaBase;
    vm->ramSize = ramSize;
    vm->shmIpa  = ipaBase + ramSize;
    vm->shmSize = shmSize;
    vm->selfVmid = gEnv.hostVmid ? gEnv.hostVmid : kHlosVmid;
    vm->selfScm  = scmMappedVmid(vm->selfVmid);

    const IOOptionBits kOpts =
        static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
        static_cast<IOOptionBits>(kIODirectionInOut);

    auto freeAllChunks = [&]() {
        if (vm->usesPool) {
            IOLockLock(gEnv.lock);
            gEnv.poolInUse = false;
            IOLockUnlock(gEnv.lock);
            vm->usesPool = false;
        }
        for (unsigned i = 0; i < vm->chunkCount; ++i) {
            if (vm->chunks[i].fromCma && vm->chunks[i].cmaHandle) {
                if (uke_gunyah_cma_free_contig) uke_gunyah_cma_free_contig(vm->chunks[i].cmaHandle);
                vm->chunks[i].cmaHandle = nullptr;
            } else if (!vm->chunks[i].fromPool && vm->chunks[i].buf) {
                if (vm->chunks[i].prepared) vm->chunks[i].buf->complete();
                vm->chunks[i].buf->release();
                vm->chunks[i].buf = nullptr;
            }
        }
        vm->chunkCount = 0;
    };

    // Fast path 0: XNU pseudo-CMA (opt-in via uke-gunyah-cma.patch + gunyah-cma-mb=2048).
    // Allocates 64 MiB -> 2 MiB contiguous chunks monotonically via cpm_allocate() + vm_page_relocate()
    // and returns 100% of pages to macOS immediately on VM destroy.
    uint64_t allocated = 0;
    const uint64_t cmaCap = (uke_gunyah_cma_info && uke_gunyah_cma_alloc_contig && uke_gunyah_cma_free_contig)
        ? uke_gunyah_cma_info() : 0ULL;
    if (cmaCap >= ramSize) {
        static constexpr uint64_t kCmaSizes[6] = {
            64ULL * 1024 * 1024, 32ULL * 1024 * 1024,
            16ULL * 1024 * 1024,  8ULL * 1024 * 1024,
             4ULL * 1024 * 1024,  2ULL * 1024 * 1024
        };
        unsigned start_ci = 0;
        while (allocated < ramSize && vm->chunkCount < kMaxGuestChunks) {
            const uint64_t rem = ramSize - allocated;
            uint64_t cpa = 0, cva = 0;
            void *ch = nullptr;
            uint64_t got = 0;
            for (unsigned ci = start_ci; ci < 6u; ++ci) {
                const uint64_t sz = kCmaSizes[ci];
                if (sz > rem) continue;
                if (uke_gunyah_cma_alloc_contig(sz, &cpa, &cva, &ch) == KERN_SUCCESS && ch && cpa && cva) {
                    got = sz;
                    break;
                }
                // Monotonic downgrade: don't retry exhausted larger chunk sizes on every iteration.
                start_ci = ci + 1u;
            }
            if (got == 0) break;
            memset(reinterpret_cast<void *>(cva), 0, static_cast<size_t>(got));
            UkeGunyahChunk &c = vm->chunks[vm->chunkCount++];
            c.buf = nullptr;
            c.cmaHandle = ch;
            c.phys = cpa;
            c.va = reinterpret_cast<uint8_t *>(cva);
            c.size = got;
            c.guestOff = allocated;
            c.prepared = true;
            c.scmAssigned = false;
            c.fromPool = false;
            c.fromCma = true;
            allocated += got;
        }
        IOLog("UKE GUNYAH: CMA alloc target=%lluM got=%lluM chunks=%u (cap=%lluM)\n",
              static_cast<unsigned long long>(ramSize >> 20),
              static_cast<unsigned long long>(allocated >> 20),
              vm->chunkCount,
              static_cast<unsigned long long>(cmaCap >> 20));
        if (allocated < ramSize) {
            // Fail fast instead of falling into slow 512-chunk IOBufferMemoryDescriptor scans.
            freeAllChunks();
            IOFree(vm, sizeof(*vm));
            return kIOReturnNoMemory;
        }
    }

    // Fast path 1: borrow from pre-reserved physical pool (up to ramSize) and dynamically top-up any remainder.
    IOLockLock(gEnv.lock);
    if (allocated < ramSize && !gEnv.poolInUse && gEnv.poolCount > 0) {
        gEnv.poolInUse = true;
        vm->usesPool = true;
        for (unsigned i = 0; i < gEnv.poolCount && allocated < ramSize && vm->chunkCount < kMaxGuestChunks; ++i) {
            const UkeGunyahChunk &p = gEnv.pool[i];
            const uint64_t rem = ramSize - allocated;
            const uint64_t take = (p.size < rem) ? p.size : rem;
            UkeGunyahChunk &c = vm->chunks[vm->chunkCount++];
            c.buf = nullptr;
            c.phys = p.phys;
            c.va = p.va;
            c.size = take;
            c.guestOff = allocated;
            c.prepared = true;
            c.scmAssigned = false;
            c.fromPool = true;
            allocated += take;
        }
    }
    IOLockUnlock(gEnv.lock);
    if (vm->usesPool) {
        for (unsigned i = 0; i < vm->chunkCount; ++i) {
            memset(vm->chunks[i].va, 0, static_cast<size_t>(vm->chunks[i].size));
        }
    }

    // Fallback: allocate remaining Guest RAM dynamically in scatter-gather chunks
    // (8 MiB -> 4 MiB -> 2 MiB -> 1 MiB -> 512 KiB -> 256 KiB -> 128 KiB) to survive host RAM fragmentation.
    static constexpr uint64_t kDynSizes[7] = {
        8ULL * 1024 * 1024, 4ULL * 1024 * 1024, 2ULL * 1024 * 1024,
        1ULL * 1024 * 1024, 512ULL * 1024,      256ULL * 1024,
        128ULL * 1024
    };
    while (allocated < ramSize && vm->chunkCount < kMaxGuestChunks) {
        const uint64_t rem = ramSize - allocated;
        IOBufferMemoryDescriptor *buf = nullptr;
        uint64_t gotSize = 0;
        for (unsigned ti = 0; ti < 7u; ++ti) {
            const uint64_t sz = kDynSizes[ti];
            if (sz > rem || sz == 0) continue;
            if (sz >= 2ULL * 1024 * 1024) {
                buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                    kernel_task, kOpts, static_cast<mach_vm_size_t>(sz), 0x0000000FFFE00000ULL);
            }
            if (!buf) {
                buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                    kernel_task, kOpts, static_cast<mach_vm_size_t>(sz), 0x0000000FFFFFF000ULL);
            }
            if (buf) {
                gotSize = sz;
                break;
            }
        }
        if (!buf || buf->prepare() != kIOReturnSuccess) {
            if (buf) buf->release();
            freeAllChunks();
            IOFree(vm, sizeof(*vm));
            return kIOReturnNoMemory;
        }
        IOByteCount gSeg = 0;
        const uint64_t pa = static_cast<uint64_t>(buf->getPhysicalSegment(0, &gSeg));
        uint8_t *va = static_cast<uint8_t *>(buf->getBytesNoCopy());
        if (!va || pa == 0 || gSeg < gotSize) {
            buf->complete();
            buf->release();
            freeAllChunks();
            IOFree(vm, sizeof(*vm));
            return kIOReturnNoMemory;
        }
        memset(va, 0, static_cast<size_t>(gotSize));
        UkeGunyahChunk &c = vm->chunks[vm->chunkCount++];
        c.buf = buf;
        c.phys = pa;
        c.va = va;
        c.size = gotSize;
        c.guestOff = allocated;
        c.prepared = true;
        c.scmAssigned = false;
        c.fromPool = false;
        allocated += gotSize;
    }
    if (allocated < ramSize) {
        freeAllChunks();
        IOFree(vm, sizeof(*vm));
        return kIOReturnNoMemory;
    }

    // Allocate physically contiguous MEM_SHARE buffer (kernel+user shared for IOConnectMapMemory64)
    vm->shmBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kOpts | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
        static_cast<mach_vm_size_t>(shmSize), 0x0000000FFFFFF000ULL);
    if (!vm->shmBuf || vm->shmBuf->prepare() != kIOReturnSuccess) {
        if (vm->shmBuf) vm->shmBuf->release();
        freeAllChunks();
        IOFree(vm, sizeof(*vm));
        return kIOReturnNoMemory;
    }
    vm->shmPrepared = true;
    IOByteCount sSeg = 0;
    vm->shmPhys = static_cast<uint64_t>(vm->shmBuf->getPhysicalSegment(0, &sSeg));
    vm->shmVa   = static_cast<uint8_t *>(vm->shmBuf->getBytesNoCopy());
    if (!vm->shmVa || vm->shmPhys == 0 || sSeg < shmSize) {
        vm->shmBuf->complete();
        vm->shmBuf->release();
        freeAllChunks();
        IOFree(vm, sizeof(*vm));
        return kIOReturnNoMemory;
    }
    memset(vm->shmVa, 0, static_cast<size_t>(shmSize));

    // VM_ALLOCATE via RM
    IOLockLock(gEnv.lock);
    struct __attribute__((packed)) {
        uint16_t vmid;
        uint16_t reserved;
    } allocReq = {0, 0};
    size_t alen = 0; int64_t se = 0, re = 0; unsigned nf = 0;
    int rcAlloc = rmRpcCallLocked(kRmMsgVmAllocate, &allocReq, sizeof(allocReq),
                                  &alen, &se, &re, &nf);
    int32_t rmErr = -999;
    uint16_t newVmid = 0;
    if (rcAlloc == 0 && alen >= sizeof(RmRpcHdr) + 6) {
        memcpy(&rmErr, gRxBuf + sizeof(RmRpcHdr), 4);
        memcpy(&newVmid, gRxBuf + sizeof(RmRpcHdr) + 4, 2);
    }
    IOLockUnlock(gEnv.lock);

    if (rcAlloc != 0 || rmErr != 0 || newVmid == 0) {
        vm->shmBuf->complete();
        vm->shmBuf->release();
        freeAllChunks();
        IOFree(vm, sizeof(*vm));
        return kIOReturnNoResources;
    }

    vm->vmid = newVmid;
    vm->guestScm = scmMappedVmid(newVmid);

    *vmOut = vm;
    out4[0] = vm->vmid;
    out4[1] = vm->ramSize;
    out4[2] = vm->shmIpa;
    out4[3] = vm->shmSize;
    return kIOReturnSuccess;
}

IOReturn uke_gunyah_vm_load(UkeGunyahVm *vm, uint64_t guestOffset, uint64_t userAddr, uint64_t length) {
    if (!vm || vm->chunkCount == 0) return kIOReturnBadArgument;
    if (vm->mainLent || vm->started) return kIOReturnBusy;
    if (length == 0) return kIOReturnSuccess;
    if (guestOffset > vm->ramSize || length > vm->ramSize - guestOffset) return kIOReturnBadArgument;

    uint64_t done = 0;
    for (unsigned i = 0; i < vm->chunkCount && done < length; ++i) {
        const UkeGunyahChunk &c = vm->chunks[i];
        const uint64_t curOff = guestOffset + done;
        if (curOff >= c.guestOff + c.size) continue;
        if (curOff < c.guestOff) break;
        const uint64_t inChunkOff = curOff - c.guestOff;
        uint64_t toCopy = length - done;
        if (toCopy > c.size - inChunkOff) toCopy = c.size - inChunkOff;
        if (copyin(static_cast<user_addr_t>(userAddr + done), c.va + inChunkOff,
                   static_cast<size_t>(toCopy)) != 0) {
            return kIOReturnVMError;
        }
        cleanInvalidateRange(c.va + inChunkOff, static_cast<size_t>(toCopy));
        done += toCopy;
    }
    return (done == length) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn uke_gunyah_vm_start(UkeGunyahVm *vm, uint64_t dtbOffset, uint64_t dtbSize, uint64_t entryOffset,
                             uint64_t out4[4]) {
    if (!vm || !out4 || !gEnv.ready || !gEnv.lock || vm->chunkCount == 0) return kIOReturnBadArgument;
    if (vm->started || vm->mainLent) return kIOReturnBusy;
    out4[0] = 0; out4[1] = 0; out4[2] = 0; out4[3] = vm->shmIpa;

    // 1. Place or validate DTB
    if (dtbOffset == 0 && dtbSize == 0) {
        // Auto-build minimal Guest FDT at offset 0x100000
        dtbOffset = (vm->ramSize >= 0x200000ULL) ? 0x100000ULL : 0x80000ULL;
        uint8_t *dtbVa = guestVaForRange(vm, dtbOffset, 0x10000u);
        if (!dtbVa) {
            out4[1] = (static_cast<uint64_t>(kUkeGunyahStageFdt) << 16) | 4u;
            return kIOReturnInternalError;
        }
        size_t built = buildMinimalGuestFdt(dtbVa, 0x10000u,
                                            vm->ipaBase, vm->ramSize,
                                            UKE_GUNYAH_SHM_LABEL, vm->shmIpa, vm->shmSize,
                                            entryOffset);
        if (built == 0) {
            out4[1] = (static_cast<uint64_t>(kUkeGunyahStageFdt) << 16) | 1u;
            return kIOReturnInternalError;
        }
        dtbSize = built;
    } else {
        if ((dtbOffset & 0xfffULL) != 0 || dtbOffset >= vm->ramSize ||
            dtbSize == 0 || dtbSize > vm->ramSize - dtbOffset) {
            out4[1] = (static_cast<uint64_t>(kUkeGunyahStageFdt) << 16) | 2u;
            return kIOReturnBadArgument;
        }
    }
    const uint64_t alignedDtb = (dtbSize + 0xfffULL) & ~0xfffULL;
    const uint64_t dtbRegionSize = (alignedDtb < 0x10000ULL) ? 0x10000ULL : alignedDtb;
    if (dtbOffset + dtbRegionSize > vm->ramSize) {
        out4[1] = (static_cast<uint64_t>(kUkeGunyahStageFdt) << 16) | 3u;
        return kIOReturnBadArgument;
    }

    for (unsigned i = 0; i < vm->chunkCount; ++i) {
        cleanInvalidateRange(vm->chunks[i].va, static_cast<size_t>(vm->chunks[i].size));
    }
    cleanInvalidateRange(vm->shmVa, static_cast<size_t>(vm->shmSize));

    IOLockLock(gEnv.lock);

    // 2. SCM assign each main RAM chunk (HLOS -> 0x3A, RWX=7) + scatter-gather MEM_LEND
    for (unsigned i = 0; i < vm->chunkCount; ++i) {
        UkeGunyahChunk &c = vm->chunks[i];
        Sm7675ScmResult asMain = doScmAssignLocked(c.phys, c.size, vm->selfScm, vm->guestScm, 7u);
        if (asMain.x0 != 0 || asMain.x1 != 0) {
            out4[1] = (static_cast<uint64_t>(kUkeGunyahStageScmMain) << 16) |
                      (static_cast<uint64_t>(asMain.x1 ? asMain.x1 : asMain.x0) & 0xffffu);
            IOLockUnlock(gEnv.lock);
            return kIOReturnNotPrivileged;
        }
        c.scmAssigned = true;
    }

    int32_t rmErr = 0;
    int rc = rmMemLendMultiLocked(vm->vmid, 7u, vm->chunks, vm->chunkCount,
                                  &rmErr, &vm->mainMemHandle);
    if (rc != 0 || rmErr != 0) {
        out4[1] = (static_cast<uint64_t>(kUkeGunyahStageMemLend) << 16) |
                  (static_cast<uint64_t>(rc ? rc : rmErr) & 0xffffu);
        IOLockUnlock(gEnv.lock);
        return kIOReturnError;
    }
    vm->mainLent = true;

    // 3. SCM assign shm (HLOS -> {0x3A, HLOS}, RWX=7) + MEM_SHARE
    const uint32_t shmSrc[1] = {vm->selfScm};
    const uint32_t shmDst[2] = {vm->guestScm, vm->selfScm};
    const uint32_t shmPerm[2] = {7u, 7u};
    Sm7675ScmResult asShm = doScmAssignMultiLocked(vm->shmPhys, vm->shmSize,
                                                   shmSrc, 1u, shmDst, shmPerm, 2u);
    if (asShm.x0 != 0 || asShm.x1 != 0) {
        out4[1] = (static_cast<uint64_t>(kUkeGunyahStageScmShm) << 16) |
                  (static_cast<uint64_t>(asShm.x1 ? asShm.x1 : asShm.x0) & 0xffffu);
        IOLockUnlock(gEnv.lock);
        return kIOReturnNotPrivileged;
    }
    vm->shmScmAssigned = true;

    rc = rmMemShareLocked(vm->vmid, static_cast<uint16_t>(vm->selfVmid), 7u,
                          UKE_GUNYAH_SHM_LABEL, vm->shmPhys, vm->shmSize,
                          &rmErr, &vm->shmMemHandle);
    if (rc != 0 || rmErr != 0) {
        out4[1] = (static_cast<uint64_t>(kUkeGunyahStageMemShare) << 16) |
                  (static_cast<uint64_t>(rc ? rc : rmErr) & 0xffffu);
        IOLockUnlock(gEnv.lock);
        return kIOReturnError;
    }
    vm->shmShared = true;

    // 4. VM_CONFIG_IMAGE(auth=0, image_offset=0, image_size=0, dtb_offset, dtb_region_size)
    struct __attribute__((packed)) {
        uint16_t vmid;
        uint16_t auth_mechanism;
        uint32_t mem_handle;
        uint64_t image_offset;
        uint64_t image_size;
        uint64_t dtb_offset;
        uint64_t dtb_size;
    } cfgReq = {vm->vmid, 0, vm->mainMemHandle, 0ULL, 0ULL, dtbOffset, dtbRegionSize};
    size_t cl = 0; int64_t cs = 0, cr = 0; unsigned cn = 0;
    rc = rmRpcCallLocked(kRmMsgVmConfigImage, &cfgReq, sizeof(cfgReq), &cl, &cs, &cr, &cn);
    rmErr = -999;
    if (rc == 0 && cl >= sizeof(RmRpcHdr) + 4) memcpy(&rmErr, gRxBuf + sizeof(RmRpcHdr), 4);
    if (rc != 0 || rmErr != 0) {
        out4[1] = (static_cast<uint64_t>(kUkeGunyahStageConfigImg) << 16) |
                  (static_cast<uint64_t>(rc ? rc : rmErr) & 0xffffu);
        IOLockUnlock(gEnv.lock);
        return kIOReturnError;
    }
    vm->configured = true;

    // 5. VM_INIT
    rc = rmVmSimpleLocked(kRmMsgVmInit, vm->vmid, &rmErr);
    if (rc != 0 || rmErr != 0) {
        out4[1] = (static_cast<uint64_t>(kUkeGunyahStageVmInit) << 16) |
                  (static_cast<uint64_t>(rc ? rc : rmErr) & 0xffffu);
        IOLockUnlock(gEnv.lock);
        return kIOReturnError;
    }
    vm->initialized = true;

    // 6. VM_GET_HYP_RESOURCES -> extract all VCPU cap_ids (type == 4) & Doorbell TX cap_ids (type == 0)
    struct __attribute__((packed)) {
        uint16_t vmid;
        uint16_t reserved;
    } gresReq = {vm->vmid, 0};
    size_t gl = 0; int64_t gs = 0, gr = 0; unsigned gn = 0;
    rc = rmRpcCallLocked(kRmMsgVmGetHypRes, &gresReq, sizeof(gresReq), &gl, &gs, &gr, &gn);
    rmErr = -999;
    uint32_t gResN = 0;
    vm->vcpuCount = 0;
    vm->doorbellTxCount = 0;
    if (rc == 0 && gl >= sizeof(RmRpcHdr) + 8) {
        memcpy(&rmErr, gRxBuf + sizeof(RmRpcHdr), 4);
        memcpy(&gResN, gRxBuf + sizeof(RmRpcHdr) + 4, 4);
        if (rmErr == 0 && gl > sizeof(RmRpcHdr) + 8) {
            const uint8_t *p = gRxBuf + sizeof(RmRpcHdr) + 8;
            const size_t plen = gl - (sizeof(RmRpcHdr) + 8);
            for (uint32_t ei = 0; ei < gResN && (ei + 1) * 44u <= plen; ++ei) {
                const uint8_t *ent = p + ei * 44u;
                const uint8_t rtype = ent[0];
                uint32_t rlabel = 0;
                uint64_t rcap = 0;
                memcpy(&rlabel, ent + 8u, 4u);
                memcpy(&rcap, ent + 12u, 8u);
                if (rtype == 4u && rcap != 0 && vm->vcpuCount < UKE_GUNYAH_MAX_VCPUS) {
                    vm->vcpuCaps[vm->vcpuCount++] = rcap;
                } else if (rtype == 0u && rcap != 0 && vm->doorbellTxCount < UKE_GUNYAH_MAX_DOORBELLS) {
                    vm->doorbellTxLabels[vm->doorbellTxCount] = rlabel;
                    vm->doorbellTxCaps[vm->doorbellTxCount] = rcap;
                    ++vm->doorbellTxCount;
                }
            }
        }
    }
    const uint64_t vcpuCap = (vm->vcpuCount > 0) ? vm->vcpuCaps[0] : 0ULL;
    if (rc != 0 || rmErr != 0 || vcpuCap == 0) {
        out4[1] = (static_cast<uint64_t>(kUkeGunyahStageGetHypRes) << 16) |
                  (static_cast<uint64_t>(rc ? rc : rmErr) & 0xffffu);
        IOLockUnlock(gEnv.lock);
        return kIOReturnError;
    }
    vm->vcpuCapId = vcpuCap;

    // 7. VM_START
    rc = rmVmSimpleLocked(kRmMsgVmStart, vm->vmid, &rmErr);
    if (rc != 0 || rmErr != 0) {
        out4[1] = (static_cast<uint64_t>(kUkeGunyahStageVmStart) << 16) |
                  (static_cast<uint64_t>(rc ? rc : rmErr) & 0xffffu);
        IOLockUnlock(gEnv.lock);
        return kIOReturnError;
    }
    vm->started = true;
    IOLockUnlock(gEnv.lock);

    out4[0] = vm->vcpuCapId;
    out4[1] = 0;
    out4[2] = vm->ipaBase + dtbOffset;
    out4[3] = vm->shmIpa;
    return kIOReturnSuccess;
}

IOReturn uke_gunyah_vm_vcpu_run_ex(UkeGunyahVm *vm, uint32_t vcpuIdx,
                                   uint64_t in3[3], uint64_t out5[5]) {
    if (!vm || !out5 || !vm->started) return kIOReturnNotReady;
    if (vcpuIdx >= vm->vcpuCount || vm->vcpuCaps[vcpuIdx] == 0) return kIOReturnBadArgument;
    const uint64_t cap = vm->vcpuCaps[vcpuIdx];
    const uint64_t d0 = in3 ? in3[0] : 0ULL;
    const uint64_t d1 = in3 ? in3[1] : 0ULL;
    const uint64_t d2 = in3 ? in3[2] : 0ULL;
    const SmcccRes vr = callHyp(gEnv.useSmc, kGhVcpuRun, cap, d0, d1, d2);
    if (vcpuIdx == 0) __atomic_store_n(&vm->lastVcpuState, vr.a1, __ATOMIC_RELAXED);
    out5[0] = vr.a0;
    out5[1] = vr.a1;
    out5[2] = vr.a2;
    out5[3] = vr.a3;
    out5[4] = vr.a4;
    return kIOReturnSuccess;
}

IOReturn uke_gunyah_vm_vcpu_run(UkeGunyahVm *vm, uint64_t in3[3], uint64_t out5[5]) {
    return uke_gunyah_vm_vcpu_run_ex(vm, 0u, in3, out5);
}

IOReturn uke_gunyah_vm_get_resources(UkeGunyahVm *vm, uint64_t out4[4]) {
    if (!vm || !out4 || !vm->started) return kIOReturnNotReady;
    out4[0] = vm->vcpuCount;
    out4[1] = vm->doorbellTxCount;
    out4[2] = 0x2ULL; // ABI v2 flags (bit1 = MEM_APPEND + Doorbell + Multi-vCPU)
    out4[3] = UKE_GUNYAH_MAX_SHM_SIZE;
    return kIOReturnSuccess;
}

IOReturn uke_gunyah_vm_doorbell_ring(UkeGunyahVm *vm, uint64_t key, uint64_t mask,
                                     uint64_t *hypErrOut) {
    if (!vm || !vm->started) return kIOReturnNotReady;
    uint64_t cap = 0;
    if (key & UKE_GUNYAH_BELL_BY_LABEL_BIT) {
        const uint32_t wantLabel = static_cast<uint32_t>(key & 0xffffffffULL);
        for (uint32_t i = 0; i < vm->doorbellTxCount; ++i) {
            if (vm->doorbellTxLabels[i] == wantLabel) {
                cap = vm->doorbellTxCaps[i];
                break;
            }
        }
    } else if (key < vm->doorbellTxCount) {
        cap = vm->doorbellTxCaps[key];
    }
    if (cap == 0) return kIOReturnNotFound;
    const SmcccRes res = callHyp(gEnv.useSmc, kGhDoorbellSend, cap, mask ? mask : 1ULL, 0ULL, 0ULL);
    if (hypErrOut) *hypErrOut = res.a0;
    return kIOReturnSuccess;
}

IOReturn uke_gunyah_pool_control(uint64_t targetMb, uint64_t out3[3]) {
    if (!gEnv.ready || !gEnv.lock) return kIOReturnNotReady;
    IOLockLock(gEnv.lock);
    if (targetMb == UKE_GUNYAH_POOL_QUERY) {
        if (out3) {
            out3[0] = gEnv.poolBytes;
            out3[1] = gEnv.poolCount;
            out3[2] = gEnv.poolInUse ? 1ULL : 0ULL;
        }
        IOLockUnlock(gEnv.lock);
        return kIOReturnSuccess;
    }
    if (gEnv.poolInUse) {
        if (out3) {
            out3[0] = gEnv.poolBytes;
            out3[1] = gEnv.poolCount;
            out3[2] = 1ULL;
        }
        IOLockUnlock(gEnv.lock);
        return kIOReturnBusy;
    }
    // Mark pool busy while resizing outside gEnv.lock so IOBufferMemoryDescriptor may sleep safely.
    gEnv.poolInUse = true;
    IOLockUnlock(gEnv.lock);

    if (targetMb > 512ULL) targetMb = 512ULL;
    const uint64_t targetBytes = targetMb * 1024ULL * 1024ULL;

    // Shrink or completely reclaim pool back to macOS
    while (gEnv.poolCount > 0 && (targetBytes == 0 || gEnv.poolBytes > targetBytes)) {
        UkeGunyahChunk &pc = gEnv.pool[--gEnv.poolCount];
        if (pc.buf) {
            if (pc.prepared) pc.buf->complete();
            pc.buf->release();
            pc.buf = nullptr;
        }
        gEnv.poolBytes = (gEnv.poolBytes >= pc.size) ? (gEnv.poolBytes - pc.size) : 0;
        memset(&pc, 0, sizeof(pc));
    }

    // Grow pool on demand using decreasing contiguous chunk sizes down to 128 KiB
    if (targetBytes > gEnv.poolBytes) {
        const IOOptionBits kPoolOpts =
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
            static_cast<IOOptionBits>(kIODirectionInOut);
        static constexpr uint64_t kGrowSizes[10] = {
            64ULL * 1024 * 1024, 32ULL * 1024 * 1024, 16ULL * 1024 * 1024,
             8ULL * 1024 * 1024,  4ULL * 1024 * 1024,  2ULL * 1024 * 1024,
             1ULL * 1024 * 1024, 512ULL * 1024,       256ULL * 1024,
            128ULL * 1024
        };
        while (gEnv.poolBytes < targetBytes && gEnv.poolCount < kMaxPoolChunks) {
            const uint64_t rem = targetBytes - gEnv.poolBytes;
            IOBufferMemoryDescriptor *pbuf = nullptr;
            uint64_t got = 0;
            for (unsigned ci = 0; ci < 10u; ++ci) {
                const uint64_t sz = kGrowSizes[ci];
                if (sz > rem) continue;
                if (sz >= 2ULL * 1024 * 1024) {
                    pbuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                        kernel_task, kPoolOpts, static_cast<mach_vm_size_t>(sz), 0x0000000FFFE00000ULL);
                }
                if (!pbuf) {
                    pbuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                        kernel_task, kPoolOpts, static_cast<mach_vm_size_t>(sz), 0x0000000FFFFFF000ULL);
                }
                if (pbuf) { got = sz; break; }
            }
            if (!pbuf) break;
            if (pbuf->prepare() != kIOReturnSuccess) { pbuf->release(); break; }
            IOByteCount seg = 0;
            const uint64_t pa = static_cast<uint64_t>(pbuf->getPhysicalSegment(0, &seg));
            uint8_t *va = static_cast<uint8_t *>(pbuf->getBytesNoCopy());
            if (!va || pa == 0 || seg < got) { pbuf->complete(); pbuf->release(); break; }
            UkeGunyahChunk &pc = gEnv.pool[gEnv.poolCount++];
            pc.buf = pbuf;
            pc.phys = pa;
            pc.va = va;
            pc.size = got;
            pc.guestOff = gEnv.poolBytes;
            pc.prepared = true;
            pc.scmAssigned = false;
            pc.fromPool = true;
            gEnv.poolBytes += got;
        }
    }

    IOLockLock(gEnv.lock);
    gEnv.poolInUse = false;
    if (out3) {
        out3[0] = gEnv.poolBytes;
        out3[1] = gEnv.poolCount;
        out3[2] = 0ULL;
    }
    IOLockUnlock(gEnv.lock);
    return kIOReturnSuccess;
}

IOReturn uke_gunyah_vm_destroy(UkeGunyahVm *vm, uint64_t out2[2]) {
    if (!vm) return kIOReturnSuccess;
    uint64_t mask = 0;
    int32_t lastErr = 0;
    if (gEnv.lock) {
        IOLockLock(gEnv.lock);
        teardownVmLocked(vm, &mask, &lastErr);
        IOLockUnlock(gEnv.lock);
    }
    IOFree(vm, sizeof(*vm));
    if (out2) {
        out2[0] = mask;
        out2[1] = static_cast<uint64_t>(static_cast<int64_t>(lastErr));
    }
    return kIOReturnSuccess;
}

IOBufferMemoryDescriptor *uke_gunyah_vm_retain_shm(UkeGunyahVm *vm) {
    if (!vm || !vm->shmBuf) return nullptr;
    vm->shmBuf->retain();
    return vm->shmBuf;
}

} // extern "C"

namespace {

void runBootSelfTest() {
    UkeGunyahVm *vm = nullptr;
    uint64_t cOut[4] = {0};
    IOReturn kr = uke_gunyah_vm_create(UKE_GUNYAH_DEFAULT_RAM_SIZE, UKE_GUNYAH_DEFAULT_SHM_SIZE,
                                       UKE_GUNYAH_DEFAULT_IPA_BASE, &vm, cOut);
    if (kr != kIOReturnSuccess || !vm) {
        publishProp("UkeGunyahSelfTest", "create_failed");
        return;
    }

    // 8-byte aligned bare-metal ARM64 stub: writes magic + x0 to shm (0x80200000), PSCI SYSTEM_OFF
    const uint32_t stub[18] = {
        0x10010001u, 0x580001e2u, 0xf9000022u, 0xf9000420u,
        0xd50b7e21u, 0xd5033f9fu, 0xd2b00403u, 0xf9000062u,
        0xf9000460u, 0xd50b7e23u, 0xd5033f9fu, 0x52800100u,
        0x72b08000u, 0xd4000002u, 0x14000000u, 0xd503201fu,
        0x1337c0deu, 0xcafebabeu
    };
    memcpy(vm->chunks[0].va, stub, sizeof(stub));

    uint64_t sOut[4] = {0};
    IOReturn skr = uke_gunyah_vm_start(vm, 0, 0, 0, sOut);
    unsigned iters = 0;
    uint64_t rOut[5] = {0};
    if (skr == kIOReturnSuccess) {
        uint64_t z3[3] = {0, 0, 0};
        for (iters = 1; iters <= 16u; ++iters) {
            if (uke_gunyah_vm_vcpu_run(vm, z3, rOut) != kIOReturnSuccess) break;
            if (rOut[0] != 0 || rOut[1] != 0) break;
        }
    }

    uint64_t shmMagic = 0, shmX0 = 0;
    if (vm->shmVa) {
        cleanInvalidateRange(vm->shmVa, 64u);
        memcpy(&shmMagic, vm->shmVa, 8u);
        memcpy(&shmX0, vm->shmVa + 8u, 8u);
    }

    uint64_t dOut[2] = {0};
    (void)uke_gunyah_vm_destroy(vm, dOut);

    char buf[256];
    snprintf(buf, sizeof(buf),
             "vmid=%llu start=0x%x/0x%llx cap=0x%llx iters=%u err=%llu st=%llu | shm=0x%llx/0x%llx | td=0x%llx/%lld",
             (unsigned long long)cOut[0], (unsigned)skr, (unsigned long long)sOut[1],
             (unsigned long long)sOut[0], iters, (unsigned long long)rOut[0],
             (unsigned long long)rOut[1], (unsigned long long)shmMagic,
             (unsigned long long)shmX0, (unsigned long long)dOut[0], (long long)dOut[1]);
    publishProp("UkeGunyahSelfTest", buf);
}

void probeThread(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    IOSleep(3000);

    (void)callHvc(kSmcccVendorHypUid);
    SmcccRes idHvc = callHvc(kGhHypIdentify);
    bool useSmc = false;
    SmcccRes idUse = idHvc;
    if (idHvc.a0 == ~0ULL || idHvc.a0 == 0) {
        SmcccRes idSmc = callSmc(kGhHypIdentify);
        if (idSmc.a0 != ~0ULL && idSmc.a0 != 0) {
            useSmc = true;
            idUse = idSmc;
        }
    }

    uint64_t txCap = 0, rxCap = 0, fdtPhys = 0;
    const char *capSrc = "fallback";
    const bool liveCapOk = loadLiveRmCaps(&txCap, &rxCap, &fdtPhys, &capSrc);

    gEnv.lock = IOLockAlloc();
    gEnv.useSmc = useSmc;
    gEnv.liveCapOk = liveCapOk;
    gEnv.txCap = txCap;
    gEnv.rxCap = rxCap;
    gEnv.apiInfo = idUse.a0;
    gEnv.flags0 = idUse.a1;

    // Allocate persistent host-page-aligned SCM scratch buffer for HYP_ASSIGN calls
    const mach_vm_size_t scmBytes = (page_size >= 4096u) ? static_cast<mach_vm_size_t>(page_size) : 4096u;
    const IOOptionBits kScmOpts =
        static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
        static_cast<IOOptionBits>(kIODirectionInOut);
    gEnv.scmBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kScmOpts, scmBytes, ~(static_cast<mach_vm_address_t>(scmBytes) - 1ULL) & 0x0000000FFFFFFFFFULL);
    if (gEnv.scmBuf && gEnv.scmBuf->prepare() == kIOReturnSuccess) {
        IOByteCount sb = 0;
        gEnv.scmPhys = static_cast<uint64_t>(gEnv.scmBuf->getPhysicalSegment(0, &sb));
        gEnv.scmVa   = static_cast<uint8_t *>(gEnv.scmBuf->getBytesNoCopy());
    }

    // Query HLOS self VMID via VM_GET_VMID(0x56000024)
    size_t rlenVmid = 0; int64_t sV = 0, rV = 0; unsigned nV = 0;
    int rcVmid = rmRpcCallLocked(kRmMsgVmGetVmid, nullptr, 0, &rlenVmid, &sV, &rV, &nV);
    uint32_t hostVmid = kHlosVmid;
    if (rcVmid == 0 && rlenVmid >= sizeof(RmRpcHdr) + 8) {
        int32_t e = -1; uint32_t v = 0;
        memcpy(&e, gRxBuf + sizeof(RmRpcHdr), 4);
        memcpy(&v, gRxBuf + sizeof(RmRpcHdr) + 4, 4);
        if (e == 0 && (v & 0xffffu) != 0) hostVmid = v & 0xffffu;
    }
    gEnv.hostVmid = hostVmid;
    gEnv.ready = (gEnv.lock != nullptr && gEnv.scmVa != nullptr && liveCapOk && idUse.a0 != 0);

    // Pre-reserve contiguous physical RAM pool at early boot (default 64 MiB; boot-arg gunyah-pool-mb=0..512).
    unsigned poolMb = 64u;
    PE_parse_boot_argn("gunyah-pool-mb", &poolMb, sizeof(poolMb));
    if (poolMb > 512u) poolMb = 512u;
    if (gEnv.ready && poolMb >= 2u) {
        const uint64_t targetBytes = static_cast<uint64_t>(poolMb) * 1024ULL * 1024ULL;
        const uint64_t candSizes[6] = {
            64ULL * 1024 * 1024, 32ULL * 1024 * 1024, 16ULL * 1024 * 1024,
             8ULL * 1024 * 1024,  4ULL * 1024 * 1024,  2ULL * 1024 * 1024
        };
        while (gEnv.poolBytes < targetBytes && gEnv.poolCount < kMaxPoolChunks) {
            const uint64_t rem = targetBytes - gEnv.poolBytes;
            IOBufferMemoryDescriptor *pbuf = nullptr;
            uint64_t got = 0;
            for (unsigned ci = 0; ci < 6u; ++ci) {
                const uint64_t sz = candSizes[ci];
                if (sz > rem) continue;
                pbuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                    kernel_task, kScmOpts, static_cast<mach_vm_size_t>(sz), 0x0000000FFFE00000ULL);
                if (!pbuf) {
                    pbuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                        kernel_task, kScmOpts, static_cast<mach_vm_size_t>(sz), 0x0000000FFFFFF000ULL);
                }
                if (pbuf) { got = sz; break; }
            }
            if (!pbuf) break;
            if (pbuf->prepare() != kIOReturnSuccess) { pbuf->release(); break; }
            IOByteCount seg = 0;
            const uint64_t pa = static_cast<uint64_t>(pbuf->getPhysicalSegment(0, &seg));
            uint8_t *va = static_cast<uint8_t *>(pbuf->getBytesNoCopy());
            if (!va || pa == 0 || seg < got) { pbuf->complete(); pbuf->release(); break; }
            UkeGunyahChunk &pc = gEnv.pool[gEnv.poolCount++];
            pc.buf = pbuf;
            pc.phys = pa;
            pc.va = va;
            pc.size = got;
            pc.guestOff = gEnv.poolBytes;
            pc.prepared = true;
            pc.scmAssigned = false;
            pc.fromPool = true;
            gEnv.poolBytes += got;
        }
    }

    char diag[360];
    snprintf(diag, sizeof(diag),
             "mode=%u ready=%u conduit=%s cap_src=%s(%u) fdt=0x%llx tx=0x%llx rx=0x%llx vmid=%u pool=%lluM(%uc) api=0x%llx flg0=0x%llx",
             mode, gEnv.ready ? 1u : 0u, useSmc ? "smc" : "hvc", capSrc, liveCapOk ? 1u : 0u,
             (unsigned long long)fdtPhys, (unsigned long long)txCap, (unsigned long long)rxCap,
             hostVmid, (unsigned long long)(gEnv.poolBytes >> 20), gEnv.poolCount,
             (unsigned long long)idUse.a0, (unsigned long long)idUse.a1);
    publishProp("UkeGunyahDiag", diag);

    if (gEnv.ready && mode == 1) {
        runBootSelfTest();
    }
    if (gEnv.ready && uke_gunyah_service_publish) {
        uke_gunyah_service_publish();
    }

    thread_terminate(current_thread());
}

} // namespace

extern "C" void uke_gunyah_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("gunyah-probe", &mode, sizeof(mode)) || mode == 0 ||
        __atomic_exchange_n(&gStarted, true, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t thread = nullptr;
    const kern_return_t kr = kernel_thread_start(
        probeThread, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)), &thread);
    if (kr == KERN_SUCCESS) thread_deallocate(thread);
    else IOLog("UKE GUNYAH: probe thread start failed rc=0x%x\n", kr);
}
