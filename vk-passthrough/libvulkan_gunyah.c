// SPDX-License-Identifier: BSD-2-Clause-Patent
// libvulkan_gunyah.so — Linux Guest Khronos Vulkan ICD for UniXNU-Gunyah.
// Connects via AF_VSOCK (CID 2, port 5560) or AF_UNIX (GUNYAH_VK_SOCK) to
// macOS host gunyah-vkd -> TurnipDarwinWSI (native Adreno 732 Vulkan 1.4.354).
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>

#include "gunyah_vk_proto.h"

#define ICD_LOADER_MAGIC 0x01CDC0DEu
#define AF_VSOCK_LINUX   40u
#define VMADDR_CID_HOST  2u

struct gvk_sockaddr_vm {
    uint16_t svm_family;
    uint16_t svm_reserved1;
    uint32_t svm_port;
    uint32_t svm_cid;
    uint8_t  svm_flags;
    uint8_t  svm_zero[3];
};

// ---------------------------------------------------------------------------
// Dispatchable & non-dispatchable Guest wrapper structs
// ---------------------------------------------------------------------------
typedef struct gvk_inst_s {
    uintptr_t       loader_magic; /* MUST be first for Khronos vulkan-loader */
    int             fd;
    pthread_mutex_t lock;
    uint64_t        host_inst;
    struct gvk_phys_s *phys;
} gvk_inst_t;

typedef struct gvk_phys_s {
    uintptr_t   loader_magic;
    gvk_inst_t *inst;
    uint64_t    host_phys;
} gvk_phys_t;

typedef struct gvk_dev_s {
    uintptr_t       loader_magic;
    gvk_inst_t     *inst;
    uint64_t        host_dev;
    struct gvk_queue_s *queue0;
} gvk_dev_t;

typedef struct gvk_queue_s {
    uintptr_t  loader_magic;
    gvk_dev_t *dev;
    uint64_t   host_queue;
} gvk_queue_t;

typedef struct gvk_mem_s {
    gvk_dev_t *dev;
    uint64_t   host_mem;
    uint64_t   size;
    uint8_t   *shadow;
    uint64_t   map_off;
    uint64_t   map_size;
    int        mapped;
} gvk_mem_t;

typedef struct gvk_cmdpool_s {
    gvk_dev_t *dev;
    uint32_t   queue_family;
} gvk_cmdpool_t;

typedef struct gvk_cmdbuf_s {
    uintptr_t  loader_magic;
    gvk_dev_t *dev;
    uint8_t   *stream;
    size_t     stream_len;
    size_t     stream_cap;
    uint32_t   cmd_count;
} gvk_cmdbuf_t;

typedef struct gvk_fence_s {
    int signaled;
} gvk_fence_t;

// ---------------------------------------------------------------------------
// Transport: AF_VSOCK (CID 2, port 5560) with GUNYAH_VK_SOCK AF_UNIX fallback
// ---------------------------------------------------------------------------
static int gvk_connect_host(void) {
    const char *unix_sock = getenv("GUNYAH_VK_SOCK");
    if (unix_sock && unix_sock[0]) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        strncpy(sa.sun_path, unix_sock, sizeof(sa.sun_path) - 1);
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
            close(fd);
            return -1;
        }
        return fd;
    }

    int fd = socket(AF_VSOCK_LINUX, SOCK_STREAM, 0);
    if (fd < 0) {
        if (getenv("GUNYAH_VK_DEBUG"))
            fprintf(stderr, "[libvulkan_gunyah] socket(AF_VSOCK) failed: errno=%d (%s)\n", errno, strerror(errno));
        return -1;
    }
    struct gvk_sockaddr_vm sa;
    memset(&sa, 0, sizeof(sa));
    sa.svm_family = AF_VSOCK_LINUX;
    sa.svm_cid = VMADDR_CID_HOST;
    sa.svm_port = GVK_VSOCK_PORT;
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        if (getenv("GUNYAH_VK_DEBUG"))
            fprintf(stderr, "[libvulkan_gunyah] connect(AF_VSOCK, 2, %u) failed: errno=%d (%s)\n",
                    GVK_VSOCK_PORT, errno, strerror(errno));
        close(fd);
        return -1;
    }
    if (getenv("GUNYAH_VK_DEBUG"))
        fprintf(stderr, "[libvulkan_gunyah] connected AF_VSOCK fd=%d\n", fd);
    return fd;
}

static VkResult gvk_rpc_fd(int fd, uint32_t op,
                           const void *req, uint32_t req_len,
                           void *resp, uint32_t *resp_len_io) {
    gvk_msg_hdr_t hdr = {GVK_MAGIC, op, req_len, 0};
    if (gvk_write_full(fd, &hdr, sizeof(hdr)) != 0) return VK_ERROR_DEVICE_LOST;
    if (req_len > 0 && req && gvk_write_full(fd, req, req_len) != 0) return VK_ERROR_DEVICE_LOST;

    gvk_msg_hdr_t rhdr;
    if (gvk_read_full(fd, &rhdr, sizeof(rhdr)) != 0) return VK_ERROR_DEVICE_LOST;
    if (rhdr.magic != GVK_MAGIC || rhdr.payload_len > GVK_MAX_PAYLOAD) return VK_ERROR_DEVICE_LOST;

    uint32_t cap = resp_len_io ? *resp_len_io : 0;
    if (rhdr.payload_len > 0) {
        if (resp && rhdr.payload_len <= cap) {
            if (gvk_read_full(fd, resp, rhdr.payload_len) != 0) return VK_ERROR_DEVICE_LOST;
        } else {
            uint8_t *tmp = (uint8_t *)malloc(rhdr.payload_len);
            if (!tmp || gvk_read_full(fd, tmp, rhdr.payload_len) != 0) {
                free(tmp);
                return VK_ERROR_DEVICE_LOST;
            }
            if (resp && cap > 0) memcpy(resp, tmp, cap);
            free(tmp);
        }
    }
    if (resp_len_io) *resp_len_io = rhdr.payload_len;
    return (VkResult)rhdr.status;
}

static VkResult gvk_rpc(gvk_inst_t *inst, uint32_t op,
                        const void *req, uint32_t req_len,
                        void *resp, uint32_t *resp_len_io) {
    pthread_mutex_lock(&inst->lock);
    VkResult rc = gvk_rpc_fd(inst->fd, op, req, req_len, resp, resp_len_io);
    pthread_mutex_unlock(&inst->lock);
    return rc;
}

static int gvk_cmdbuf_append(gvk_cmdbuf_t *cb, const void *cmd, size_t sz) {
    if (cb->stream_len + sz > cb->stream_cap) {
        size_t ncap = cb->stream_cap ? cb->stream_cap * 2 : 4096;
        while (ncap < cb->stream_len + sz) ncap *= 2;
        uint8_t *nptr = (uint8_t *)realloc(cb->stream, ncap);
        if (!nptr) return -1;
        cb->stream = nptr;
        cb->stream_cap = ncap;
    }
    memcpy(cb->stream + cb->stream_len, cmd, sz);
    cb->stream_len += sz;
    cb->cmd_count++;
    return 0;
}

