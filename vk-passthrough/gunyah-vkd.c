// SPDX-License-Identifier: BSD-2-Clause-Patent
// gunyah-vkd — macOS Host Vulkan Passthrough Daemon for UniXNU-Gunyah.
// Bridges Guest AF_VSOCK (via gunyah-gui / gunyah-vfkit -> /tmp/gunyah-vk.sock)
// directly to native Adreno 732 Turnip Vulkan 1.4.354 (TurnipDarwinWSI /
// libvulkan_uke_wsi.dylib / libvulkan_freedreno_16k.dylib) with zero external
// Vulkan SDK header dependencies.
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "gunyah_vk_proto.h"

// ---------------------------------------------------------------------------
// Minimal exact LP64 Vulkan C ABI definitions (zero external SDK dependency)
// ---------------------------------------------------------------------------
typedef int32_t  VkResult;
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
typedef void    *VkInstance;
typedef void    *VkPhysicalDevice;
typedef void    *VkDevice;
typedef void    *VkQueue;
typedef void    *VkCommandBuffer;
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkBuffer;
typedef uint64_t VkImage;
typedef uint64_t VkCommandPool;
typedef uint64_t VkFence;
typedef void (*PFN_vkVoidFunction)(void);

#define VK_SUCCESS                      0
#define VK_ERROR_OUT_OF_HOST_MEMORY    (-1)
#define VK_ERROR_INITIALIZATION_FAILED (-3)
#define VK_ERROR_DEVICE_LOST           (-4)
#define VK_ERROR_EXTENSION_NOT_PRESENT (-7)

#define VK_STRUCTURE_TYPE_APPLICATION_INFO               0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO           1
#define VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO       2
#define VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO             3
#define VK_STRUCTURE_TYPE_SUBMIT_INFO                    4
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO           5
#define VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO             12
#define VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO              14
#define VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO       39
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO   40
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO      42
#define VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER           45

#define VK_QUEUE_FAMILY_IGNORED (~0u)
#define VK_COMMAND_BUFFER_LEVEL_PRIMARY 0
#define VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT 1u
#define VK_COMMAND_POOL_CREATE_TRANSIENT_BIT 1u

typedef struct {
    int32_t     sType;
    const void *pNext;
    const char *pApplicationName;
    uint32_t    applicationVersion;
    const char *pEngineName;
    uint32_t    engineVersion;
    uint32_t    apiVersion;
} VkApplicationInfo;

