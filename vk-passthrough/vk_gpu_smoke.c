// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standard Linux Vulkan GPU smoke test (linked against official -lvulkan).
// Runs inside Alpine Linux 6.12 Guest -> libvulkan_gunyah.so -> AF_VSOCK ->
// macOS gunyah-vkd -> TurnipDarwinWSI -> real Adreno 732 GPU (Vulkan 1.4.354).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *mp,
                              uint32_t type_bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) &&
            (mp->memoryTypes[i].propertyFlags & req) == req) {
            return i;
        }
    }
    return 0;
}

int main(void) {
    VkApplicationInfo ai = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vk_gpu_smoke",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &ai,
    };
    VkInstance inst = VK_NULL_HANDLE;
    VkResult rc = vkCreateInstance(&ici, NULL, &inst);
    if (rc != VK_SUCCESS) { fprintf(stderr, "vkCreateInstance failed: %d\n", rc); return 1; }

    uint32_t count = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    rc = vkEnumeratePhysicalDevices(inst, &count, &phys);
    if (rc < 0 || count == 0) { fprintf(stderr, "no physical devices: %d\n", rc); return 1; }

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    printf("[vk_gpu_smoke] GPU: %s (vendor=0x%04x device=0x%08x Vulkan %u.%u.%u heap0=%llu MiB)\n",
           props.deviceName, props.vendorID, props.deviceID,
           VK_API_VERSION_MAJOR(props.apiVersion),
           VK_API_VERSION_MINOR(props.apiVersion),
           VK_API_VERSION_PATCH(props.apiVersion),
           (unsigned long long)(mp.memoryHeaps[0].size / (1024ULL * 1024ULL)));

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    VkDevice dev = VK_NULL_HANDLE;
    rc = vkCreateDevice(phys, &dci, NULL, &dev);
    if (rc != VK_SUCCESS) { fprintf(stderr, "vkCreateDevice failed: %d\n", rc); return 1; }

    VkQueue q = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &q);

    const uint32_t W = 64, H = 64;
    const VkDeviceSize bufSize = (VkDeviceSize)W * H * 4;

    // 1. Create 64x64 BGRA8 GPU Image
    VkImageCreateInfo imgci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM,
        .extent = {W, H, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = VK_NULL_HANDLE;
    rc = vkCreateImage(dev, &imgci, NULL, &img);
    if (rc != VK_SUCCESS) { fprintf(stderr, "vkCreateImage failed: %d\n", rc); return 1; }
    VkMemoryRequirements imgReq;
    vkGetImageMemoryRequirements(dev, img, &imgReq);
    VkMemoryAllocateInfo imgMai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = imgReq.size,
        .memoryTypeIndex = find_mem_type(&mp, imgReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    VkDeviceMemory imgMem = VK_NULL_HANDLE;
    rc = vkAllocateMemory(dev, &imgMai, NULL, &imgMem);
    if (rc != VK_SUCCESS) { fprintf(stderr, "vkAllocateMemory(img) failed: %d\n", rc); return 1; }
    rc = vkBindImageMemory(dev, img, imgMem, 0);
    if (rc != VK_SUCCESS) { fprintf(stderr, "vkBindImageMemory failed: %d\n", rc); return 1; }

    // 2. Create host-visible readback buffer
    VkBufferCreateInfo bufci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bufSize,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    rc = vkCreateBuffer(dev, &bufci, NULL, &buf);
    if (rc != VK_SUCCESS) { fprintf(stderr, "vkCreateBuffer failed: %d\n", rc); return 1; }
    VkMemoryRequirements bufReq;
    vkGetBufferMemoryRequirements(dev, buf, &bufReq);
    VkMemoryAllocateInfo bufMai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = bufReq.size,
        .memoryTypeIndex = find_mem_type(&mp, bufReq.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
    };
    VkDeviceMemory bufMem = VK_NULL_HANDLE;
    rc = vkAllocateMemory(dev, &bufMai, NULL, &bufMem);
    if (rc != VK_SUCCESS) { fprintf(stderr, "vkAllocateMemory(buf) failed: %d\n", rc); return 1; }
    rc = vkBindBufferMemory(dev, buf, bufMem, 0);
    if (rc != VK_SUCCESS) { fprintf(stderr, "vkBindBufferMemory failed: %d\n", rc); return 1; }

    // 3. Record ClearColorImage (R=32, G=128, B=224, A=255 -> BGRA 0xFF2080E0) + CopyImageToBuffer
    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = 0,
    };
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(dev, &cpci, NULL, &pool);
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(cb, &bi);

    VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b1 = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = rng,
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &b1);

    VkClearColorValue color = {.float32 = {32.0f / 255.0f, 128.0f / 255.0f, 224.0f / 255.0f, 1.0f}};
    vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &rng);

    VkImageMemoryBarrier b2 = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = rng,
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &b2);

    VkBufferImageCopy reg = {
        .bufferOffset = 0,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageOffset = {0, 0, 0},
        .imageExtent = {W, H, 1},
    };
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &reg);
    vkEndCommandBuffer(cb);

    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };
    rc = vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    if (rc != VK_SUCCESS) { fprintf(stderr, "vkQueueSubmit failed: %d\n", rc); return 1; }
    vkQueueWaitIdle(q);

    uint32_t *px = NULL;
    rc = vkMapMemory(dev, bufMem, 0, bufSize, 0, (void **)&px);
    if (rc != VK_SUCCESS || !px) { fprintf(stderr, "vkMapMemory failed: %d\n", rc); return 1; }
    uint32_t p0 = px[0], pmid = px[(H / 2) * W + (W / 2)], pend = px[W * H - 1];
    vkUnmapMemory(dev, bufMem);

    int ok = (p0 == 0xff2080e0u && pmid == 0xff2080e0u && pend == 0xff2080e0u);
    printf("[vk_gpu_smoke] READBACK px[0]=0x%08x px[mid]=0x%08x px[end]=0x%08x -> %s\n",
           p0, pmid, pend, ok ? "EXACT_ADRENO732_GPU_MATCH!" : "MISMATCH");

    vkFreeCommandBuffers(dev, pool, 1, &cb);
    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyBuffer(dev, buf, NULL);
    vkFreeMemory(dev, bufMem, NULL);
    vkDestroyImage(dev, img, NULL);
    vkFreeMemory(dev, imgMem, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return ok ? 0 : 1;
}
