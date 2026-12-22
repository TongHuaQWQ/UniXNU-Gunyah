// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gunyah-VK Wire Protocol (Vulkan-over-VSOCK / AF_UNIX passthrough to macOS TurnipDarwinWSI).
// Zero external Vulkan SDK dependency so macOS host daemon (gunyah-vkd) builds cleanly
// anywhere (Xiaomi Pad 7, macOS-15 CI) while Linux Guest ICD (libvulkan_gunyah.so) plugs
// directly into official Khronos vulkan-loader.
#ifndef UNIXNU_GUNYAH_VK_PROTO_H
#define UNIXNU_GUNYAH_VK_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <unistd.h>

#define GVK_MAGIC            0x4B564755u /* "UGVK" */
#define GVK_PROTO_VERSION    1u
#define GVK_VSOCK_PORT       5560u
#define GVK_DEFAULT_SOCK     "/tmp/gunyah-vk.sock"
#define GVK_MAX_PAYLOAD      (16u * 1024u * 1024u) /* 16 MiB max per message */

enum gvk_opcode {
    GVK_OP_HELLO                    = 1,
    GVK_OP_ENUM_INSTANCE_VERSION    = 2,
    GVK_OP_ENUM_INSTANCE_EXTS       = 3,
    GVK_OP_CREATE_INSTANCE          = 4,
    GVK_OP_DESTROY_INSTANCE         = 5,
    GVK_OP_ENUM_PHYSICAL_DEVICES    = 6,
    GVK_OP_GET_PHYS_PROPS           = 7,
    GVK_OP_GET_PHYS_FEATURES        = 8,
    GVK_OP_GET_PHYS_MEM_PROPS       = 9,
    GVK_OP_GET_PHYS_QUEUE_FAMILIES  = 10,
    GVK_OP_ENUM_DEVICE_EXTS         = 11,
    GVK_OP_GET_PHYS_FORMAT_PROPS    = 12,
    GVK_OP_CREATE_DEVICE            = 13,
    GVK_OP_DESTROY_DEVICE           = 14,
    GVK_OP_GET_DEVICE_QUEUE         = 15,
    GVK_OP_QUEUE_WAIT_IDLE          = 16,
    GVK_OP_DEVICE_WAIT_IDLE         = 17,
    GVK_OP_ALLOC_MEMORY             = 18,
    GVK_OP_FREE_MEMORY              = 19,
    GVK_OP_WRITE_MEMORY             = 20,
    GVK_OP_READ_MEMORY              = 21,
    GVK_OP_CREATE_BUFFER            = 22,
    GVK_OP_DESTROY_BUFFER           = 23,
    GVK_OP_GET_BUF_MEM_REQ          = 24,
    GVK_OP_BIND_BUF_MEM             = 25,
    GVK_OP_CREATE_IMAGE             = 26,
    GVK_OP_DESTROY_IMAGE            = 27,
    GVK_OP_GET_IMG_MEM_REQ          = 28,
    GVK_OP_BIND_IMG_MEM             = 29,
    GVK_OP_SUBMIT_CMDS              = 30,
    GVK_OP_CREATE_SHADER_MODULE     = 31,
    GVK_OP_DESTROY_SHADER_MODULE    = 32,
    GVK_OP_CREATE_IMAGE_VIEW        = 33,
    GVK_OP_DESTROY_IMAGE_VIEW       = 34,
    GVK_OP_CREATE_RENDER_PASS       = 35,
    GVK_OP_DESTROY_RENDER_PASS      = 36,
    GVK_OP_CREATE_FRAMEBUFFER       = 37,
    GVK_OP_DESTROY_FRAMEBUFFER      = 38,
    GVK_OP_CREATE_PIPELINE_LAYOUT   = 39,
    GVK_OP_DESTROY_PIPELINE_LAYOUT  = 40,
    GVK_OP_CREATE_GRAPHICS_PIPELINE = 41,
    GVK_OP_DESTROY_PIPELINE         = 42,
};

// Compact recorded command opcodes shipped in GVK_OP_SUBMIT_CMDS
enum gvk_cmd_op {
    GVK_CMD_PIPELINE_BARRIER_IMAGE  = 1,
    GVK_CMD_CLEAR_COLOR_IMAGE       = 2,
    GVK_CMD_COPY_IMAGE_TO_BUFFER    = 3,
    GVK_CMD_COPY_BUFFER             = 4,
    GVK_CMD_FILL_BUFFER             = 5,
    GVK_CMD_BEGIN_RENDER_PASS       = 6,
    GVK_CMD_END_RENDER_PASS         = 7,
    GVK_CMD_BIND_PIPELINE           = 8,
    GVK_CMD_PUSH_CONSTANTS          = 9,
    GVK_CMD_DRAW                    = 10,
};

