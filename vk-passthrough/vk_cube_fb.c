// SPDX-License-Identifier: BSD-2-Clause-Patent
// vk_cube_fb — Real-time hardware-accelerated 3D rotating shaded cube demo for
// Alpine Linux Guest on UniXNU-Gunyah (Vulkan -> Gunyah-VK -> TurnipDarwinWSI -> Adreno 732).
// Renders on real Adreno 732 hardware and presents live frames directly to /dev/fb0
// (visible inside the native macOS gunyah-gui window) or saves a verification PPM.
//
// Usage:
//   vk_cube_fb                     # Interactive real-time 3D cube on /dev/fb0 (Ctrl-C to exit)
//   vk_cube_fb --frames 60         # Render 60 frames and print average FPS
//   vk_cube_fb --frames 3 --ppm /tmp/cube.ppm  # Render 3 frames & save PPM
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "vk_cube_shaders.h"

static volatile sig_atomic_t g_quit = 0;
static void on_sig(int s) { (void)s; g_quit = 1; }

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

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

static void mat4_mul(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int c = 0; c < 4; ++c) {
        for (int row = 0; row < 4; ++row) {
            r[c * 4 + row] = a[0 * 4 + row] * b[c * 4 + 0]
                           + a[1 * 4 + row] * b[c * 4 + 1]
                           + a[2 * 4 + row] * b[c * 4 + 2]
                           + a[3 * 4 + row] * b[c * 4 + 3];
        }
    }
    memcpy(out, r, sizeof(r));
}

static void mat4_perspective_vk(float out[16], float fovy, float aspect, float zn, float zf) {
    memset(out, 0, 64);
    float f = 1.0f / tanf(fovy * 0.5f);
    out[0]  = f / aspect;
    out[5]  = -f; /* Vulkan NDC Y-down */
    out[10] = zf / (zn - zf);
    out[11] = -1.0f;
    out[14] = (zf * zn) / (zn - zf);
}

static void mat4_model_rot(float out[16], float ax, float ay) {
    float cx = cosf(ax), sx = sinf(ax);
    float cy = cosf(ay), sy = sinf(ay);
    float rx[16] = {
        1, 0, 0, 0,
        0, cx, sx, 0,
        0, -sx, cx, 0,
        0, 0, 0, 1
    };
    float ry[16] = {
        cy, 0, -sy, 0,
        0, 1, 0, 0,
        sy, 0, cy, 0,
        0, 0, 0, 1
    };
    mat4_mul(out, ry, rx);
}