typedef struct {
    int32_t                  sType;
    const void              *pNext;
    VkFlags                  flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t                 enabledLayerCount;
    const char *const       *ppEnabledLayerNames;
    uint32_t                 enabledExtensionCount;
    const char *const       *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct {
    int32_t      sType;
    const void  *pNext;
    VkFlags      flags;
    uint32_t     queueFamilyIndex;
    uint32_t     queueCount;
    const float *pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct {
    int32_t                        sType;
    const void                    *pNext;
    VkFlags                        flags;
    uint32_t                       queueCreateInfoCount;
    const VkDeviceQueueCreateInfo *pQueueCreateInfos;
    uint32_t                       enabledLayerCount;
    const char *const             *ppEnabledLayerNames;
    uint32_t                       enabledExtensionCount;
    const char *const             *ppEnabledExtensionNames;
    const void                    *pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct {
    int32_t      sType;
    const void  *pNext;
    VkDeviceSize allocationSize;
    uint32_t     memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct {
    int32_t         sType;
    const void     *pNext;
    VkFlags         flags;
    VkDeviceSize    size;
    VkFlags         usage;
    uint32_t        sharingMode;
    uint32_t        queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct {
    uint32_t width, height, depth;
} VkExtent3D;

typedef struct {
    int32_t x, y, z;
} VkOffset3D;

typedef struct {
    int32_t         sType;
    const void     *pNext;
    VkFlags         flags;
    uint32_t        imageType;
    uint32_t        format;
    VkExtent3D      extent;
    uint32_t        mipLevels;
    uint32_t        arrayLayers;
    uint32_t        samples;
    uint32_t        tiling;
    VkFlags         usage;
    uint32_t        sharingMode;
    uint32_t        queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    uint32_t        initialLayout;
} VkImageCreateInfo;

typedef struct {
    VkFlags  aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceRange;

typedef struct {
    VkFlags  aspectMask;
    uint32_t mipLevel;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceLayers;

typedef struct {
    int32_t                 sType;
    const void             *pNext;
    VkFlags                 srcAccessMask;
    VkFlags                 dstAccessMask;
    uint32_t                oldLayout;
    uint32_t                newLayout;
    uint32_t                srcQueueFamilyIndex;
    uint32_t                dstQueueFamilyIndex;
    VkImage                 image;
    VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;

typedef union {
    float    float32[4];
    int32_t  int32[4];
    uint32_t uint32[4];
} VkClearColorValue;

typedef struct {
    VkDeviceSize             bufferOffset;
    uint32_t                 bufferRowLength;
    uint32_t                 bufferImageHeight;
    VkImageSubresourceLayers imageSubresource;
    VkOffset3D               imageOffset;
    VkExtent3D               imageExtent;
} VkBufferImageCopy;

typedef struct {
    VkDeviceSize srcOffset;
    VkDeviceSize dstOffset;
    VkDeviceSize size;
} VkBufferCopy;

typedef struct {
    int32_t     sType;
    const void *pNext;
    VkFlags     flags;
    uint32_t    queueFamilyIndex;
} VkCommandPoolCreateInfo;

typedef struct {
    int32_t       sType;
    const void   *pNext;
    VkCommandPool commandPool;
    uint32_t      level;
    uint32_t      commandBufferCount;
} VkCommandBufferAllocateInfo;

typedef struct {
    int32_t     sType;
    const void *pNext;
    VkFlags     flags;
    const void *pInheritanceInfo;
} VkCommandBufferBeginInfo;

typedef struct {
    int32_t                sType;
    const void            *pNext;
    uint32_t               waitSemaphoreCount;
    const uint64_t        *pWaitSemaphores;
    const VkFlags         *pWaitDstStageMask;
    uint32_t               commandBufferCount;
    const VkCommandBuffer *pCommandBuffers;
    uint32_t               signalSemaphoreCount;
    const uint64_t        *pSignalSemaphores;
} VkSubmitInfo;

typedef struct {
    uint8_t raw[824];
} VkPhysicalDevicePropertiesRaw;

typedef struct {
    uint8_t raw[220];
} VkPhysicalDeviceFeaturesRaw;

typedef struct {
    uint32_t memoryTypeCount;
    struct { uint32_t propertyFlags; uint32_t heapIndex; } memoryTypes[32];
    uint32_t memoryHeapCount;
    struct { uint64_t size; uint32_t flags; uint32_t pad; } memoryHeaps[16];
} VkPhysicalDeviceMemoryPropertiesRaw;

typedef struct {
    uint32_t queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    VkExtent3D minImageTransferGranularity;
} VkQueueFamilyPropertiesRaw;

typedef struct {
    char     extensionName[256];
    uint32_t specVersion;
} VkExtensionPropertiesRaw;

typedef struct {
    uint32_t linearTilingFeatures;
    uint32_t optimalTilingFeatures;
    uint32_t bufferFeatures;
} VkFormatPropertiesRaw;

typedef struct {
    uint64_t size;
    uint64_t alignment;
    uint32_t memoryTypeBits;
    uint32_t pad;
} VkMemoryRequirementsRaw;

// Function pointer types
typedef PFN_vkVoidFunction (*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef PFN_vkVoidFunction (*PFN_vkGetDeviceProcAddr)(VkDevice, const char *);
typedef VkResult (*PFN_vkEnumerateInstanceVersion)(uint32_t *);
typedef VkResult (*PFN_vkEnumerateInstanceExtensionProperties)(const char *, uint32_t *, VkExtensionPropertiesRaw *);
typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef void     (*PFN_vkDestroyInstance)(VkInstance, const void *);
typedef VkResult (*PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
typedef void     (*PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDevicePropertiesRaw *);
typedef void     (*PFN_vkGetPhysicalDeviceFeatures)(VkPhysicalDevice, VkPhysicalDeviceFeaturesRaw *);
typedef void     (*PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryPropertiesRaw *);
typedef void     (*PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t *, VkQueueFamilyPropertiesRaw *);
typedef VkResult (*PFN_vkEnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char *, uint32_t *, VkExtensionPropertiesRaw *);
typedef void     (*PFN_vkGetPhysicalDeviceFormatProperties)(VkPhysicalDevice, uint32_t, VkFormatPropertiesRaw *);
typedef VkResult (*PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);
typedef void     (*PFN_vkDestroyDevice)(VkDevice, const void *);
typedef void     (*PFN_vkGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
typedef VkResult (*PFN_vkQueueWaitIdle)(VkQueue);
typedef VkResult (*PFN_vkDeviceWaitIdle)(VkDevice);
typedef VkResult (*PFN_vkAllocateMemory)(VkDevice, const VkMemoryAllocateInfo *, const void *, VkDeviceMemory *);
typedef void     (*PFN_vkFreeMemory)(VkDevice, VkDeviceMemory, const void *);
typedef VkResult (*PFN_vkMapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **);
typedef void     (*PFN_vkUnmapMemory)(VkDevice, VkDeviceMemory);
typedef VkResult (*PFN_vkCreateBuffer)(VkDevice, const VkBufferCreateInfo *, const void *, VkBuffer *);
typedef void     (*PFN_vkDestroyBuffer)(VkDevice, VkBuffer, const void *);
typedef void     (*PFN_vkGetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirementsRaw *);
typedef VkResult (*PFN_vkBindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkCreateImage)(VkDevice, const VkImageCreateInfo *, const void *, VkImage *);
typedef void     (*PFN_vkDestroyImage)(VkDevice, VkImage, const void *);
typedef void     (*PFN_vkGetImageMemoryRequirements)(VkDevice, VkImage, VkMemoryRequirementsRaw *);
typedef VkResult (*PFN_vkBindImageMemory)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkCreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *);
typedef void     (*PFN_vkDestroyCommandPool)(VkDevice, VkCommandPool, const void *);
typedef VkResult (*PFN_vkAllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *);
typedef void     (*PFN_vkFreeCommandBuffers)(VkDevice, VkCommandPool, uint32_t, const VkCommandBuffer *);
typedef VkResult (*PFN_vkBeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo *);
typedef VkResult (*PFN_vkEndCommandBuffer)(VkCommandBuffer);
typedef VkResult (*PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
typedef void     (*PFN_vkCmdPipelineBarrier)(VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const void *, uint32_t, const void *, uint32_t, const VkImageMemoryBarrier *);
typedef void     (*PFN_vkCmdClearColorImage)(VkCommandBuffer, VkImage, uint32_t, const VkClearColorValue *, uint32_t, const VkImageSubresourceRange *);
typedef void     (*PFN_vkCmdCopyImageToBuffer)(VkCommandBuffer, VkImage, uint32_t, VkBuffer, uint32_t, const VkBufferImageCopy *);
typedef void     (*PFN_vkCmdCopyBuffer)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *);
typedef void     (*PFN_vkCmdFillBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t);

// ---------------------------------------------------------------------------
// Host Vulkan loader state
// ---------------------------------------------------------------------------
typedef struct {
    void *dl;
    PFN_vkGetInstanceProcAddr pfn_gipa;
    PFN_vkEnumerateInstanceVersion pfn_enum_ver;
    PFN_vkEnumerateInstanceExtensionProperties pfn_enum_iext;
    PFN_vkCreateInstance pfn_create_inst;
} gvk_host_t;

static gvk_host_t g_host;
static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static int gvk_host_load(void) {
    // Ensure TurnipDarwinWSI / libvulkan_freedreno_16k binds to NativeAdrenoGpuPublished
    setenv("TU_DARWIN_SERVICE", "NativeAdrenoGpuPublished", 0);
    setenv("TU_DARWIN_OPEN_TYPE", "0x4147", 0);

    const char *custom = getenv("GUNYAH_VK_LIB");
    const char *candidates[4] = {
        custom,
        "/usr/local/lib/libvulkan_uke_wsi.dylib",
        "/usr/local/lib/libvulkan_freedreno_16k.dylib",
        "libvulkan.so.1"
    };
    for (int i = 0; i < 4; ++i) {
        if (!candidates[i] || !candidates[i][0]) continue;
        g_host.dl = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (g_host.dl) {
            fprintf(stderr, "[gunyah-vkd] loaded Vulkan ICD: %s\n", candidates[i]);
            break;
        }
    }
    if (!g_host.dl) {
        fprintf(stderr, "[gunyah-vkd] failed to dlopen Vulkan ICD: %s\n", dlerror());
        return -1;
    }

    g_host.pfn_gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_host.dl, "vk_icdGetInstanceProcAddr");
    if (!g_host.pfn_gipa) {
        g_host.pfn_gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_host.dl, "vkGetInstanceProcAddr");
    }
    if (!g_host.pfn_gipa) {
        fprintf(stderr, "[gunyah-vkd] missing vkGetInstanceProcAddr\n");
        return -1;
    }
    g_host.pfn_enum_ver = (PFN_vkEnumerateInstanceVersion)g_host.pfn_gipa(NULL, "vkEnumerateInstanceVersion");
    g_host.pfn_enum_iext = (PFN_vkEnumerateInstanceExtensionProperties)g_host.pfn_gipa(NULL, "vkEnumerateInstanceExtensionProperties");
    g_host.pfn_create_inst = (PFN_vkCreateInstance)g_host.pfn_gipa(NULL, "vkCreateInstance");
    if (!g_host.pfn_create_inst) {
        fprintf(stderr, "[gunyah-vkd] missing vkCreateInstance\n");
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Per-client session state
// ---------------------------------------------------------------------------
#define MAX_OBJS 256u

typedef struct {
    VkDevice dev;
    VkCommandPool cmd_pool;
    PFN_vkDestroyDevice destroy_dev;
    PFN_vkGetDeviceQueue get_queue;
    PFN_vkQueueWaitIdle queue_wait_idle;
    PFN_vkDeviceWaitIdle dev_wait_idle;
    PFN_vkAllocateMemory alloc_mem;
    PFN_vkFreeMemory free_mem;
    PFN_vkMapMemory map_mem;
    PFN_vkUnmapMemory unmap_mem;
    PFN_vkCreateBuffer create_buf;
    PFN_vkDestroyBuffer destroy_buf;
    PFN_vkGetBufferMemoryRequirements get_buf_req;
    PFN_vkBindBufferMemory bind_buf_mem;
    PFN_vkCreateImage create_img;
    PFN_vkDestroyImage destroy_img;
    PFN_vkGetImageMemoryRequirements get_img_req;
    PFN_vkBindImageMemory bind_img_mem;
    PFN_vkCreateCommandPool create_cpool;
    PFN_vkDestroyCommandPool destroy_cpool;
    PFN_vkAllocateCommandBuffers alloc_cbufs;
    PFN_vkFreeCommandBuffers free_cbufs;
    PFN_vkBeginCommandBuffer begin_cbuf;
    PFN_vkEndCommandBuffer end_cbuf;
    PFN_vkQueueSubmit queue_submit;
    PFN_vkCmdPipelineBarrier cmd_barrier;
    PFN_vkCmdClearColorImage cmd_clear_color;
    PFN_vkCmdCopyImageToBuffer cmd_copy_img_to_buf;
    PFN_vkCmdCopyBuffer cmd_copy_buf;
    PFN_vkCmdFillBuffer cmd_fill_buf;

    VkDeviceMemory mems[MAX_OBJS];
    VkBuffer       bufs[MAX_OBJS];
    VkImage        imgs[MAX_OBJS];
} gvk_dev_entry_t;

typedef struct {
    int fd;
    VkInstance inst;
    VkPhysicalDevice phys;
    PFN_vkDestroyInstance destroy_inst;
    PFN_vkEnumeratePhysicalDevices enum_phys;
    PFN_vkGetPhysicalDeviceProperties get_phys_props;
    PFN_vkGetPhysicalDeviceFeatures get_phys_feats;
    PFN_vkGetPhysicalDeviceMemoryProperties get_phys_mem;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_phys_qf;
    PFN_vkEnumerateDeviceExtensionProperties enum_dext;
    PFN_vkGetPhysicalDeviceFormatProperties get_phys_fmt;
    PFN_vkCreateDevice create_dev;
    PFN_vkGetDeviceProcAddr gdpa;

    gvk_dev_entry_t dev;
    int has_dev;
} gvk_client_t;

static int gvk_send_resp(int fd, uint32_t op, int32_t status, const void *payload, uint32_t len) {
    gvk_msg_hdr_t hdr = {GVK_MAGIC, op, len, status};
    if (gvk_write_full(fd, &hdr, sizeof(hdr)) != 0) return -1;
    if (len > 0 && payload) {
        if (gvk_write_full(fd, payload, len) != 0) return -1;
    }
    return 0;
}

static void gvk_cleanup_device(gvk_client_t *c) {
    if (!c->has_dev) return;
    gvk_dev_entry_t *d = &c->dev;
    if (d->dev_wait_idle) d->dev_wait_idle(d->dev);
    for (uint32_t i = 0; i < MAX_OBJS; ++i) {
        if (d->imgs[i] && d->destroy_img) d->destroy_img(d->dev, d->imgs[i], NULL);
        if (d->bufs[i] && d->destroy_buf) d->destroy_buf(d->dev, d->bufs[i], NULL);
        if (d->mems[i] && d->free_mem) d->free_mem(d->dev, d->mems[i], NULL);
    }
    if (d->cmd_pool && d->destroy_cpool) d->destroy_cpool(d->dev, d->cmd_pool, NULL);
    if (d->destroy_dev) d->destroy_dev(d->dev, NULL);
    memset(d, 0, sizeof(*d));
    c->has_dev = 0;
}

static void gvk_cleanup_client(gvk_client_t *c) {
    gvk_cleanup_device(c);
    if (c->inst && c->destroy_inst) {
        c->destroy_inst(c->inst, NULL);
    }
    c->inst = NULL;
    c->phys = NULL;
}

static void gvk_load_instance_procs(gvk_client_t *c) {
    VkInstance I = c->inst;
    c->destroy_inst   = (PFN_vkDestroyInstance)g_host.pfn_gipa(I, "vkDestroyInstance");
    c->enum_phys      = (PFN_vkEnumeratePhysicalDevices)g_host.pfn_gipa(I, "vkEnumeratePhysicalDevices");
    c->get_phys_props = (PFN_vkGetPhysicalDeviceProperties)g_host.pfn_gipa(I, "vkGetPhysicalDeviceProperties");
    c->get_phys_feats = (PFN_vkGetPhysicalDeviceFeatures)g_host.pfn_gipa(I, "vkGetPhysicalDeviceFeatures");
    c->get_phys_mem   = (PFN_vkGetPhysicalDeviceMemoryProperties)g_host.pfn_gipa(I, "vkGetPhysicalDeviceMemoryProperties");
    c->get_phys_qf    = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)g_host.pfn_gipa(I, "vkGetPhysicalDeviceQueueFamilyProperties");
    c->enum_dext      = (PFN_vkEnumerateDeviceExtensionProperties)g_host.pfn_gipa(I, "vkEnumerateDeviceExtensionProperties");
    c->get_phys_fmt   = (PFN_vkGetPhysicalDeviceFormatProperties)g_host.pfn_gipa(I, "vkGetPhysicalDeviceFormatProperties");
    c->create_dev     = (PFN_vkCreateDevice)g_host.pfn_gipa(I, "vkCreateDevice");
    c->gdpa           = (PFN_vkGetDeviceProcAddr)g_host.pfn_gipa(I, "vkGetDeviceProcAddr");
}

static void gvk_load_device_procs(gvk_client_t *c) {
    gvk_dev_entry_t *d = &c->dev;
    VkDevice D = d->dev;
    PFN_vkGetDeviceProcAddr gdpa = c->gdpa;
    #define LOAD_D(field, name) d->field = gdpa ? (typeof(d->field))gdpa(D, name) : (typeof(d->field))g_host.pfn_gipa(c->inst, name)
    LOAD_D(destroy_dev, "vkDestroyDevice");
    LOAD_D(get_queue, "vkGetDeviceQueue");
    LOAD_D(queue_wait_idle, "vkQueueWaitIdle");
    LOAD_D(dev_wait_idle, "vkDeviceWaitIdle");
    LOAD_D(alloc_mem, "vkAllocateMemory");
    LOAD_D(free_mem, "vkFreeMemory");
    LOAD_D(map_mem, "vkMapMemory");
    LOAD_D(unmap_mem, "vkUnmapMemory");
    LOAD_D(create_buf, "vkCreateBuffer");
    LOAD_D(destroy_buf, "vkDestroyBuffer");
    LOAD_D(get_buf_req, "vkGetBufferMemoryRequirements");
    LOAD_D(bind_buf_mem, "vkBindBufferMemory");
    LOAD_D(create_img, "vkCreateImage");
    LOAD_D(destroy_img, "vkDestroyImage");
    LOAD_D(get_img_req, "vkGetImageMemoryRequirements");
    LOAD_D(bind_img_mem, "vkBindImageMemory");
    LOAD_D(create_cpool, "vkCreateCommandPool");
    LOAD_D(destroy_cpool, "vkDestroyCommandPool");
    LOAD_D(alloc_cbufs, "vkAllocateCommandBuffers");
    LOAD_D(free_cbufs, "vkFreeCommandBuffers");
    LOAD_D(begin_cbuf, "vkBeginCommandBuffer");
    LOAD_D(end_cbuf, "vkEndCommandBuffer");
    LOAD_D(queue_submit, "vkQueueSubmit");
    LOAD_D(cmd_barrier, "vkCmdPipelineBarrier");
    LOAD_D(cmd_clear_color, "vkCmdClearColorImage");
    LOAD_D(cmd_copy_img_to_buf, "vkCmdCopyImageToBuffer");
    LOAD_D(cmd_copy_buf, "vkCmdCopyBuffer");
    LOAD_D(cmd_fill_buf, "vkCmdFillBuffer");
    #undef LOAD_D
}

static uint64_t gvk_track_u64(uint64_t *arr, uint64_t val) {
    for (uint32_t i = 0; i < MAX_OBJS; ++i) {
        if (arr[i] == 0) { arr[i] = val; return val; }
    }
    return val;
}
static void gvk_untrack_u64(uint64_t *arr, uint64_t val) {
    for (uint32_t i = 0; i < MAX_OBJS; ++i) {
        if (arr[i] == val) { arr[i] = 0; return; }
    }
}

static int gvk_handle_msg(gvk_client_t *c, uint32_t op, const uint8_t *pay, uint32_t len) {
    switch (op) {
    case GVK_OP_HELLO: {
        gvk_hello_resp_t r;
        memset(&r, 0, sizeof(r));
        r.proto_version = GVK_PROTO_VERSION;
        uint32_t ver = (1u << 22) | (3u << 12);
        if (g_host.pfn_enum_ver) (void)g_host.pfn_enum_ver(&ver);
        r.api_version = ver;
        snprintf(r.device_name, sizeof(r.device_name), "Gunyah-VK Host");
        return gvk_send_resp(c->fd, op, VK_SUCCESS, &r, sizeof(r));
    }
    case GVK_OP_ENUM_INSTANCE_VERSION: {
        uint32_t ver = (1u << 22) | (3u << 12);
        VkResult rc = g_host.pfn_enum_ver ? g_host.pfn_enum_ver(&ver) : VK_SUCCESS;
        return gvk_send_resp(c->fd, op, rc, &ver, sizeof(ver));
    }
    case GVK_OP_ENUM_INSTANCE_EXTS: {
        uint32_t cnt = 0;
        if (g_host.pfn_enum_iext) (void)g_host.pfn_enum_iext(NULL, &cnt, NULL);
        if (cnt > 256) cnt = 256;
        VkExtensionPropertiesRaw *exts = cnt ? (VkExtensionPropertiesRaw *)calloc(cnt, sizeof(*exts)) : NULL;
        VkResult rc = VK_SUCCESS;
        if (cnt && exts) rc = g_host.pfn_enum_iext(NULL, &cnt, exts);
        int sr = gvk_send_resp(c->fd, op, rc, exts, cnt * (uint32_t)sizeof(*exts));
        free(exts);
        return sr;
    }
    case GVK_OP_CREATE_INSTANCE: {
        if (c->inst) gvk_cleanup_client(c);
        uint32_t api_ver = (1u << 22) | (3u << 12);
        if (len >= 4) memcpy(&api_ver, pay, 4);
        VkApplicationInfo ai;
        memset(&ai, 0, sizeof(ai));
        ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        ai.pApplicationName = "gunyah-guest";
        ai.pEngineName = "gunyah-vkd";
        ai.apiVersion = api_ver;
        VkInstanceCreateInfo ci;
        memset(&ci, 0, sizeof(ci));
        ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ci.pApplicationInfo = &ai;
        VkResult rc = g_host.pfn_create_inst(&ci, NULL, &c->inst);
        if (rc == VK_SUCCESS && c->inst) {
            gvk_load_instance_procs(c);
        }
        gvk_handle_msg_t out = {(uint64_t)(uintptr_t)c->inst};
        return gvk_send_resp(c->fd, op, rc, &out, sizeof(out));
    }
    case GVK_OP_DESTROY_INSTANCE: {
        gvk_cleanup_client(c);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, NULL, 0);
    }
    case GVK_OP_ENUM_PHYSICAL_DEVICES: {
        if (!c->inst || !c->enum_phys) return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        uint32_t cnt = 1;
        VkPhysicalDevice pd = NULL;
        VkResult rc = c->enum_phys(c->inst, &cnt, &pd);
        if (rc >= 0 && cnt >= 1 && pd) {
            c->phys = pd;
            gvk_handle_msg_t out = {(uint64_t)(uintptr_t)pd};
            return gvk_send_resp(c->fd, op, VK_SUCCESS, &out, sizeof(out));
        }
        return gvk_send_resp(c->fd, op, rc, NULL, 0);
    }
    case GVK_OP_GET_PHYS_PROPS: {
        if (!c->phys || !c->get_phys_props) return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        VkPhysicalDevicePropertiesRaw props;
        memset(&props, 0, sizeof(props));
        c->get_phys_props(c->phys, &props);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, &props, sizeof(props));
    }
    case GVK_OP_GET_PHYS_FEATURES: {
        if (!c->phys || !c->get_phys_feats) return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        VkPhysicalDeviceFeaturesRaw feats;
        memset(&feats, 0, sizeof(feats));
        c->get_phys_feats(c->phys, &feats);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, &feats, sizeof(feats));
    }
    case GVK_OP_GET_PHYS_MEM_PROPS: {
        if (!c->phys || !c->get_phys_mem) return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        VkPhysicalDeviceMemoryPropertiesRaw mp;
        memset(&mp, 0, sizeof(mp));
        c->get_phys_mem(c->phys, &mp);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, &mp, sizeof(mp));
    }
    case GVK_OP_GET_PHYS_QUEUE_FAMILIES: {
        if (!c->phys || !c->get_phys_qf) return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        uint32_t cnt = 0;
        c->get_phys_qf(c->phys, &cnt, NULL);
        if (cnt > 16) cnt = 16;
        VkQueueFamilyPropertiesRaw qfs[16];
        memset(qfs, 0, sizeof(qfs));
        if (cnt > 0) c->get_phys_qf(c->phys, &cnt, qfs);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, qfs, cnt * (uint32_t)sizeof(qfs[0]));
    }
    case GVK_OP_ENUM_DEVICE_EXTS: {
        if (!c->phys || !c->enum_dext) return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        uint32_t cnt = 0;
        (void)c->enum_dext(c->phys, NULL, &cnt, NULL);
        if (cnt > 512) cnt = 512;
        VkExtensionPropertiesRaw *exts = cnt ? (VkExtensionPropertiesRaw *)calloc(cnt, sizeof(*exts)) : NULL;
        VkResult rc = VK_SUCCESS;
        if (cnt && exts) rc = c->enum_dext(c->phys, NULL, &cnt, exts);
        int sr = gvk_send_resp(c->fd, op, rc, exts, cnt * (uint32_t)sizeof(*exts));
        free(exts);
        return sr;
    }
    case GVK_OP_GET_PHYS_FORMAT_PROPS: {
        if (!c->phys || !c->get_phys_fmt || len < 4) return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        uint32_t fmt = 0;
        memcpy(&fmt, pay, 4);
        VkFormatPropertiesRaw fp;
        memset(&fp, 0, sizeof(fp));
        c->get_phys_fmt(c->phys, fmt, &fp);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, &fp, sizeof(fp));
    }
    case GVK_OP_CREATE_DEVICE: {
        if (!c->phys || !c->create_dev) return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        if (c->has_dev) gvk_cleanup_device(c);
        uint32_t qf = 0;
        if (len >= 4) memcpy(&qf, pay, 4);
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci;
        memset(&qci, 0, sizeof(qci));
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = qf;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;

        VkDeviceCreateInfo dci;
        memset(&dci, 0, sizeof(dci));
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;

        VkResult rc = c->create_dev(c->phys, &dci, NULL, &c->dev.dev);
        if (rc == VK_SUCCESS && c->dev.dev) {
            c->has_dev = 1;
            gvk_load_device_procs(c);
            if (c->dev.create_cpool) {
                VkCommandPoolCreateInfo cpci = {
                    VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                    VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, qf
                };
                (void)c->dev.create_cpool(c->dev.dev, &cpci, NULL, &c->dev.cmd_pool);
            }
        }
        gvk_handle_msg_t out = {(uint64_t)(uintptr_t)c->dev.dev};
        return gvk_send_resp(c->fd, op, rc, &out, sizeof(out));
    }
    case GVK_OP_DESTROY_DEVICE: {
        gvk_cleanup_device(c);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, NULL, 0);
    }
    case GVK_OP_GET_DEVICE_QUEUE: {
        if (!c->has_dev || len < sizeof(gvk_get_queue_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_get_queue_req_t req;
        memcpy(&req, pay, sizeof(req));
        VkQueue q = NULL;
        c->dev.get_queue(c->dev.dev, req.queue_family_index, req.queue_index, &q);
        gvk_handle_msg_t out = {(uint64_t)(uintptr_t)q};
        return gvk_send_resp(c->fd, op, VK_SUCCESS, &out, sizeof(out));
    }
    case GVK_OP_QUEUE_WAIT_IDLE: {
        if (!c->has_dev || len < sizeof(gvk_handle_msg_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_handle_msg_t req;
        memcpy(&req, pay, sizeof(req));
        VkResult rc = c->dev.queue_wait_idle((VkQueue)(uintptr_t)req.handle);
        return gvk_send_resp(c->fd, op, rc, NULL, 0);
    }
    case GVK_OP_DEVICE_WAIT_IDLE: {
        if (!c->has_dev) return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        VkResult rc = c->dev.dev_wait_idle(c->dev.dev);
        return gvk_send_resp(c->fd, op, rc, NULL, 0);
    }
    case GVK_OP_ALLOC_MEMORY: {
        if (!c->has_dev || len < sizeof(gvk_alloc_mem_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_alloc_mem_req_t req;
        memcpy(&req, pay, sizeof(req));
        VkMemoryAllocateInfo mai = {
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, req.memory_type_index
        };
        VkDeviceMemory mem = 0;
        VkResult rc = c->dev.alloc_mem(c->dev.dev, &mai, NULL, &mem);
        if (rc == VK_SUCCESS && mem) gvk_track_u64(c->dev.mems, mem);
        gvk_handle_msg_t out = {mem};
        return gvk_send_resp(c->fd, op, rc, &out, sizeof(out));
    }
    case GVK_OP_FREE_MEMORY: {
        if (!c->has_dev || len < sizeof(gvk_dev_obj_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_dev_obj_req_t req;
        memcpy(&req, pay, sizeof(req));
        gvk_untrack_u64(c->dev.mems, req.obj);
        c->dev.free_mem(c->dev.dev, req.obj, NULL);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, NULL, 0);
    }
    case GVK_OP_WRITE_MEMORY: {
        if (!c->has_dev || len < sizeof(gvk_mem_rw_hdr_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_mem_rw_hdr_t req;
        memcpy(&req, pay, sizeof(req));
        if (len < sizeof(req) + req.size)
            return gvk_send_resp(c->fd, op, VK_ERROR_OUT_OF_HOST_MEMORY, NULL, 0);
        void *mapped = NULL;
        VkResult rc = c->dev.map_mem(c->dev.dev, req.memory, req.offset, req.size, 0, &mapped);
        if (rc == VK_SUCCESS && mapped) {
            memcpy(mapped, pay + sizeof(req), (size_t)req.size);
            c->dev.unmap_mem(c->dev.dev, req.memory);
        }
        return gvk_send_resp(c->fd, op, rc, NULL, 0);
    }
    case GVK_OP_READ_MEMORY: {
        if (!c->has_dev || len < sizeof(gvk_mem_rw_hdr_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_mem_rw_hdr_t req;
        memcpy(&req, pay, sizeof(req));
        if (req.size > GVK_MAX_PAYLOAD)
            return gvk_send_resp(c->fd, op, VK_ERROR_OUT_OF_HOST_MEMORY, NULL, 0);
        void *mapped = NULL;
        VkResult rc = c->dev.map_mem(c->dev.dev, req.memory, req.offset, req.size, 0, &mapped);
        if (rc != VK_SUCCESS || !mapped) {
            return gvk_send_resp(c->fd, op, rc, NULL, 0);
        }
        uint8_t *tmp = (uint8_t *)malloc((size_t)req.size);
        if (!tmp) {
            c->dev.unmap_mem(c->dev.dev, req.memory);
            return gvk_send_resp(c->fd, op, VK_ERROR_OUT_OF_HOST_MEMORY, NULL, 0);
        }
        memcpy(tmp, mapped, (size_t)req.size);
        c->dev.unmap_mem(c->dev.dev, req.memory);
        int sr = gvk_send_resp(c->fd, op, VK_SUCCESS, tmp, (uint32_t)req.size);
        free(tmp);
        return sr;
    }
    case GVK_OP_CREATE_BUFFER: {
        if (!c->has_dev || len < sizeof(gvk_create_buf_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_create_buf_req_t req;
        memcpy(&req, pay, sizeof(req));
        VkBufferCreateInfo bci;
        memset(&bci, 0, sizeof(bci));
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = req.size;
        bci.usage = req.usage;
        bci.sharingMode = req.sharing_mode;
        VkBuffer buf = 0;
        VkResult rc = c->dev.create_buf(c->dev.dev, &bci, NULL, &buf);
        if (rc == VK_SUCCESS && buf) gvk_track_u64(c->dev.bufs, buf);
        gvk_handle_msg_t out = {buf};
        return gvk_send_resp(c->fd, op, rc, &out, sizeof(out));
    }
    case GVK_OP_DESTROY_BUFFER: {
        if (!c->has_dev || len < sizeof(gvk_dev_obj_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_dev_obj_req_t req;
        memcpy(&req, pay, sizeof(req));
        gvk_untrack_u64(c->dev.bufs, req.obj);
        c->dev.destroy_buf(c->dev.dev, req.obj, NULL);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, NULL, 0);
    }
    case GVK_OP_GET_BUF_MEM_REQ: {
        if (!c->has_dev || len < sizeof(gvk_dev_obj_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_dev_obj_req_t req;
        memcpy(&req, pay, sizeof(req));
        VkMemoryRequirementsRaw mr;
        memset(&mr, 0, sizeof(mr));
        c->dev.get_buf_req(c->dev.dev, req.obj, &mr);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, &mr, sizeof(mr));
    }
    case GVK_OP_BIND_BUF_MEM: {
        if (!c->has_dev || len < sizeof(gvk_bind_mem_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_bind_mem_req_t req;
        memcpy(&req, pay, sizeof(req));
        VkResult rc = c->dev.bind_buf_mem(c->dev.dev, req.obj, req.memory, req.offset);
        return gvk_send_resp(c->fd, op, rc, NULL, 0);
    }
    case GVK_OP_CREATE_IMAGE: {
        if (!c->has_dev || len < sizeof(gvk_create_img_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_create_img_req_t req;
        memcpy(&req, pay, sizeof(req));
        VkImageCreateInfo ici;
        memset(&ici, 0, sizeof(ici));
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = req.image_type;
        ici.format = req.format;
        ici.extent.width = req.width;
        ici.extent.height = req.height;
        ici.extent.depth = req.depth;
        ici.mipLevels = req.mip_levels;
        ici.arrayLayers = req.array_layers;
        ici.samples = req.samples;
        ici.tiling = req.tiling;
        ici.usage = req.usage;
        ici.sharingMode = req.sharing_mode;
        ici.initialLayout = req.initial_layout;
        VkImage img = 0;
        VkResult rc = c->dev.create_img(c->dev.dev, &ici, NULL, &img);
        if (rc == VK_SUCCESS && img) gvk_track_u64(c->dev.imgs, img);
        gvk_handle_msg_t out = {img};
        return gvk_send_resp(c->fd, op, rc, &out, sizeof(out));
    }
    case GVK_OP_DESTROY_IMAGE: {
        if (!c->has_dev || len < sizeof(gvk_dev_obj_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_dev_obj_req_t req;
        memcpy(&req, pay, sizeof(req));
        gvk_untrack_u64(c->dev.imgs, req.obj);
        c->dev.destroy_img(c->dev.dev, req.obj, NULL);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, NULL, 0);
    }
    case GVK_OP_GET_IMG_MEM_REQ: {
        if (!c->has_dev || len < sizeof(gvk_dev_obj_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_dev_obj_req_t req;
        memcpy(&req, pay, sizeof(req));
        VkMemoryRequirementsRaw mr;
        memset(&mr, 0, sizeof(mr));
        c->dev.get_img_req(c->dev.dev, req.obj, &mr);
        return gvk_send_resp(c->fd, op, VK_SUCCESS, &mr, sizeof(mr));
    }
    case GVK_OP_BIND_IMG_MEM: {
        if (!c->has_dev || len < sizeof(gvk_bind_mem_req_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_bind_mem_req_t req;
        memcpy(&req, pay, sizeof(req));
        VkResult rc = c->dev.bind_img_mem(c->dev.dev, req.obj, req.memory, req.offset);
        return gvk_send_resp(c->fd, op, rc, NULL, 0);
    }
    case GVK_OP_SUBMIT_CMDS: {
        if (!c->has_dev || !c->dev.cmd_pool || len < sizeof(gvk_submit_hdr_t))
            return gvk_send_resp(c->fd, op, VK_ERROR_INITIALIZATION_FAILED, NULL, 0);
        gvk_submit_hdr_t sh;
        memcpy(&sh, pay, sizeof(sh));
        VkCommandBufferAllocateInfo cbai = {
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
            c->dev.cmd_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1
        };
        VkCommandBuffer cb = NULL;
        VkResult rc = c->dev.alloc_cbufs(c->dev.dev, &cbai, &cb);
        if (rc != VK_SUCCESS || !cb) return gvk_send_resp(c->fd, op, rc, NULL, 0);

        VkCommandBufferBeginInfo bi = {
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
            VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL
        };
        rc = c->dev.begin_cbuf(cb, &bi);
        if (rc == VK_SUCCESS) {
            size_t off = sizeof(sh);
            while (off + sizeof(gvk_cmd_hdr_t) <= len) {
                gvk_cmd_hdr_t ch;
                memcpy(&ch, pay + off, sizeof(ch));
                if (ch.size < sizeof(ch) || off + ch.size > len) break;
                switch (ch.op) {
                case GVK_CMD_PIPELINE_BARRIER_IMAGE:
                    if (ch.size >= sizeof(gvk_cmd_barrier_img_t) && c->dev.cmd_barrier) {
                        gvk_cmd_barrier_img_t b;
                        memcpy(&b, pay + off, sizeof(b));
                        VkImageMemoryBarrier imb;
                        memset(&imb, 0, sizeof(imb));
                        imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                        imb.srcAccessMask = b.src_access;
                        imb.dstAccessMask = b.dst_access;
                        imb.oldLayout = b.old_layout;
                        imb.newLayout = b.new_layout;
                        imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        imb.image = b.image;
                        imb.subresourceRange.aspectMask = b.aspect_mask;
                        imb.subresourceRange.baseMipLevel = b.base_mip;
                        imb.subresourceRange.levelCount = b.level_count;
                        imb.subresourceRange.baseArrayLayer = b.base_layer;
                        imb.subresourceRange.layerCount = b.layer_count;
                        c->dev.cmd_barrier(cb, b.src_stage, b.dst_stage, 0,
                                           0, NULL, 0, NULL, 1, &imb);
                    }
                    break;
                case GVK_CMD_CLEAR_COLOR_IMAGE:
                    if (ch.size >= sizeof(gvk_cmd_clear_color_t) && c->dev.cmd_clear_color) {
                        gvk_cmd_clear_color_t cc;
                        memcpy(&cc, pay + off, sizeof(cc));
                        VkClearColorValue val;
                        memcpy(val.float32, cc.color, sizeof(val.float32));
                        VkImageSubresourceRange rng = {
                            cc.aspect_mask, cc.base_mip, cc.level_count,
                            cc.base_layer, cc.layer_count
                        };
                        c->dev.cmd_clear_color(cb, cc.image, cc.layout, &val, 1, &rng);
                    }
                    break;
                case GVK_CMD_COPY_IMAGE_TO_BUFFER:
                    if (ch.size >= sizeof(gvk_cmd_copy_img_to_buf_t) && c->dev.cmd_copy_img_to_buf) {
                        gvk_cmd_copy_img_to_buf_t cp;
                        memcpy(&cp, pay + off, sizeof(cp));
                        VkBufferImageCopy reg;
                        memset(&reg, 0, sizeof(reg));
                        reg.bufferOffset = cp.buffer_offset;
                        reg.bufferRowLength = cp.buffer_row_length;
                        reg.bufferImageHeight = cp.buffer_image_height;
                        reg.imageSubresource.aspectMask = cp.aspect_mask;
                        reg.imageSubresource.mipLevel = cp.mip_level;
                        reg.imageSubresource.baseArrayLayer = cp.base_layer;
                        reg.imageSubresource.layerCount = cp.layer_count;
                        reg.imageOffset.x = cp.off_x;
                        reg.imageOffset.y = cp.off_y;
                        reg.imageOffset.z = cp.off_z;
                        reg.imageExtent.width = cp.ext_w;
                        reg.imageExtent.height = cp.ext_h;
                        reg.imageExtent.depth = cp.ext_d;
                        c->dev.cmd_copy_img_to_buf(cb, cp.src_image, cp.src_layout,
                                                   cp.dst_buffer, 1, &reg);
                    }
                    break;
                case GVK_CMD_COPY_BUFFER:
                    if (ch.size >= sizeof(gvk_cmd_copy_buf_t) && c->dev.cmd_copy_buf) {
                        gvk_cmd_copy_buf_t cp;
                        memcpy(&cp, pay + off, sizeof(cp));
                        VkBufferCopy reg = {cp.src_offset, cp.dst_offset, cp.size};
                        c->dev.cmd_copy_buf(cb, cp.src_buffer, cp.dst_buffer, 1, &reg);
                    }
                    break;
                case GVK_CMD_FILL_BUFFER:
                    if (ch.size >= sizeof(gvk_cmd_fill_buf_t) && c->dev.cmd_fill_buf) {
                        gvk_cmd_fill_buf_t fl;
                        memcpy(&fl, pay + off, sizeof(fl));
                        c->dev.cmd_fill_buf(cb, fl.dst_buffer, fl.dst_offset, fl.size, fl.data);
                    }
                    break;
                default:
                    break;
                }
                off += ch.size;
            }
            rc = c->dev.end_cbuf(cb);
        }
        if (rc == VK_SUCCESS) {
            VkSubmitInfo si;
            memset(&si, 0, sizeof(si));
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cb;
            VkQueue q = (VkQueue)(uintptr_t)sh.queue;
            rc = c->dev.queue_submit(q, 1, &si, 0);
            if (rc == VK_SUCCESS && c->dev.queue_wait_idle) {
                rc = c->dev.queue_wait_idle(q);
            }
        }
        if (c->dev.free_cbufs) c->dev.free_cbufs(c->dev.dev, c->dev.cmd_pool, 1, &cb);
        return gvk_send_resp(c->fd, op, rc, NULL, 0);
    }
    default:
        return gvk_send_resp(c->fd, op, VK_ERROR_EXTENSION_NOT_PRESENT, NULL, 0);
    }
}

static void *gvk_client_thread(void *arg) {
    int fd = *(int *)arg;
    free(arg);
    gvk_client_t c;
    memset(&c, 0, sizeof(c));
    c.fd = fd;

    int dbg = getenv("GUNYAH_VKD_DEBUG") != NULL;
    if (dbg) { fprintf(stderr, "[gunyah-vkd] client fd=%d connected\n", fd); fflush(stderr); }

    while (!g_stop) {
        gvk_msg_hdr_t hdr;
        if (gvk_read_full(fd, &hdr, sizeof(hdr)) != 0) break;
        if (hdr.magic != GVK_MAGIC || hdr.payload_len > GVK_MAX_PAYLOAD) break;
        uint8_t *pay = NULL;
        if (hdr.payload_len > 0) {
            pay = (uint8_t *)malloc(hdr.payload_len);
            if (!pay || gvk_read_full(fd, pay, hdr.payload_len) != 0) {
                free(pay);
                break;
            }
        }
        if (dbg) { fprintf(stderr, "[gunyah-vkd] fd=%d op=%u len=%u ->\n", fd, hdr.opcode, hdr.payload_len); fflush(stderr); }
        int rc = gvk_handle_msg(&c, hdr.opcode, pay, hdr.payload_len);
        if (dbg) { fprintf(stderr, "[gunyah-vkd] fd=%d op=%u done rc=%d\n", fd, hdr.opcode, rc); fflush(stderr); }
        free(pay);
        if (rc != 0) break;
    }

    if (dbg) { fprintf(stderr, "[gunyah-vkd] client fd=%d closed\n", fd); fflush(stderr); }

    gvk_cleanup_client(&c);
    close(fd);
    return NULL;
}

static int gvk_probe_self(void) {
    uint32_t ver = 0;
    if (g_host.pfn_enum_ver) (void)g_host.pfn_enum_ver(&ver);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "probe", 1, "gunyah-vkd", 1, ver};
    VkInstanceCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &ai;
    VkInstance inst = NULL;
    VkResult rc = g_host.pfn_create_inst(&ci, NULL, &inst);
    if (rc != VK_SUCCESS || !inst) {
        fprintf(stderr, "[gunyah-vkd] probe vkCreateInstance failed: %d\n", rc);
        return 1;
    }
    gvk_client_t c;
    memset(&c, 0, sizeof(c));
    c.inst = inst;
    gvk_load_instance_procs(&c);
    uint32_t cnt = 1;
    VkPhysicalDevice pd = NULL;
    rc = c.enum_phys(inst, &cnt, &pd);
    if (rc < 0 || cnt == 0 || !pd) {
        fprintf(stderr, "[gunyah-vkd] probe no physical devices (rc=%d)\n", rc);
        gvk_cleanup_client(&c);
        return 1;
    }
    VkPhysicalDevicePropertiesRaw props;
    memset(&props, 0, sizeof(props));
    c.get_phys_props(pd, &props);
    uint32_t apiVer = 0, vendorId = 0, devId = 0;
    memcpy(&apiVer, props.raw + 0, 4);
    memcpy(&vendorId, props.raw + 8, 4);
    memcpy(&devId, props.raw + 12, 4);
    const char *devName = (const char *)(props.raw + 20);
    printf("[gunyah-vkd] PROBE OK: %s (vendor=0x%04x device=0x%08x Vulkan %u.%u.%u)\n",
           devName, vendorId, devId,
           (apiVer >> 22) & 0x7fu, (apiVer >> 12) & 0x3ffu, apiVer & 0xfffu);
    gvk_cleanup_client(&c);
    return 0;
}

int main(int argc, char **argv) {
    const char *sock_path = GVK_DEFAULT_SOCK;
    int do_probe = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--version") == 0) {
            printf("gunyah-vkd 0.1.0 (Vulkan-over-VSOCK host daemon / TurnipDarwinWSI)\n");
            return 0;
        } else if (strcmp(argv[i], "--probe") == 0) {
            do_probe = 1;
        } else if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        }
    }

    if (gvk_host_load() != 0) return 1;
    if (do_probe) return gvk_probe_self();

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    unlink(sock_path);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, sock_path, sizeof(sa.sun_path) - 1);
    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        perror("bind"); close(srv); return 1;
    }
    chmod(sock_path, 0666);
    if (listen(srv, 16) < 0) {
        perror("listen"); close(srv); unlink(sock_path); return 1;
    }
    fprintf(stderr, "[gunyah-vkd] listening on %s (ready for Guest AF_VSOCK port %u)\n",
            sock_path, GVK_VSOCK_PORT);

    while (!g_stop) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int *pfd = (int *)malloc(sizeof(int));
        if (!pfd) { close(cfd); continue; }
        *pfd = cfd;
        pthread_t tid;
        if (pthread_create(&tid, NULL, gvk_client_thread, pfd) == 0) {
            pthread_detach(tid);
        } else {
            free(pfd);
            close(cfd);
        }
    }

    close(srv);
    unlink(sock_path);
    return 0;
}