// ---------------------------------------------------------------------------
// Vulkan Global / Instance / PhysicalDevice entrypoints
// ---------------------------------------------------------------------------
static VKAPI_ATTR VkResult VKAPI_CALL gvk_EnumerateInstanceVersion(uint32_t *pApiVersion) {
    if (!pApiVersion) return VK_ERROR_INITIALIZATION_FAILED;
    int fd = gvk_connect_host();
    if (fd < 0) {
        *pApiVersion = VK_MAKE_API_VERSION(0, 1, 3, 296);
        return VK_SUCCESS;
    }
    uint32_t ver = 0, rlen = sizeof(ver);
    VkResult rc = gvk_rpc_fd(fd, GVK_OP_ENUM_INSTANCE_VERSION, NULL, 0, &ver, &rlen);
    close(fd);
    *pApiVersion = (rc == VK_SUCCESS && ver != 0) ? ver : VK_MAKE_API_VERSION(0, 1, 3, 296);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_EnumerateInstanceExtensionProperties(
    const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties) {
    (void)pLayerName;
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED;
    int fd = gvk_connect_host();
    if (fd < 0) { *pPropertyCount = 0; return VK_SUCCESS; }
    VkExtensionProperties buf[128];
    uint32_t rlen = sizeof(buf);
    VkResult rc = gvk_rpc_fd(fd, GVK_OP_ENUM_INSTANCE_EXTS, NULL, 0, buf, &rlen);
    close(fd);
    if (rc != VK_SUCCESS) { *pPropertyCount = 0; return VK_SUCCESS; }
    uint32_t cnt = rlen / (uint32_t)sizeof(VkExtensionProperties);
    if (!pProperties) { *pPropertyCount = cnt; return VK_SUCCESS; }
    uint32_t take = (*pPropertyCount < cnt) ? *pPropertyCount : cnt;
    memcpy(pProperties, buf, take * sizeof(VkExtensionProperties));
    *pPropertyCount = take;
    return (take < cnt) ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo, const VkAllocationCallbacks *pAllocator, VkInstance *pInstance) {
    (void)pAllocator;
    if (!pInstance) return VK_ERROR_INITIALIZATION_FAILED;
    int fd = gvk_connect_host();
    if (fd < 0) return VK_ERROR_INITIALIZATION_FAILED;

    gvk_inst_t *inst = (gvk_inst_t *)calloc(1, sizeof(*inst));
    if (!inst) { close(fd); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    inst->loader_magic = ICD_LOADER_MAGIC;
    inst->fd = fd;
    pthread_mutex_init(&inst->lock, NULL);

    uint32_t api_ver = (pCreateInfo && pCreateInfo->pApplicationInfo && pCreateInfo->pApplicationInfo->apiVersion)
        ? pCreateInfo->pApplicationInfo->apiVersion : VK_MAKE_API_VERSION(0, 1, 3, 0);
    gvk_handle_msg_t out = {0};
    uint32_t rlen = sizeof(out);
    VkResult rc = gvk_rpc(inst, GVK_OP_CREATE_INSTANCE, &api_ver, sizeof(api_ver), &out, &rlen);
    if (rc != VK_SUCCESS || !out.handle) {
        pthread_mutex_destroy(&inst->lock);
        close(fd);
        free(inst);
        return (rc != VK_SUCCESS) ? rc : VK_ERROR_INITIALIZATION_FAILED;
    }
    inst->host_inst = out.handle;
    *pInstance = (VkInstance)inst;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    if (!instance) return;
    gvk_inst_t *inst = (gvk_inst_t *)instance;
    (void)gvk_rpc(inst, GVK_OP_DESTROY_INSTANCE, NULL, 0, NULL, NULL);
    free(inst->phys);
    close(inst->fd);
    pthread_mutex_destroy(&inst->lock);
    free(inst);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_EnumeratePhysicalDevices(
    VkInstance instance, uint32_t *pPhysicalDeviceCount, VkPhysicalDevice *pPhysicalDevices) {
    gvk_inst_t *inst = (gvk_inst_t *)instance;
    if (!inst || !pPhysicalDeviceCount) return VK_ERROR_INITIALIZATION_FAILED;
    if (!inst->phys) {
        gvk_handle_msg_t out = {0};
        uint32_t rlen = sizeof(out);
        VkResult rc = gvk_rpc(inst, GVK_OP_ENUM_PHYSICAL_DEVICES, NULL, 0, &out, &rlen);
        if (rc != VK_SUCCESS || !out.handle) {
            *pPhysicalDeviceCount = 0;
            return (rc == VK_SUCCESS) ? VK_SUCCESS : rc;
        }
        inst->phys = (gvk_phys_t *)calloc(1, sizeof(*inst->phys));
        if (!inst->phys) return VK_ERROR_OUT_OF_HOST_MEMORY;
        inst->phys->loader_magic = ICD_LOADER_MAGIC;
        inst->phys->inst = inst;
        inst->phys->host_phys = out.handle;
    }
    if (!pPhysicalDevices) {
        *pPhysicalDeviceCount = 1;
        return VK_SUCCESS;
    }
    if (*pPhysicalDeviceCount == 0) return VK_INCOMPLETE;
    pPhysicalDevices[0] = (VkPhysicalDevice)inst->phys;
    *pPhysicalDeviceCount = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties *pProperties) {
    gvk_phys_t *p = (gvk_phys_t *)physicalDevice;
    if (!p || !pProperties) return;
    uint32_t rlen = sizeof(*pProperties);
    (void)gvk_rpc(p->inst, GVK_OP_GET_PHYS_PROPS, NULL, 0, pProperties, &rlen);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProperties) {
    if (!pProperties) return;
    gvk_GetPhysicalDeviceProperties(physicalDevice, &pProperties->properties);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceFeatures(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures *pFeatures) {
    gvk_phys_t *p = (gvk_phys_t *)physicalDevice;
    if (!p || !pFeatures) return;
    uint32_t rlen = sizeof(*pFeatures);
    (void)gvk_rpc(p->inst, GVK_OP_GET_PHYS_FEATURES, NULL, 0, pFeatures, &rlen);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceFeatures2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures2 *pFeatures) {
    if (!pFeatures) return;
    gvk_GetPhysicalDeviceFeatures(physicalDevice, &pFeatures->features);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties *pMemoryProperties) {
    gvk_phys_t *p = (gvk_phys_t *)physicalDevice;
    if (!p || !pMemoryProperties) return;
    uint32_t rlen = sizeof(*pMemoryProperties);
    (void)gvk_rpc(p->inst, GVK_OP_GET_PHYS_MEM_PROPS, NULL, 0, pMemoryProperties, &rlen);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties2 *pMemoryProperties) {
    if (!pMemoryProperties) return;
    gvk_GetPhysicalDeviceMemoryProperties(physicalDevice, &pMemoryProperties->memoryProperties);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice physicalDevice, uint32_t *pCount, VkQueueFamilyProperties *pProps) {
    gvk_phys_t *p = (gvk_phys_t *)physicalDevice;
    if (!p || !pCount) return;
    VkQueueFamilyProperties buf[16];
    uint32_t rlen = sizeof(buf);
    if (gvk_rpc(p->inst, GVK_OP_GET_PHYS_QUEUE_FAMILIES, NULL, 0, buf, &rlen) != VK_SUCCESS) {
        *pCount = 0;
        return;
    }
    uint32_t cnt = rlen / (uint32_t)sizeof(VkQueueFamilyProperties);
    if (!pProps) { *pCount = cnt; return; }
    uint32_t take = (*pCount < cnt) ? *pCount : cnt;
    memcpy(pProps, buf, take * sizeof(VkQueueFamilyProperties));
    *pCount = take;
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice physicalDevice, uint32_t *pCount, VkQueueFamilyProperties2 *pProps) {
    if (!pCount) return;
    VkQueueFamilyProperties buf[16];
    uint32_t cnt = 16;
    gvk_GetPhysicalDeviceQueueFamilyProperties(physicalDevice, &cnt, buf);
    if (!pProps) { *pCount = cnt; return; }
    uint32_t take = (*pCount < cnt) ? *pCount : cnt;
    for (uint32_t i = 0; i < take; ++i) {
        pProps[i].queueFamilyProperties = buf[i];
    }
    *pCount = take;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice, const char *pLayerName,
    uint32_t *pPropertyCount, VkExtensionProperties *pProperties) {
    (void)pLayerName;
    gvk_phys_t *p = (gvk_phys_t *)physicalDevice;
    if (!p || !pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED;
    VkExtensionProperties *buf = (VkExtensionProperties *)calloc(512, sizeof(*buf));
    if (!buf) return VK_ERROR_OUT_OF_HOST_MEMORY;
    uint32_t rlen = 512u * (uint32_t)sizeof(*buf);
    VkResult rc = gvk_rpc(p->inst, GVK_OP_ENUM_DEVICE_EXTS, NULL, 0, buf, &rlen);
    if (rc != VK_SUCCESS) { free(buf); *pPropertyCount = 0; return rc; }
    uint32_t cnt = rlen / (uint32_t)sizeof(VkExtensionProperties);
    if (!pProperties) { free(buf); *pPropertyCount = cnt; return VK_SUCCESS; }
    uint32_t take = (*pPropertyCount < cnt) ? *pPropertyCount : cnt;
    memcpy(pProperties, buf, take * sizeof(VkExtensionProperties));
    free(buf);
    *pPropertyCount = take;
    return (take < cnt) ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceFormatProperties(
    VkPhysicalDevice physicalDevice, VkFormat format, VkFormatProperties *pFormatProperties) {
    gvk_phys_t *p = (gvk_phys_t *)physicalDevice;
    if (!p || !pFormatProperties) return;
    uint32_t fmt = (uint32_t)format;
    uint32_t rlen = sizeof(*pFormatProperties);
    (void)gvk_rpc(p->inst, GVK_OP_GET_PHYS_FORMAT_PROPS, &fmt, sizeof(fmt), pFormatProperties, &rlen);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice physicalDevice, VkFormat format, VkFormatProperties2 *pFormatProperties) {
    if (!pFormatProperties) return;
    gvk_GetPhysicalDeviceFormatProperties(physicalDevice, format, &pFormatProperties->formatProperties);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_GetPhysicalDeviceImageFormatProperties(
    VkPhysicalDevice physicalDevice, VkFormat format, VkImageType type, VkImageTiling tiling,
    VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageFormatProperties *pProps) {
    (void)physicalDevice; (void)format; (void)type; (void)tiling; (void)usage; (void)flags;
    if (!pProps) return VK_ERROR_INITIALIZATION_FAILED;
    pProps->maxExtent.width = 16384;
    pProps->maxExtent.height = 16384;
    pProps->maxExtent.depth = (type == VK_IMAGE_TYPE_3D) ? 2048 : 1;
    pProps->maxMipLevels = 15;
    pProps->maxArrayLayers = 2048;
    pProps->sampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    pProps->maxResourceSize = 1ULL << 30;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_GetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice physicalDevice, const VkPhysicalDeviceImageFormatInfo2 *pInfo,
    VkImageFormatProperties2 *pProps) {
    if (!pInfo || !pProps) return VK_ERROR_INITIALIZATION_FAILED;
    return gvk_GetPhysicalDeviceImageFormatProperties(
        physicalDevice, pInfo->format, pInfo->type, pInfo->tiling,
        pInfo->usage, pInfo->flags, &pProps->imageFormatProperties);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceSparseImageFormatProperties(
    VkPhysicalDevice physicalDevice, VkFormat format, VkImageType type,
    VkSampleCountFlagBits samples, VkImageUsageFlags usage, VkImageTiling tiling,
    uint32_t *pPropertyCount, VkSparseImageFormatProperties *pProperties) {
    (void)physicalDevice; (void)format; (void)type; (void)samples;
    (void)usage; (void)tiling; (void)pProperties;
    if (pPropertyCount) *pPropertyCount = 0;
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetPhysicalDeviceSparseImageFormatProperties2(
    VkPhysicalDevice physicalDevice, const VkPhysicalDeviceSparseImageFormatInfo2 *pInfo,
    uint32_t *pPropertyCount, VkSparseImageFormatProperties2 *pProperties) {
    (void)physicalDevice; (void)pInfo; (void)pProperties;
    if (pPropertyCount) *pPropertyCount = 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_EnumerateDeviceLayerProperties(
    VkPhysicalDevice physicalDevice, uint32_t *pPropertyCount, VkLayerProperties *pProperties) {
    (void)physicalDevice; (void)pProperties;
    if (pPropertyCount) *pPropertyCount = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_EnumeratePhysicalDeviceGroups(
    VkInstance instance, uint32_t *pGroupCount, VkPhysicalDeviceGroupProperties *pGroupProps) {
    if (!pGroupCount) return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t cnt = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkResult rc = gvk_EnumeratePhysicalDevices(instance, &cnt, &pd);
    if (rc != VK_SUCCESS || cnt == 0 || !pd) { *pGroupCount = 0; return rc; }
    if (!pGroupProps) { *pGroupCount = 1; return VK_SUCCESS; }
    if (*pGroupCount == 0) return VK_INCOMPLETE;
    memset(&pGroupProps[0], 0, sizeof(pGroupProps[0]));
    pGroupProps[0].sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
    pGroupProps[0].physicalDeviceCount = 1;
    pGroupProps[0].physicalDevices[0] = pd;
    pGroupProps[0].subsetAllocation = VK_FALSE;
    *pGroupCount = 1;
    return VK_SUCCESS;
}

// ---------------------------------------------------------------------------
// Logical Device, Queue, Memory, Buffer, Image, CommandBuffer & Submit
// ---------------------------------------------------------------------------
static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkDevice *pDevice) {
    (void)pAllocator;
    gvk_phys_t *p = (gvk_phys_t *)physicalDevice;
    if (!p || !pDevice) return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t qf = (pCreateInfo && pCreateInfo->queueCreateInfoCount > 0 && pCreateInfo->pQueueCreateInfos)
        ? pCreateInfo->pQueueCreateInfos[0].queueFamilyIndex : 0u;
    gvk_handle_msg_t out = {0};
    uint32_t rlen = sizeof(out);
    VkResult rc = gvk_rpc(p->inst, GVK_OP_CREATE_DEVICE, &qf, sizeof(qf), &out, &rlen);
    if (rc != VK_SUCCESS || !out.handle) return (rc != VK_SUCCESS) ? rc : VK_ERROR_INITIALIZATION_FAILED;
    gvk_dev_t *dev = (gvk_dev_t *)calloc(1, sizeof(*dev));
    if (!dev) return VK_ERROR_OUT_OF_HOST_MEMORY;
    dev->loader_magic = ICD_LOADER_MAGIC;
    dev->inst = p->inst;
    dev->host_dev = out.handle;
    *pDevice = (VkDevice)dev;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyDevice(
    VkDevice device, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    if (!device) return;
    gvk_dev_t *d = (gvk_dev_t *)device;
    (void)gvk_rpc(d->inst, GVK_OP_DESTROY_DEVICE, NULL, 0, NULL, NULL);
    free(d->queue0);
    free(d);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetDeviceQueue(
    VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue *pQueue) {
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !pQueue) return;
    if (!d->queue0) {
        gvk_get_queue_req_t req = {d->host_dev, queueFamilyIndex, queueIndex};
        gvk_handle_msg_t out = {0};
        uint32_t rlen = sizeof(out);
        if (gvk_rpc(d->inst, GVK_OP_GET_DEVICE_QUEUE, &req, sizeof(req), &out, &rlen) != VK_SUCCESS) return;
        d->queue0 = (gvk_queue_t *)calloc(1, sizeof(*d->queue0));
        if (!d->queue0) return;
        d->queue0->loader_magic = ICD_LOADER_MAGIC;
        d->queue0->dev = d;
        d->queue0->host_queue = out.handle;
    }
    *pQueue = (VkQueue)d->queue0;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_QueueWaitIdle(VkQueue queue) {
    gvk_queue_t *q = (gvk_queue_t *)queue;
    if (!q) return VK_ERROR_INITIALIZATION_FAILED;
    gvk_handle_msg_t req = {q->host_queue};
    return gvk_rpc(q->dev->inst, GVK_OP_QUEUE_WAIT_IDLE, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_DeviceWaitIdle(VkDevice device) {
    gvk_dev_t *d = (gvk_dev_t *)device;
    return d ? gvk_rpc(d->inst, GVK_OP_DEVICE_WAIT_IDLE, NULL, 0, NULL, NULL) : VK_ERROR_INITIALIZATION_FAILED;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_AllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo *pAllocInfo,
    const VkAllocationCallbacks *pAllocator, VkDeviceMemory *pMemory) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !pAllocInfo || !pMemory) return VK_ERROR_INITIALIZATION_FAILED;
    gvk_alloc_mem_req_t req = {d->host_dev, pAllocInfo->allocationSize, pAllocInfo->memoryTypeIndex, 0};
    gvk_handle_msg_t out = {0};
    uint32_t rlen = sizeof(out);
    VkResult rc = gvk_rpc(d->inst, GVK_OP_ALLOC_MEMORY, &req, sizeof(req), &out, &rlen);
    if (rc != VK_SUCCESS || !out.handle) return (rc != VK_SUCCESS) ? rc : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    gvk_mem_t *m = (gvk_mem_t *)calloc(1, sizeof(*m));
    if (!m) return VK_ERROR_OUT_OF_HOST_MEMORY;
    m->dev = d;
    m->host_mem = out.handle;
    m->size = pAllocInfo->allocationSize;
    *pMemory = (VkDeviceMemory)(uintptr_t)m;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_FreeMemory(
    VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *pAllocator) {
    (void)device; (void)pAllocator;
    gvk_mem_t *m = (gvk_mem_t *)(uintptr_t)memory;
    if (!m) return;
    gvk_dev_obj_req_t req = {m->dev->host_dev, m->host_mem};
    (void)gvk_rpc(m->dev->inst, GVK_OP_FREE_MEMORY, &req, sizeof(req), NULL, NULL);
    free(m->shadow);
    free(m);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_MapMemory(
    VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size,
    VkMemoryMapFlags flags, void **ppData) {
    (void)device; (void)flags;
    gvk_mem_t *m = (gvk_mem_t *)(uintptr_t)memory;
    if (!m || !ppData) return VK_ERROR_MEMORY_MAP_FAILED;
    uint64_t msz = (size == VK_WHOLE_SIZE) ? (m->size - offset) : size;
    if (!m->shadow) {
        m->shadow = (uint8_t *)calloc(1, (size_t)m->size);
        if (!m->shadow) return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    // Pull latest GPU-written bytes from host
    gvk_mem_rw_hdr_t req = {m->dev->host_dev, m->host_mem, offset, msz};
    uint32_t rlen = (uint32_t)msz;
    VkResult rc = gvk_rpc(m->dev->inst, GVK_OP_READ_MEMORY, &req, sizeof(req), m->shadow + offset, &rlen);
    if (rc != VK_SUCCESS) return rc;
    m->map_off = offset;
    m->map_size = msz;
    m->mapped = 1;
    *ppData = m->shadow + offset;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_UnmapMemory(VkDevice device, VkDeviceMemory memory) {
    (void)device;
    gvk_mem_t *m = (gvk_mem_t *)(uintptr_t)memory;
    if (!m || !m->mapped || !m->shadow) return;
    size_t total = sizeof(gvk_mem_rw_hdr_t) + (size_t)m->map_size;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (buf) {
        gvk_mem_rw_hdr_t hdr = {m->dev->host_dev, m->host_mem, m->map_off, m->map_size};
        memcpy(buf, &hdr, sizeof(hdr));
        memcpy(buf + sizeof(hdr), m->shadow + m->map_off, (size_t)m->map_size);
        (void)gvk_rpc(m->dev->inst, GVK_OP_WRITE_MEMORY, buf, (uint32_t)total, NULL, NULL);
        free(buf);
    }
    m->mapped = 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_FlushMappedMemoryRanges(
    VkDevice device, uint32_t count, const VkMappedMemoryRange *pRanges) {
    (void)device;
    for (uint32_t i = 0; i < count; ++i) {
        gvk_mem_t *m = (gvk_mem_t *)(uintptr_t)pRanges[i].memory;
        if (!m || !m->shadow) continue;
        uint64_t off = pRanges[i].offset;
        uint64_t sz = (pRanges[i].size == VK_WHOLE_SIZE) ? (m->size - off) : pRanges[i].size;
        size_t total = sizeof(gvk_mem_rw_hdr_t) + (size_t)sz;
        uint8_t *buf = (uint8_t *)malloc(total);
        if (!buf) return VK_ERROR_OUT_OF_HOST_MEMORY;
        gvk_mem_rw_hdr_t hdr = {m->dev->host_dev, m->host_mem, off, sz};
        memcpy(buf, &hdr, sizeof(hdr));
        memcpy(buf + sizeof(hdr), m->shadow + off, (size_t)sz);
        VkResult rc = gvk_rpc(m->dev->inst, GVK_OP_WRITE_MEMORY, buf, (uint32_t)total, NULL, NULL);
        free(buf);
        if (rc != VK_SUCCESS) return rc;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_InvalidateMappedMemoryRanges(
    VkDevice device, uint32_t count, const VkMappedMemoryRange *pRanges) {
    (void)device;
    for (uint32_t i = 0; i < count; ++i) {
        gvk_mem_t *m = (gvk_mem_t *)(uintptr_t)pRanges[i].memory;
        if (!m || !m->shadow) continue;
        uint64_t off = pRanges[i].offset;
        uint64_t sz = (pRanges[i].size == VK_WHOLE_SIZE) ? (m->size - off) : pRanges[i].size;
        gvk_mem_rw_hdr_t hdr = {m->dev->host_dev, m->host_mem, off, sz};
        uint32_t rlen = (uint32_t)sz;
        VkResult rc = gvk_rpc(m->dev->inst, GVK_OP_READ_MEMORY, &hdr, sizeof(hdr), m->shadow + off, &rlen);
        if (rc != VK_SUCCESS) return rc;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateBuffer(
    VkDevice device, const VkBufferCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkBuffer *pBuffer) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    gvk_create_buf_req_t req = {d->host_dev, pCreateInfo->size, pCreateInfo->usage, pCreateInfo->sharingMode};
    gvk_handle_msg_t out = {0};
    uint32_t rlen = sizeof(out);
    VkResult rc = gvk_rpc(d->inst, GVK_OP_CREATE_BUFFER, &req, sizeof(req), &out, &rlen);
    if (rc == VK_SUCCESS) *pBuffer = (VkBuffer)out.handle;
    return rc;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyBuffer(
    VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !buffer) return;
    gvk_dev_obj_req_t req = {d->host_dev, (uint64_t)buffer};
    (void)gvk_rpc(d->inst, GVK_OP_DESTROY_BUFFER, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetBufferMemoryRequirements(
    VkDevice device, VkBuffer buffer, VkMemoryRequirements *pReq) {
    gvk_dev_t *d = (gvk_dev_t *)device;
    gvk_dev_obj_req_t req = {d->host_dev, (uint64_t)buffer};
    uint32_t rlen = sizeof(*pReq);
    (void)gvk_rpc(d->inst, GVK_OP_GET_BUF_MEM_REQ, &req, sizeof(req), pReq, &rlen);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_BindBufferMemory(
    VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset) {
    gvk_dev_t *d = (gvk_dev_t *)device;
    gvk_mem_t *m = (gvk_mem_t *)(uintptr_t)memory;
    gvk_bind_mem_req_t req = {d->host_dev, (uint64_t)buffer, m->host_mem, offset};
    return gvk_rpc(d->inst, GVK_OP_BIND_BUF_MEM, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateImage(
    VkDevice device, const VkImageCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkImage *pImage) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    gvk_create_img_req_t req = {
        d->host_dev, (uint32_t)pCreateInfo->imageType, (uint32_t)pCreateInfo->format,
        pCreateInfo->extent.width, pCreateInfo->extent.height, pCreateInfo->extent.depth,
        pCreateInfo->mipLevels, pCreateInfo->arrayLayers, (uint32_t)pCreateInfo->samples,
        (uint32_t)pCreateInfo->tiling, (uint32_t)pCreateInfo->usage,
        (uint32_t)pCreateInfo->sharingMode, (uint32_t)pCreateInfo->initialLayout
    };
    gvk_handle_msg_t out = {0};
    uint32_t rlen = sizeof(out);
    VkResult rc = gvk_rpc(d->inst, GVK_OP_CREATE_IMAGE, &req, sizeof(req), &out, &rlen);
    if (rc == VK_SUCCESS) *pImage = (VkImage)out.handle;
    return rc;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyImage(
    VkDevice device, VkImage image, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !image) return;
    gvk_dev_obj_req_t req = {d->host_dev, (uint64_t)image};
    (void)gvk_rpc(d->inst, GVK_OP_DESTROY_IMAGE, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR void VKAPI_CALL gvk_GetImageMemoryRequirements(
    VkDevice device, VkImage image, VkMemoryRequirements *pReq) {
    gvk_dev_t *d = (gvk_dev_t *)device;
    gvk_dev_obj_req_t req = {d->host_dev, (uint64_t)image};
    uint32_t rlen = sizeof(*pReq);
    (void)gvk_rpc(d->inst, GVK_OP_GET_IMG_MEM_REQ, &req, sizeof(req), pReq, &rlen);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_BindImageMemory(
    VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize offset) {
    gvk_dev_t *d = (gvk_dev_t *)device;
    gvk_mem_t *m = (gvk_mem_t *)(uintptr_t)memory;
    gvk_bind_mem_req_t req = {d->host_dev, (uint64_t)image, m->host_mem, offset};
    return gvk_rpc(d->inst, GVK_OP_BIND_IMG_MEM, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateCommandPool(
    VkDevice device, const VkCommandPoolCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkCommandPool *pCommandPool) {
    (void)pAllocator;
    gvk_cmdpool_t *cp = (gvk_cmdpool_t *)calloc(1, sizeof(*cp));
    if (!cp) return VK_ERROR_OUT_OF_HOST_MEMORY;
    cp->dev = (gvk_dev_t *)device;
    cp->queue_family = pCreateInfo ? pCreateInfo->queueFamilyIndex : 0;
    *pCommandPool = (VkCommandPool)(uintptr_t)cp;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyCommandPool(
    VkDevice device, VkCommandPool commandPool, const VkAllocationCallbacks *pAllocator) {
    (void)device; (void)pAllocator;
    free((void *)(uintptr_t)commandPool);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_AllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo *pAllocateInfo, VkCommandBuffer *pCommandBuffers) {
    gvk_dev_t *d = (gvk_dev_t *)device;
    for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; ++i) {
        gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)calloc(1, sizeof(*cb));
        if (!cb) return VK_ERROR_OUT_OF_HOST_MEMORY;
        cb->loader_magic = ICD_LOADER_MAGIC;
        cb->dev = d;
        pCommandBuffers[i] = (VkCommandBuffer)cb;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_FreeCommandBuffers(
    VkDevice device, VkCommandPool commandPool, uint32_t count, const VkCommandBuffer *pCommandBuffers) {
    (void)device; (void)commandPool;
    for (uint32_t i = 0; i < count; ++i) {
        gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)pCommandBuffers[i];
        if (cb) { free(cb->stream); free(cb); }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_BeginCommandBuffer(
    VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo *pBeginInfo) {
    (void)pBeginInfo;
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    cb->stream_len = 0;
    cb->cmd_count = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_EndCommandBuffer(VkCommandBuffer commandBuffer) {
    (void)commandBuffer;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_CmdPipelineBarrier(
    VkCommandBuffer commandBuffer, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
    VkDependencyFlags dependencyFlags, uint32_t memBarrierCount, const VkMemoryBarrier *pMemBarriers,
    uint32_t bufBarrierCount, const VkBufferMemoryBarrier *pBufBarriers,
    uint32_t imgBarrierCount, const VkImageMemoryBarrier *pImgBarriers) {
    (void)dependencyFlags; (void)memBarrierCount; (void)pMemBarriers; (void)bufBarrierCount; (void)pBufBarriers;
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    for (uint32_t i = 0; i < imgBarrierCount; ++i) {
        gvk_cmd_barrier_img_t b;
        memset(&b, 0, sizeof(b));
        b.hdr.op = GVK_CMD_PIPELINE_BARRIER_IMAGE;
        b.hdr.size = sizeof(b);
        b.image = (uint64_t)pImgBarriers[i].image;
        b.src_stage = srcStageMask;
        b.dst_stage = dstStageMask;
        b.src_access = pImgBarriers[i].srcAccessMask;
        b.dst_access = pImgBarriers[i].dstAccessMask;
        b.old_layout = (uint32_t)pImgBarriers[i].oldLayout;
        b.new_layout = (uint32_t)pImgBarriers[i].newLayout;
        b.aspect_mask = pImgBarriers[i].subresourceRange.aspectMask;
        b.base_mip = pImgBarriers[i].subresourceRange.baseMipLevel;
        b.level_count = pImgBarriers[i].subresourceRange.levelCount;
        b.base_layer = pImgBarriers[i].subresourceRange.baseArrayLayer;
        b.layer_count = pImgBarriers[i].subresourceRange.layerCount;
        (void)gvk_cmdbuf_append(cb, &b, sizeof(b));
    }
}

static VKAPI_ATTR void VKAPI_CALL gvk_CmdClearColorImage(
    VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout,
    const VkClearColorValue *pColor, uint32_t rangeCount, const VkImageSubresourceRange *pRanges) {
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    for (uint32_t i = 0; i < rangeCount; ++i) {
        gvk_cmd_clear_color_t cc;
        memset(&cc, 0, sizeof(cc));
        cc.hdr.op = GVK_CMD_CLEAR_COLOR_IMAGE;
        cc.hdr.size = sizeof(cc);
        cc.image = (uint64_t)image;
        cc.layout = (uint32_t)imageLayout;
        cc.aspect_mask = pRanges[i].aspectMask;
        memcpy(cc.color, pColor->float32, sizeof(cc.color));
        cc.base_mip = pRanges[i].baseMipLevel;
        cc.level_count = pRanges[i].levelCount;
        cc.base_layer = pRanges[i].baseArrayLayer;
        cc.layer_count = pRanges[i].layerCount;
        (void)gvk_cmdbuf_append(cb, &cc, sizeof(cc));
    }
}

static VKAPI_ATTR void VKAPI_CALL gvk_CmdCopyImageToBuffer(
    VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout,
    VkBuffer dstBuffer, uint32_t regionCount, const VkBufferImageCopy *pRegions) {
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    for (uint32_t i = 0; i < regionCount; ++i) {
        gvk_cmd_copy_img_to_buf_t cp;
        memset(&cp, 0, sizeof(cp));
        cp.hdr.op = GVK_CMD_COPY_IMAGE_TO_BUFFER;
        cp.hdr.size = sizeof(cp);
        cp.src_image = (uint64_t)srcImage;
        cp.dst_buffer = (uint64_t)dstBuffer;
        cp.src_layout = (uint32_t)srcImageLayout;
        cp.aspect_mask = pRegions[i].imageSubresource.aspectMask;
        cp.buffer_offset = pRegions[i].bufferOffset;
        cp.buffer_row_length = pRegions[i].bufferRowLength;
        cp.buffer_image_height = pRegions[i].bufferImageHeight;
        cp.mip_level = pRegions[i].imageSubresource.mipLevel;
        cp.base_layer = pRegions[i].imageSubresource.baseArrayLayer;
        cp.layer_count = pRegions[i].imageSubresource.layerCount;
        cp.off_x = pRegions[i].imageOffset.x;
        cp.off_y = pRegions[i].imageOffset.y;
        cp.off_z = pRegions[i].imageOffset.z;
        cp.ext_w = pRegions[i].imageExtent.width;
        cp.ext_h = pRegions[i].imageExtent.height;
        cp.ext_d = pRegions[i].imageExtent.depth;
        (void)gvk_cmdbuf_append(cb, &cp, sizeof(cp));
    }
}

static VKAPI_ATTR void VKAPI_CALL gvk_CmdCopyBuffer(
    VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkBuffer dstBuffer,
    uint32_t regionCount, const VkBufferCopy *pRegions) {
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    for (uint32_t i = 0; i < regionCount; ++i) {
        gvk_cmd_copy_buf_t cp = {
            {GVK_CMD_COPY_BUFFER, sizeof(cp)},
            (uint64_t)srcBuffer, (uint64_t)dstBuffer,
            pRegions[i].srcOffset, pRegions[i].dstOffset, pRegions[i].size
        };
        (void)gvk_cmdbuf_append(cb, &cp, sizeof(cp));
    }
}

static VKAPI_ATTR void VKAPI_CALL gvk_CmdFillBuffer(
    VkCommandBuffer commandBuffer, VkBuffer dstBuffer,
    VkDeviceSize dstOffset, VkDeviceSize size, uint32_t data) {
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    gvk_cmd_fill_buf_t fl = {
        {GVK_CMD_FILL_BUFFER, sizeof(fl)},
        (uint64_t)dstBuffer, dstOffset, size, data, 0
    };
    (void)gvk_cmdbuf_append(cb, &fl, sizeof(fl));
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_QueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo *pSubmits, VkFence fence) {
    gvk_queue_t *q = (gvk_queue_t *)queue;
    for (uint32_t i = 0; i < submitCount; ++i) {
        for (uint32_t c = 0; c < pSubmits[i].commandBufferCount; ++c) {
            gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)pSubmits[i].pCommandBuffers[c];
            size_t total = sizeof(gvk_submit_hdr_t) + cb->stream_len;
            uint8_t *buf = (uint8_t *)malloc(total);
            if (!buf) return VK_ERROR_OUT_OF_HOST_MEMORY;
            gvk_submit_hdr_t sh = {q->dev->host_dev, q->host_queue, cb->cmd_count, 0};
            memcpy(buf, &sh, sizeof(sh));
            if (cb->stream_len > 0) memcpy(buf + sizeof(sh), cb->stream, cb->stream_len);
            VkResult rc = gvk_rpc(q->dev->inst, GVK_OP_SUBMIT_CMDS, buf, (uint32_t)total, NULL, NULL);
            free(buf);
            if (rc != VK_SUCCESS) return rc;
        }
    }
    if (fence) ((gvk_fence_t *)(uintptr_t)fence)->signaled = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateFence(
    VkDevice device, const VkFenceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkFence *pFence) {
    (void)device; (void)pAllocator;
    gvk_fence_t *f = (gvk_fence_t *)calloc(1, sizeof(*f));
    if (!f) return VK_ERROR_OUT_OF_HOST_MEMORY;
    f->signaled = (pCreateInfo && (pCreateInfo->flags & VK_FENCE_CREATE_SIGNALED_BIT)) ? 1 : 0;
    *pFence = (VkFence)(uintptr_t)f;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyFence(
    VkDevice device, VkFence fence, const VkAllocationCallbacks *pAllocator) {
    (void)device; (void)pAllocator;
    free((void *)(uintptr_t)fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_WaitForFences(
    VkDevice device, uint32_t fenceCount, const VkFence *pFences, VkBool32 waitAll, uint64_t timeout) {
    (void)device; (void)fenceCount; (void)pFences; (void)waitAll; (void)timeout;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_ResetFences(
    VkDevice device, uint32_t fenceCount, const VkFence *pFences) {
    (void)device;
    for (uint32_t i = 0; i < fenceCount; ++i) {
        if (pFences[i]) ((gvk_fence_t *)(uintptr_t)pFences[i])->signaled = 0;
    }
    return VK_SUCCESS;
}

// ---------------------------------------------------------------------------
// 3D Graphics Pipeline: ShaderModule, ImageView, RenderPass, Framebuffer,
// PipelineLayout, GraphicsPipelines & RenderPass/Draw Commands
// ---------------------------------------------------------------------------
static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateShaderModule(
    VkDevice device, const VkShaderModuleCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkShaderModule *pShaderModule) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !pCreateInfo || !pShaderModule || pCreateInfo->codeSize == 0)
        return VK_ERROR_INITIALIZATION_FAILED;
    size_t total = sizeof(gvk_create_shader_req_t) + pCreateInfo->codeSize;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return VK_ERROR_OUT_OF_HOST_MEMORY;
    gvk_create_shader_req_t req = {d->host_dev, (uint32_t)pCreateInfo->codeSize, 0};
    memcpy(buf, &req, sizeof(req));
    memcpy(buf + sizeof(req), pCreateInfo->pCode, pCreateInfo->codeSize);
    gvk_handle_msg_t out = {0};
    uint32_t rlen = sizeof(out);
    VkResult rc = gvk_rpc(d->inst, GVK_OP_CREATE_SHADER_MODULE, buf, (uint32_t)total, &out, &rlen);
    free(buf);
    if (rc == VK_SUCCESS) *pShaderModule = (VkShaderModule)out.handle;
    return rc;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyShaderModule(
    VkDevice device, VkShaderModule shaderModule, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !shaderModule) return;
    gvk_dev_obj_req_t req = {d->host_dev, (uint64_t)shaderModule};
    (void)gvk_rpc(d->inst, GVK_OP_DESTROY_SHADER_MODULE, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateImageView(
    VkDevice device, const VkImageViewCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkImageView *pView) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !pCreateInfo || !pView) return VK_ERROR_INITIALIZATION_FAILED;
    gvk_create_imgview_req_t req = {
        d->host_dev, (uint64_t)pCreateInfo->image,
        (uint32_t)pCreateInfo->viewType, (uint32_t)pCreateInfo->format,
        pCreateInfo->subresourceRange.aspectMask,
        pCreateInfo->subresourceRange.baseMipLevel,
        pCreateInfo->subresourceRange.levelCount,
        pCreateInfo->subresourceRange.baseArrayLayer,
        pCreateInfo->subresourceRange.layerCount, 0
    };
    gvk_handle_msg_t out = {0};
    uint32_t rlen = sizeof(out);
    VkResult rc = gvk_rpc(d->inst, GVK_OP_CREATE_IMAGE_VIEW, &req, sizeof(req), &out, &rlen);
    if (rc == VK_SUCCESS) *pView = (VkImageView)out.handle;
    return rc;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyImageView(
    VkDevice device, VkImageView imageView, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !imageView) return;
    gvk_dev_obj_req_t req = {d->host_dev, (uint64_t)imageView};
    (void)gvk_rpc(d->inst, GVK_OP_DESTROY_IMAGE_VIEW, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateRenderPass(
    VkDevice device, const VkRenderPassCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkRenderPass *pRenderPass) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !pCreateInfo || pCreateInfo->attachmentCount == 0 || !pRenderPass)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkAttachmentDescription *att = &pCreateInfo->pAttachments[0];
    gvk_create_rp_req_t req = {
        d->host_dev, (uint32_t)att->format, (uint32_t)att->loadOp,
        (uint32_t)att->storeOp, (uint32_t)att->initialLayout,
        (uint32_t)att->finalLayout, 0
    };
    gvk_handle_msg_t out = {0};
    uint32_t rlen = sizeof(out);
    VkResult rc = gvk_rpc(d->inst, GVK_OP_CREATE_RENDER_PASS, &req, sizeof(req), &out, &rlen);
    if (rc == VK_SUCCESS) *pRenderPass = (VkRenderPass)out.handle;
    return rc;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyRenderPass(
    VkDevice device, VkRenderPass renderPass, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !renderPass) return;
    gvk_dev_obj_req_t req = {d->host_dev, (uint64_t)renderPass};
    (void)gvk_rpc(d->inst, GVK_OP_DESTROY_RENDER_PASS, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateFramebuffer(
    VkDevice device, const VkFramebufferCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkFramebuffer *pFramebuffer) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !pCreateInfo || pCreateInfo->attachmentCount == 0 || !pFramebuffer)
        return VK_ERROR_INITIALIZATION_FAILED;
    gvk_create_fb_req_t req = {
        d->host_dev, (uint64_t)pCreateInfo->renderPass,
        (uint64_t)pCreateInfo->pAttachments[0],
        pCreateInfo->width, pCreateInfo->height, pCreateInfo->layers, 0
    };
    gvk_handle_msg_t out = {0};
    uint32_t rlen = sizeof(out);
    VkResult rc = gvk_rpc(d->inst, GVK_OP_CREATE_FRAMEBUFFER, &req, sizeof(req), &out, &rlen);
    if (rc == VK_SUCCESS) *pFramebuffer = (VkFramebuffer)out.handle;
    return rc;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyFramebuffer(
    VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !framebuffer) return;
    gvk_dev_obj_req_t req = {d->host_dev, (uint64_t)framebuffer};
    (void)gvk_rpc(d->inst, GVK_OP_DESTROY_FRAMEBUFFER, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreatePipelineLayout(
    VkDevice device, const VkPipelineLayoutCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkPipelineLayout *pPipelineLayout) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !pCreateInfo || !pPipelineLayout) return VK_ERROR_INITIALIZATION_FAILED;
    gvk_create_pl_layout_req_t req = {d->host_dev, 0, 0, 0, 0};
    if (pCreateInfo->pushConstantRangeCount > 0 && pCreateInfo->pPushConstantRanges) {
        req.push_const_stages = pCreateInfo->pPushConstantRanges[0].stageFlags;
        req.push_const_offset = pCreateInfo->pPushConstantRanges[0].offset;
        req.push_const_size   = pCreateInfo->pPushConstantRanges[0].size;
    }
    gvk_handle_msg_t out = {0};
    uint32_t rlen = sizeof(out);
    VkResult rc = gvk_rpc(d->inst, GVK_OP_CREATE_PIPELINE_LAYOUT, &req, sizeof(req), &out, &rlen);
    if (rc == VK_SUCCESS) *pPipelineLayout = (VkPipelineLayout)out.handle;
    return rc;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyPipelineLayout(
    VkDevice device, VkPipelineLayout pipelineLayout, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !pipelineLayout) return;
    gvk_dev_obj_req_t req = {d->host_dev, (uint64_t)pipelineLayout};
    (void)gvk_rpc(d->inst, GVK_OP_DESTROY_PIPELINE_LAYOUT, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR VkResult VKAPI_CALL gvk_CreateGraphicsPipelines(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo *pCreateInfos,
    const VkAllocationCallbacks *pAllocator, VkPipeline *pPipelines) {
    (void)pipelineCache; (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !pCreateInfos || !pPipelines || createInfoCount == 0)
        return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t i = 0; i < createInfoCount; ++i) {
        const VkGraphicsPipelineCreateInfo *ci = &pCreateInfos[i];
        uint64_t vs = 0, fs = 0;
        for (uint32_t s = 0; s < ci->stageCount; ++s) {
            if (ci->pStages[s].stage == VK_SHADER_STAGE_VERTEX_BIT) vs = (uint64_t)ci->pStages[s].module;
            if (ci->pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT) fs = (uint64_t)ci->pStages[s].module;
        }
        uint32_t vw = 640, vh = 480;
        if (ci->pViewportState && ci->pViewportState->viewportCount > 0 && ci->pViewportState->pViewports) {
            vw = (uint32_t)ci->pViewportState->pViewports[0].width;
            vh = (uint32_t)ci->pViewportState->pViewports[0].height;
        }
        gvk_create_gpipe_req_t req = {
            d->host_dev, (uint64_t)ci->layout, (uint64_t)ci->renderPass, vs, fs,
            ci->pInputAssemblyState ? (uint32_t)ci->pInputAssemblyState->topology : 3u,
            ci->pRasterizationState ? (uint32_t)ci->pRasterizationState->cullMode : 0u,
            ci->pRasterizationState ? (uint32_t)ci->pRasterizationState->frontFace : 0u,
            vw, vh, 0
        };
        gvk_handle_msg_t out = {0};
        uint32_t rlen = sizeof(out);
        VkResult rc = gvk_rpc(d->inst, GVK_OP_CREATE_GRAPHICS_PIPELINE, &req, sizeof(req), &out, &rlen);
        if (rc != VK_SUCCESS) return rc;
        pPipelines[i] = (VkPipeline)out.handle;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL gvk_DestroyPipeline(
    VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    gvk_dev_t *d = (gvk_dev_t *)device;
    if (!d || !pipeline) return;
    gvk_dev_obj_req_t req = {d->host_dev, (uint64_t)pipeline};
    (void)gvk_rpc(d->inst, GVK_OP_DESTROY_PIPELINE, &req, sizeof(req), NULL, NULL);
}

static VKAPI_ATTR void VKAPI_CALL gvk_CmdBeginRenderPass(
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo *pRenderPassBegin, VkSubpassContents contents) {
    (void)contents;
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    gvk_cmd_begin_rp_t br;
    memset(&br, 0, sizeof(br));
    br.hdr.op = GVK_CMD_BEGIN_RENDER_PASS;
    br.hdr.size = sizeof(br);
    br.render_pass = (uint64_t)pRenderPassBegin->renderPass;
    br.framebuffer = (uint64_t)pRenderPassBegin->framebuffer;
    br.x = pRenderPassBegin->renderArea.offset.x;
    br.y = pRenderPassBegin->renderArea.offset.y;
    br.w = pRenderPassBegin->renderArea.extent.width;
    br.h = pRenderPassBegin->renderArea.extent.height;
    if (pRenderPassBegin->clearValueCount > 0 && pRenderPassBegin->pClearValues) {
        memcpy(br.clear_color, pRenderPassBegin->pClearValues[0].color.float32, sizeof(br.clear_color));
    }
    (void)gvk_cmdbuf_append(cb, &br, sizeof(br));
}

static VKAPI_ATTR void VKAPI_CALL gvk_CmdEndRenderPass(VkCommandBuffer commandBuffer) {
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    gvk_cmd_end_rp_t er = {{GVK_CMD_END_RENDER_PASS, sizeof(er)}};
    (void)gvk_cmdbuf_append(cb, &er, sizeof(er));
}

static VKAPI_ATTR void VKAPI_CALL gvk_CmdBindPipeline(
    VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline) {
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    gvk_cmd_bind_pipe_t bp = {{GVK_CMD_BIND_PIPELINE, sizeof(bp)}, (uint32_t)pipelineBindPoint, 0, (uint64_t)pipeline};
    (void)gvk_cmdbuf_append(cb, &bp, sizeof(bp));
}

static VKAPI_ATTR void VKAPI_CALL gvk_CmdPushConstants(
    VkCommandBuffer commandBuffer, VkPipelineLayout layout, VkShaderStageFlags stageFlags,
    uint32_t offset, uint32_t size, const void *pValues) {
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    gvk_cmd_push_const_t pc;
    memset(&pc, 0, sizeof(pc));
    pc.hdr.op = GVK_CMD_PUSH_CONSTANTS;
    pc.hdr.size = sizeof(pc);
    pc.layout = (uint64_t)layout;
    pc.stage_flags = stageFlags;
    pc.offset = offset;
    pc.size = (size <= sizeof(pc.data)) ? size : (uint32_t)sizeof(pc.data);
    if (pValues && pc.size > 0) memcpy(pc.data, pValues, pc.size);
    (void)gvk_cmdbuf_append(cb, &pc, sizeof(pc));
}

static VKAPI_ATTR void VKAPI_CALL gvk_CmdDraw(
    VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount,
    uint32_t firstVertex, uint32_t firstInstance) {
    gvk_cmdbuf_t *cb = (gvk_cmdbuf_t *)commandBuffer;
    gvk_cmd_draw_t dr = {{GVK_CMD_DRAW, sizeof(dr)}, vertexCount, instanceCount, firstVertex, firstInstance};
    (void)gvk_cmdbuf_append(cb, &dr, sizeof(dr));
}

// ---------------------------------------------------------------------------
// Dispatch lookup tables & Khronos ICD exported entrypoints
// ---------------------------------------------------------------------------
static PFN_vkVoidFunction gvk_lookup(const char *name) {
    if (!name) return NULL;
    #define MATCH(fn) if (strcmp(name, "vk" #fn) == 0) return (PFN_vkVoidFunction)gvk_##fn
    MATCH(EnumerateInstanceVersion);
    MATCH(EnumerateInstanceExtensionProperties);
    MATCH(CreateInstance);
    MATCH(DestroyInstance);
    MATCH(EnumeratePhysicalDevices);
    MATCH(GetPhysicalDeviceProperties);
    MATCH(GetPhysicalDeviceProperties2);
    MATCH(GetPhysicalDeviceFeatures);
    MATCH(GetPhysicalDeviceFeatures2);
    MATCH(GetPhysicalDeviceMemoryProperties);
    MATCH(GetPhysicalDeviceMemoryProperties2);
    MATCH(GetPhysicalDeviceQueueFamilyProperties);
    MATCH(GetPhysicalDeviceQueueFamilyProperties2);
    MATCH(EnumerateDeviceExtensionProperties);
    MATCH(EnumerateDeviceLayerProperties);
    MATCH(EnumeratePhysicalDeviceGroups);
    MATCH(GetPhysicalDeviceFormatProperties);
    MATCH(GetPhysicalDeviceFormatProperties2);
    MATCH(GetPhysicalDeviceImageFormatProperties);
    MATCH(GetPhysicalDeviceImageFormatProperties2);
    MATCH(GetPhysicalDeviceSparseImageFormatProperties);
    MATCH(GetPhysicalDeviceSparseImageFormatProperties2);
    MATCH(CreateDevice);
    MATCH(DestroyDevice);
    MATCH(GetDeviceQueue);
    MATCH(QueueWaitIdle);
    MATCH(DeviceWaitIdle);
    MATCH(AllocateMemory);
    MATCH(FreeMemory);
    MATCH(MapMemory);
    MATCH(UnmapMemory);
    MATCH(FlushMappedMemoryRanges);
    MATCH(InvalidateMappedMemoryRanges);
    MATCH(CreateBuffer);
    MATCH(DestroyBuffer);
    MATCH(GetBufferMemoryRequirements);
    MATCH(BindBufferMemory);
    MATCH(CreateImage);
    MATCH(DestroyImage);
    MATCH(GetImageMemoryRequirements);
    MATCH(BindImageMemory);
    MATCH(CreateCommandPool);
    MATCH(DestroyCommandPool);
    MATCH(AllocateCommandBuffers);
    MATCH(FreeCommandBuffers);
    MATCH(BeginCommandBuffer);
    MATCH(EndCommandBuffer);
    MATCH(CmdPipelineBarrier);
    MATCH(CmdClearColorImage);
    MATCH(CmdCopyImageToBuffer);
    MATCH(CmdCopyBuffer);
    MATCH(CmdFillBuffer);
    MATCH(QueueSubmit);
    MATCH(CreateFence);
    MATCH(DestroyFence);
    MATCH(WaitForFences);
    MATCH(ResetFences);
    MATCH(CreateShaderModule);
    MATCH(DestroyShaderModule);
    MATCH(CreateImageView);
    MATCH(DestroyImageView);
    MATCH(CreateRenderPass);
    MATCH(DestroyRenderPass);
    MATCH(CreateFramebuffer);
    MATCH(DestroyFramebuffer);
    MATCH(CreatePipelineLayout);
    MATCH(DestroyPipelineLayout);
    MATCH(CreateGraphicsPipelines);
    MATCH(DestroyPipeline);
    MATCH(CmdBeginRenderPass);
    MATCH(CmdEndRenderPass);
    MATCH(CmdBindPipeline);
    MATCH(CmdPushConstants);
    MATCH(CmdDraw);
    #undef MATCH
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL gvk_GetDeviceProcAddr(VkDevice device, const char *pName) {
    (void)device;
    if (pName && strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return (PFN_vkVoidFunction)gvk_GetDeviceProcAddr;
    return gvk_lookup(pName);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    if (!pSupportedVersion) return VK_ERROR_INITIALIZATION_FAILED;
    if (*pSupportedVersion > 5u) *pSupportedVersion = 5u;
    return VK_SUCCESS;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName) {
    (void)instance;
    if (!pName) return NULL;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)vk_icdGetInstanceProcAddr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)gvk_GetDeviceProcAddr;
    return gvk_lookup(pName);
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName) {
    (void)instance;
    return gvk_lookup(pName);
}