typedef struct {
    uint32_t magic;
    uint32_t opcode;
    uint32_t payload_len;
    int32_t  status; /* VkResult on response, flags/0 on request */
} __attribute__((packed)) gvk_msg_hdr_t;

typedef struct {
    uint32_t proto_version;
    uint32_t api_version;
    uint32_t vendor_id;
    uint32_t device_id;
    char     device_name[256];
} __attribute__((packed)) gvk_hello_resp_t;

typedef struct {
    char     extension_name[256];
    uint32_t spec_version;
} __attribute__((packed)) gvk_ext_prop_t;

typedef struct {
    uint32_t queue_flags;
    uint32_t queue_count;
    uint32_t timestamp_valid_bits;
    uint32_t min_img_xfer_w;
    uint32_t min_img_xfer_h;
    uint32_t min_img_xfer_d;
} __attribute__((packed)) gvk_queue_family_t;

typedef struct {
    uint32_t property_flags;
    uint32_t heap_index;
} __attribute__((packed)) gvk_mem_type_t;

typedef struct {
    uint64_t size;
    uint32_t flags;
    uint32_t pad;
} __attribute__((packed)) gvk_mem_heap_t;

typedef struct {
    uint32_t       mem_type_count;
    uint32_t       mem_heap_count;
    gvk_mem_type_t mem_types[32];
    gvk_mem_heap_t mem_heaps[16];
} __attribute__((packed)) gvk_mem_props_t;

typedef struct {
    uint32_t linear_tiling;
    uint32_t optimal_tiling;
    uint32_t buffer_features;
} __attribute__((packed)) gvk_format_props_t;

typedef struct {
    uint64_t size;
    uint64_t alignment;
    uint32_t memory_type_bits;
    uint32_t pad;
} __attribute__((packed)) gvk_mem_req_t;

typedef struct {
    uint64_t handle;
} __attribute__((packed)) gvk_handle_msg_t;

typedef struct {
    uint64_t device;
    uint64_t size;
    uint32_t memory_type_index;
    uint32_t pad;
} __attribute__((packed)) gvk_alloc_mem_req_t;

typedef struct {
    uint64_t device;
    uint64_t memory;
    uint64_t offset;
    uint64_t size;
} __attribute__((packed)) gvk_mem_rw_hdr_t;

typedef struct {
    uint64_t device;
    uint64_t size;
    uint32_t usage;
    uint32_t sharing_mode;
} __attribute__((packed)) gvk_create_buf_req_t;

typedef struct {
    uint64_t device;
    uint32_t image_type;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mip_levels;
    uint32_t array_layers;
    uint32_t samples;
    uint32_t tiling;
    uint32_t usage;
    uint32_t sharing_mode;
    uint32_t initial_layout;
} __attribute__((packed)) gvk_create_img_req_t;

typedef struct {
    uint64_t device;
    uint64_t obj;
    uint64_t memory;
    uint64_t offset;
} __attribute__((packed)) gvk_bind_mem_req_t;

typedef struct {
    uint64_t device;
    uint64_t obj;
} __attribute__((packed)) gvk_dev_obj_req_t;

typedef struct {
    uint64_t device;
    uint32_t queue_family_index;
    uint32_t queue_index;
} __attribute__((packed)) gvk_get_queue_req_t;

typedef struct {
    uint64_t device;
    uint64_t queue;
    uint32_t cmd_count;
    uint32_t pad;
} __attribute__((packed)) gvk_submit_hdr_t;

// Recorded command items inside GVK_OP_SUBMIT_CMDS stream
typedef struct {
    uint32_t op;
    uint32_t size; /* total bytes of this cmd struct */
} __attribute__((packed)) gvk_cmd_hdr_t;

typedef struct {
    gvk_cmd_hdr_t hdr;
    uint64_t image;
    uint32_t src_stage;
    uint32_t dst_stage;
    uint32_t src_access;
    uint32_t dst_access;
    uint32_t old_layout;
    uint32_t new_layout;
    uint32_t aspect_mask;
    uint32_t base_mip;
    uint32_t level_count;
    uint32_t base_layer;
    uint32_t layer_count;
    uint32_t pad;
} __attribute__((packed)) gvk_cmd_barrier_img_t;

