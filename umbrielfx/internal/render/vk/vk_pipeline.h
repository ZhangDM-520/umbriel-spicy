#ifndef UMBRIELFX_VK_PIPELINE_H
#define UMBRIELFX_VK_PIPELINE_H

#include "render/vk/vk_device.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

enum fx_vk_blend_mode {
  FX_VK_BLEND_NONE = 0,
  FX_VK_BLEND_PREMULTIPLIED = 1,
  FX_VK_BLEND_SCREEN = 2,
};

enum fx_vk_stencil_mode {
  FX_VK_STENCIL_NONE = 0,
  FX_VK_STENCIL_WRITE = 1,
  FX_VK_STENCIL_TEST = 2,
};

VkShaderModule fx_vk_create_shader_module(struct fx_vk_device* vk, const uint32_t* code, size_t byte_size);

bool fx_vk_compile_glsl_to_spirv(
    struct fx_vk_device* vk, const char* glsl_src, bool is_vertex, const char* label,
    uint32_t** out_code, size_t* out_size
);

VkShaderModule
fx_vk_compile_glsl_to_module(struct fx_vk_device* vk, const char* glsl_src, bool is_vertex, const char* label);

VkPipeline fx_vk_create_graphics_pipeline(
    struct fx_vk_device* vk, VkShaderModule vert, VkShaderModule frag, VkFormat color_format,
    enum fx_vk_blend_mode blend
);

VkPipeline fx_vk_create_graphics_pipeline_ex(
    struct fx_vk_device* vk, VkShaderModule vert, VkShaderModule frag, VkFormat color_format,
    enum fx_vk_blend_mode blend, enum fx_vk_stencil_mode stencil, VkFormat stencil_format
);

VkPipeline fx_vk_create_graphics_pipeline_layout(
    struct fx_vk_device* vk, VkPipelineLayout layout, VkShaderModule vert, VkShaderModule frag, VkFormat color_format,
    enum fx_vk_blend_mode blend, enum fx_vk_stencil_mode stencil, VkFormat stencil_format
);

void fx_vk_cmd_set_blend_state(
    const struct fx_vk_device* vk, VkCommandBuffer cmd, enum fx_vk_blend_mode blend, bool no_color_write
);

static inline enum fx_vk_blend_mode fx_vk_pipeline_key_blend(
    const struct fx_vk_device* vk, enum fx_vk_blend_mode blend
) {
  return vk->has_eds3 ? FX_VK_BLEND_NONE : blend;
}

static inline bool fx_vk_pipeline_key_no_color_write(
    const struct fx_vk_device* vk, enum fx_vk_stencil_mode stencil
) {
  return vk->has_eds3 ? false : (stencil == FX_VK_STENCIL_WRITE);
}

struct fx_vk_ubo_ring {
  struct fx_vk_device* vk;
  VkBuffer buf;
  VkDeviceMemory mem;
  uint8_t* mapped;
  VkDeviceSize capacity;
  VkDeviceSize offset;
};

bool fx_vk_ubo_ring_init(struct fx_vk_ubo_ring* ring, struct fx_vk_device* vk, VkDeviceSize capacity);
void fx_vk_ubo_ring_destroy(struct fx_vk_ubo_ring* ring);
void fx_vk_ubo_ring_reset(struct fx_vk_ubo_ring* ring);

// Appends `size` bytes aligned to `min_ubo_align` and returns the byte offset, or UINT32_MAX on overflow.
uint32_t fx_vk_ubo_ring_push(struct fx_vk_ubo_ring* ring, const void* data, size_t size);

// Appends `size` bytes aligned to `min_ssbo_align` and returns the byte offset, or UINT32_MAX on overflow.
uint32_t fx_vk_ubo_ring_push_ssbo(struct fx_vk_ubo_ring* ring, const void* data, size_t size);

#endif