int main(int argc, char **argv) {
    uint32_t rw = 384, rh = 288;
    int max_frames = 0; // 0 = run until Ctrl-C
    const char *ppm_path = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) rw = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) rh = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) max_frames = atoi(argv[++i]);
        else if (strcmp(argv[i], "--ppm") == 0 && i + 1 < argc) ppm_path = argv[++i];
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int fb_fd = open("/dev/fb0", O_RDWR);
    uint8_t *fb_map = NULL;
    uint32_t fb_w = 0, fb_h = 0, fb_stride = 0;
    size_t fb_bytes = 0;
    if (fb_fd >= 0) {
        FILE *f = fopen("/sys/class/graphics/fb0/virtual_size", "r");
        if (f) {
            if (fscanf(f, "%u,%u", &fb_w, &fb_h) != 2) { fb_w = 0; fb_h = 0; }
            fclose(f);
        }
        f = fopen("/sys/class/graphics/fb0/stride", "r");
        if (f) {
            if (fscanf(f, "%u", &fb_stride) != 1) fb_stride = fb_w * 4u;
            fclose(f);
        }
        if (fb_w > 0 && fb_h > 0) {
            if (fb_stride == 0) fb_stride = fb_w * 4u;
            fb_bytes = (size_t)fb_stride * fb_h;
            fb_map = (uint8_t *)mmap(NULL, fb_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
            if (fb_map == MAP_FAILED) fb_map = NULL;
        }
    }

    VkApplicationInfo ai = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vk_cube_fb",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai};
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) {
        fprintf(stderr, "vk_cube_fb: vkCreateInstance failed (is gunyah-vkd running?)\n");
        return 1;
    }
    uint32_t cnt = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    if (vkEnumeratePhysicalDevices(inst, &cnt, &phys) < 0 || cnt == 0) {
        fprintf(stderr, "vk_cube_fb: no Vulkan GPU found\n");
        return 1;
    }
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceProperties(phys, &props);
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    printf("[vk_cube_fb] Hardware 3D GPU: %s (Vulkan %u.%u.%u) render=%ux%u fb=%ux%u\n",
           props.deviceName,
           VK_API_VERSION_MAJOR(props.apiVersion),
           VK_API_VERSION_MINOR(props.apiVersion),
           VK_API_VERSION_PATCH(props.apiVersion),
           rw, rh, fb_w, fb_h);
    fflush(stdout);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
    };
    VkDevice dev = VK_NULL_HANDLE;
    if (vkCreateDevice(phys, &dci, NULL, &dev) != VK_SUCCESS) {
        fprintf(stderr, "vk_cube_fb: vkCreateDevice failed\n");
        return 1;
    }
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    const VkDeviceSize frameBytes = (VkDeviceSize)rw * rh * 4;
    VkImageCreateInfo imgci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM,
        .extent = {rw, rh, 1},
        .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = VK_NULL_HANDLE;
    vkCreateImage(dev, &imgci, NULL, &img);
    VkMemoryRequirements imgReq;
    vkGetImageMemoryRequirements(dev, img, &imgReq);
    VkMemoryAllocateInfo imgMai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = imgReq.size,
        .memoryTypeIndex = find_mem_type(&mp, imgReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    VkDeviceMemory imgMem = VK_NULL_HANDLE;
    vkAllocateMemory(dev, &imgMai, NULL, &imgMem);
    vkBindImageMemory(dev, img, imgMem, 0);

    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkImageView imgView = VK_NULL_HANDLE;
    vkCreateImageView(dev, &ivci, NULL, &imgView);

    VkBufferCreateInfo bufci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = frameBytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer rbBuf = VK_NULL_HANDLE;
    vkCreateBuffer(dev, &bufci, NULL, &rbBuf);
    VkMemoryRequirements bufReq;
    vkGetBufferMemoryRequirements(dev, rbBuf, &bufReq);
    VkMemoryAllocateInfo bufMai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = bufReq.size,
        .memoryTypeIndex = find_mem_type(&mp, bufReq.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
    };
    VkDeviceMemory rbMem = VK_NULL_HANDLE;
    vkAllocateMemory(dev, &bufMai, NULL, &rbMem);
    vkBindBufferMemory(dev, rbBuf, rbMem, 0);

    VkShaderModuleCreateInfo vsci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(k_cube_vert_spv), .pCode = k_cube_vert_spv,
    };
    VkShaderModuleCreateInfo fsci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(k_cube_frag_spv), .pCode = k_cube_frag_spv,
    };
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &vsci, NULL, &vs) != VK_SUCCESS ||
        vkCreateShaderModule(dev, &fsci, NULL, &fs) != VK_SUCCESS) {
        fprintf(stderr, "vk_cube_fb: vkCreateShaderModule failed\n");
        return 1;
    }

    VkAttachmentDescription att = {
        .format = VK_FORMAT_B8G8R8A8_UNORM,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    };
    VkAttachmentReference attRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &attRef,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &att,
        .subpassCount = 1, .pSubpasses = &subpass,
    };
    VkRenderPass rp = VK_NULL_HANDLE;
    vkCreateRenderPass(dev, &rpci, NULL, &rp);

    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &imgView,
        .width = rw, .height = rh, .layers = 1,
    };
    VkFramebuffer fb = VK_NULL_HANDLE;
    vkCreateFramebuffer(dev, &fbci, NULL, &fb);

    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 128};
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    vkCreatePipelineLayout(dev, &plci, NULL, &pl);

    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"},
    };
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkViewport vp = {0, 0, (float)rw, (float)rh, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {rw, rh}};
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_BACK_BIT,
        .frontFace = VK_FRONT_FACE_CLOCKWISE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xFu};
    VkPipelineColorBlendStateCreateInfo cbs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba,
    };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pColorBlendState = &cbs,
        .layout = pl, .renderPass = rp, .subpass = 0,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe) != VK_SUCCESS) {
        fprintf(stderr, "vk_cube_fb: vkCreateGraphicsPipelines failed\n");
        return 1;
    }

    VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0};
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(dev, &cpci, NULL, &pool);
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    float proj[16], view[16];
    mat4_perspective_vk(proj, 0.85f, (float)rw / (float)rh, 0.1f, 50.0f);
    memset(view, 0, sizeof(view));
    view[0] = 1; view[5] = 1; view[10] = 1; view[14] = -4.2f; view[15] = 1;
    float pv[16];
    mat4_mul(pv, proj, view);

    if (fb_map) memset(fb_map, 0x14, fb_bytes);

    // Keep readback buffer mapped across frames & invalidate after each GPU submit
    // (avoids redundant host upload on vkUnmapMemory -> 2x faster VSOCK throughput!)
    uint32_t *px = NULL;
    if (vkMapMemory(dev, rbMem, 0, frameBytes, 0, (void **)&px) != VK_SUCCESS || !px) {
        fprintf(stderr, "vk_cube_fb: vkMapMemory failed\n");
        return 1;
    }

    double t0 = now_sec();
    int frames = 0;
    uint32_t center_px = 0, corner_px = 0;

    while (!g_quit && (max_frames == 0 || frames < max_frames)) {
        float t = (float)frames * 0.045f + 0.55f;
        struct { float mvp[16]; float model[16]; } pc;
        mat4_model_rot(pc.model, t * 0.7f, t * 1.1f);
        mat4_mul(pc.mvp, pv, pc.model);

        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        vkBeginCommandBuffer(cb, &bi);

        VkClearValue cv = {{{0.07f, 0.09f, 0.13f, 1.0f}}};
        VkRenderPassBeginInfo rpbi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = rp, .framebuffer = fb,
            .renderArea = {{0, 0}, {rw, rh}},
            .clearValueCount = 1, .pClearValues = &cv,
        };
        vkCmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
        vkCmdDraw(cb, 36, 1, 0, 0);
        vkCmdEndRenderPass(cb);

        VkBufferImageCopy reg = {
            .bufferOffset = 0,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {rw, rh, 1},
        };
        vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBuf, 1, &reg);
        vkEndCommandBuffer(cb);

        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &cb,
        };
        if (vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) break;

        VkMappedMemoryRange rng = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = rbMem, .offset = 0, .size = frameBytes,
        };
        if (vkInvalidateMappedMemoryRanges(dev, 1, &rng) == VK_SUCCESS) {
            corner_px = px[0];
            center_px = px[(rh / 2) * rw + (rw / 2)];

            if (fb_map && fb_w >= rw && fb_h >= rh) {
                uint32_t scale = (fb_w >= rw * 2 && fb_h >= rh * 2) ? 2u : 1u;
                uint32_t dw = rw * scale, dh = rh * scale;
                uint32_t ox = (fb_w - dw) / 2u, oy = (fb_h - dh) / 2u;
                for (uint32_t y = 0; y < rh; ++y) {
                    const uint32_t *src = px + y * rw;
                    if (scale == 2u) {
                        uint32_t *d0 = (uint32_t *)(fb_map + (size_t)(oy + y * 2) * fb_stride) + ox;
                        uint32_t *d1 = (uint32_t *)(fb_map + (size_t)(oy + y * 2 + 1) * fb_stride) + ox;
                        for (uint32_t x = 0; x < rw; ++x) {
                            uint32_t v = src[x];
                            d0[x * 2] = v; d0[x * 2 + 1] = v;
                            d1[x * 2] = v; d1[x * 2 + 1] = v;
                        }
                    } else {
                        uint32_t *d0 = (uint32_t *)(fb_map + (size_t)(oy + y) * fb_stride) + ox;
                        memcpy(d0, src, rw * 4u);
                    }
                }
            }

            if (ppm_path && (frames + 1 == max_frames || (max_frames == 0 && frames == 0))) {
                FILE *f = fopen(ppm_path, "wb");
                if (f) {
                    fprintf(f, "P6\n%u %u\n255\n", rw, rh);
                    for (uint32_t i = 0; i < rw * rh; ++i) {
                        uint32_t p = px[i];
                        uint8_t rgb[3] = {(uint8_t)((p >> 16) & 0xff), (uint8_t)((p >> 8) & 0xff), (uint8_t)(p & 0xff)};
                        fwrite(rgb, 1, 3, f);
                    }
                    fclose(f);
                }
            }
        }
        frames++;
    }
    vkUnmapMemory(dev, rbMem);

    double dt = now_sec() - t0;
    printf("[vk_cube_fb] rendered %d frames in %.2fs (%.1f FPS) corner=0x%08x center=0x%08x -> %s\n",
           frames, dt, dt > 0 ? frames / dt : 0.0, corner_px, center_px,
           (frames > 0 && center_px != corner_px) ? "3D_CUBE_RENDERED_OK!" : "CHECK_OUTPUT");

    if (fb_map) munmap(fb_map, fb_bytes);
    if (fb_fd >= 0) close(fb_fd);
    vkFreeCommandBuffers(dev, pool, 1, &cb);
    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyPipeline(dev, pipe, NULL);
    vkDestroyPipelineLayout(dev, pl, NULL);
    vkDestroyFramebuffer(dev, fb, NULL);
    vkDestroyRenderPass(dev, rp, NULL);
    vkDestroyShaderModule(dev, fs, NULL);
    vkDestroyShaderModule(dev, vs, NULL);
    vkDestroyImageView(dev, imgView, NULL);
    vkDestroyBuffer(dev, rbBuf, NULL);
    vkFreeMemory(dev, rbMem, NULL);
    vkDestroyImage(dev, img, NULL);
    vkFreeMemory(dev, imgMem, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return (frames > 0 && center_px != corner_px) ? 0 : 1;
}