typedef struct {
    gvk_cmd_hdr_t hdr;
    uint64_t image;
    uint32_t layout;
    uint32_t aspect_mask;
    float    color[4];
    uint32_t base_mip;
    uint32_t level_count;
    uint32_t base_layer;
    uint32_t layer_count;
} __attribute__((packed)) gvk_cmd_clear_color_t;

typedef struct {
    gvk_cmd_hdr_t hdr;
    uint64_t src_image;
    uint64_t dst_buffer;
    uint32_t src_layout;
    uint32_t aspect_mask;
    uint64_t buffer_offset;
    uint32_t buffer_row_length;
    uint32_t buffer_image_height;
    uint32_t mip_level;
    uint32_t base_layer;
    uint32_t layer_count;
    int32_t  off_x, off_y, off_z;
    uint32_t ext_w, ext_h, ext_d;
} __attribute__((packed)) gvk_cmd_copy_img_to_buf_t;

typedef struct {
    gvk_cmd_hdr_t hdr;
    uint64_t src_buffer;
    uint64_t dst_buffer;
    uint64_t src_offset;
    uint64_t dst_offset;
    uint64_t size;
} __attribute__((packed)) gvk_cmd_copy_buf_t;

typedef struct {
    gvk_cmd_hdr_t hdr;
    uint64_t dst_buffer;
    uint64_t dst_offset;
    uint64_t size;
    uint32_t data;
    uint32_t pad;
} __attribute__((packed)) gvk_cmd_fill_buf_t;

// 3D Graphics Pipeline object creation requests
typedef struct {
    uint64_t device;
    uint32_t code_size;
    uint32_t pad;
    /* followed by code_size bytes of SPIR-V */
} __attribute__((packed)) gvk_create_shader_req_t;

typedef struct {
    uint64_t device;
    uint64_t image;
    uint32_t view_type;
    uint32_t format;
    uint32_t aspect_mask;
    uint32_t base_mip;
    uint32_t level_count;
    uint32_t base_layer;
    uint32_t layer_count;
    uint32_t pad;
} __attribute__((packed)) gvk_create_imgview_req_t;

typedef struct {
    uint64_t device;
    uint32_t color_format;
    uint32_t load_op;
    uint32_t store_op;
    uint32_t initial_layout;
    uint32_t final_layout;
    uint32_t pad;
} __attribute__((packed)) gvk_create_rp_req_t;

typedef struct {
    uint64_t device;
    uint64_t render_pass;
    uint64_t attachment;
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t pad;
} __attribute__((packed)) gvk_create_fb_req_t;

typedef struct {
    uint64_t device;
    uint32_t push_const_stages;
    uint32_t push_const_offset;
    uint32_t push_const_size;
    uint32_t pad;
} __attribute__((packed)) gvk_create_pl_layout_req_t;

typedef struct {
    uint64_t device;
    uint64_t layout;
    uint64_t render_pass;
    uint64_t vert_shader;
    uint64_t frag_shader;
    uint32_t topology;
    uint32_t cull_mode;
    uint32_t front_face;
    uint32_t viewport_w;
    uint32_t viewport_h;
    uint32_t pad;
} __attribute__((packed)) gvk_create_gpipe_req_t;

// 3D Graphics Pipeline recorded commands
typedef struct {
    gvk_cmd_hdr_t hdr;
    uint64_t render_pass;
    uint64_t framebuffer;
    int32_t  x, y;
    uint32_t w, h;
    float    clear_color[4];
} __attribute__((packed)) gvk_cmd_begin_rp_t;

typedef struct {
    gvk_cmd_hdr_t hdr;
} __attribute__((packed)) gvk_cmd_end_rp_t;

typedef struct {
    gvk_cmd_hdr_t hdr;
    uint32_t bind_point;
    uint32_t pad;
    uint64_t pipeline;
} __attribute__((packed)) gvk_cmd_bind_pipe_t;

typedef struct {
    gvk_cmd_hdr_t hdr;
    uint64_t layout;
    uint32_t stage_flags;
    uint32_t offset;
    uint32_t size;
    uint32_t pad;
    uint8_t  data[128];
} __attribute__((packed)) gvk_cmd_push_const_t;

typedef struct {
    gvk_cmd_hdr_t hdr;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t first_vertex;
    uint32_t first_instance;
} __attribute__((packed)) gvk_cmd_draw_t;

// Exact blocking stream I/O helpers
static inline int gvk_read_full(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, p + got, len - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static inline int gvk_write_full(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

#endif // UNIXNU_GUNYAH_VK_PROTO_H
