#include "render/vk/vk_shaders.h"

#include "vk_blur1_frag_spv.h"
#include "vk_blur2_comp_corners_frag_spv.h"
#include "vk_blur2_comp_frag_spv.h"
#include "vk_blur2_effects_comp_corners_frag_spv.h"
#include "vk_blur2_effects_comp_frag_spv.h"
#include "vk_blur2_effects_frag_spv.h"
#include "vk_blur2_frag_spv.h"
#include "vk_blur_compute_comp_spv.h"
#include "vk_border_frag_spv.h"
#include "vk_box_shadow_frag_spv.h"
#include "vk_common_vert_spv.h"
#include "vk_effect_light_frag_spv.h"
#include "vk_output_frag_spv.h"
#include "vk_quad_clip_frag_spv.h"
#include "vk_quad_frag_spv.h"
#include "vk_quad_grad_frag_spv.h"
#include "vk_quad_grad_round_frag_spv.h"
#include "vk_quad_inst_frag_spv.h"
#include "vk_quad_inst_vert_spv.h"
#include "vk_quad_round_frag_spv.h"
#include "vk_shell_blur_frag_spv.h"
#include "vk_shell_fill_frag_spv.h"
#include "vk_tex_s1_e0_c0_d0_frag_spv.h"
#include "vk_tex_s1_e0_c0_d1_frag_spv.h"
#include "vk_tex_s1_e0_c1_d0_frag_spv.h"
#include "vk_tex_s1_e0_c1_d1_frag_spv.h"
#include "vk_tex_s1_e1_c0_d0_frag_spv.h"
#include "vk_tex_s1_e1_c0_d1_frag_spv.h"
#include "vk_tex_s1_e1_c1_d0_frag_spv.h"
#include "vk_tex_s1_e1_c1_d1_frag_spv.h"
#include "vk_tex_s2_e0_c0_d0_frag_spv.h"
#include "vk_tex_s2_e0_c0_d1_frag_spv.h"
#include "vk_tex_s2_e0_c1_d0_frag_spv.h"
#include "vk_tex_s2_e0_c1_d1_frag_spv.h"
#include "vk_tex_s2_e1_c0_d0_frag_spv.h"
#include "vk_tex_s2_e1_c0_d1_frag_spv.h"
#include "vk_tex_s2_e1_c1_d0_frag_spv.h"
#include "vk_tex_s2_e1_c1_d1_frag_spv.h"

#include <stdlib.h>
#include <string.h>

#define LOAD_MOD(id, arr)                                                                                              \
  do {                                                                                                                 \
    shaders->frags[(id)] = fx_vk_create_shader_module(vk, (arr), sizeof(arr));                                         \
    if (shaders->frags[(id)] == VK_NULL_HANDLE) {                                                                      \
      fx_vk_shaders_destroy(shaders);                                                                                  \
      return false;                                                                                                    \
    }                                                                                                                  \
  } while (0)

bool fx_vk_shaders_init(struct fx_vk_shaders* shaders, struct fx_vk_device* vk) {
  memset(shaders, 0, sizeof(*shaders));
  shaders->vk = vk;

  shaders->vert = fx_vk_create_shader_module(vk, vk_common_vert_spv, sizeof(vk_common_vert_spv));
  if (shaders->vert == VK_NULL_HANDLE) {
    fx_vk_shaders_destroy(shaders);
    return false;
  }

  shaders->quad_inst_vert = fx_vk_create_shader_module(vk, vk_quad_inst_vert_spv, sizeof(vk_quad_inst_vert_spv));
  if (shaders->quad_inst_vert == VK_NULL_HANDLE) {
    fx_vk_shaders_destroy(shaders);
    return false;
  }

  LOAD_MOD(FX_VK_SHADER_QUAD, vk_quad_frag_spv);
  LOAD_MOD(FX_VK_SHADER_QUAD_INST, vk_quad_inst_frag_spv);
  LOAD_MOD(FX_VK_SHADER_QUAD_CLIP, vk_quad_clip_frag_spv);
  LOAD_MOD(FX_VK_SHADER_QUAD_ROUND, vk_quad_round_frag_spv);
  LOAD_MOD(FX_VK_SHADER_BORDER, vk_border_frag_spv);
  LOAD_MOD(FX_VK_SHADER_QUAD_GRAD, vk_quad_grad_frag_spv);
  LOAD_MOD(FX_VK_SHADER_QUAD_GRAD_ROUND, vk_quad_grad_round_frag_spv);
  LOAD_MOD(FX_VK_SHADER_OUTPUT, vk_output_frag_spv);
  LOAD_MOD(FX_VK_SHADER_BOX_SHADOW, vk_box_shadow_frag_spv);
  LOAD_MOD(FX_VK_SHADER_BLUR1, vk_blur1_frag_spv);
  LOAD_MOD(FX_VK_SHADER_EFFECT_LIGHT, vk_effect_light_frag_spv);
  LOAD_MOD(FX_VK_SHADER_BLUR2, vk_blur2_frag_spv);
  LOAD_MOD(FX_VK_SHADER_BLUR2_EFFECTS, vk_blur2_effects_frag_spv);
  LOAD_MOD(FX_VK_SHADER_BLUR2_COMP, vk_blur2_comp_frag_spv);
  LOAD_MOD(FX_VK_SHADER_BLUR2_COMP_CORNERS, vk_blur2_comp_corners_frag_spv);
  LOAD_MOD(FX_VK_SHADER_BLUR2_EFFECTS_COMP, vk_blur2_effects_comp_frag_spv);
  LOAD_MOD(FX_VK_SHADER_BLUR2_EFFECTS_COMP_CORNERS, vk_blur2_effects_comp_corners_frag_spv);
  LOAD_MOD(FX_VK_SHADER_SHELL_BLUR, vk_shell_blur_frag_spv);
  LOAD_MOD(FX_VK_SHADER_SHELL_FILL, vk_shell_fill_frag_spv);

  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 0, vk_tex_s1_e0_c0_d0_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 1, vk_tex_s1_e0_c0_d1_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 2, vk_tex_s1_e0_c1_d0_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 3, vk_tex_s1_e0_c1_d1_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 4, vk_tex_s1_e1_c0_d0_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 5, vk_tex_s1_e1_c0_d1_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 6, vk_tex_s1_e1_c1_d0_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 7, vk_tex_s1_e1_c1_d1_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 8, vk_tex_s2_e0_c0_d0_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 9, vk_tex_s2_e0_c0_d1_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 10, vk_tex_s2_e0_c1_d0_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 11, vk_tex_s2_e0_c1_d1_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 12, vk_tex_s2_e1_c0_d0_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 13, vk_tex_s2_e1_c0_d1_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 14, vk_tex_s2_e1_c1_d0_frag_spv);
  LOAD_MOD(FX_VK_SHADER_TEX_BASE + 15, vk_tex_s2_e1_c1_d1_frag_spv);

  if (vk->has_storage_image_write_without_format && vk->blur_comp_pipe_layout != VK_NULL_HANDLE) {
    shaders->blur_comp = fx_vk_create_shader_module(vk, vk_blur_compute_comp_spv, sizeof(vk_blur_compute_comp_spv));
    if (shaders->blur_comp != VK_NULL_HANDLE) {
      VkComputePipelineCreateInfo comp_info = {
          .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
          .stage =
              {
                  .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = shaders->blur_comp,
                  .pName = "main",
              },
          .layout = vk->blur_comp_pipe_layout,
      };
      if (vkCreateComputePipelines(vk->dev, vk->pipeline_cache, 1, &comp_info, NULL, &shaders->blur_comp_pipeline)
          != VK_SUCCESS) {
        shaders->blur_comp_pipeline = VK_NULL_HANDLE;
      }
    }
  }

  return true;
}

void fx_vk_shaders_destroy(struct fx_vk_shaders* shaders) {
  if (!shaders || !shaders->vk || shaders->vk->dev == VK_NULL_HANDLE) {
    return;
  }
  for (size_t i = 0; i < shaders->cache_count; i++) {
    if (shaders->cache[i].pipeline) {
      vkDestroyPipeline(shaders->vk->dev, shaders->cache[i].pipeline, NULL);
    }
  }
  free(shaders->cache);
  if (shaders->blur_comp_pipeline) {
    vkDestroyPipeline(shaders->vk->dev, shaders->blur_comp_pipeline, NULL);
  }
  if (shaders->blur_comp) {
    vkDestroyShaderModule(shaders->vk->dev, shaders->blur_comp, NULL);
  }
  if (shaders->quad_inst_vert) {
    vkDestroyShaderModule(shaders->vk->dev, shaders->quad_inst_vert, NULL);
  }
  if (shaders->vert) {
    vkDestroyShaderModule(shaders->vk->dev, shaders->vert, NULL);
  }
  for (int i = 0; i < FX_VK_SHADER_COUNT; i++) {
    if (shaders->frags[i]) {
      vkDestroyShaderModule(shaders->vk->dev, shaders->frags[i], NULL);
    }
  }
  memset(shaders, 0, sizeof(*shaders));
}

VkPipeline fx_vk_shaders_get_pipeline(
    struct fx_vk_shaders* shaders, enum fx_vk_shader_id id, VkFormat color_format, enum fx_vk_blend_mode blend
) {
  return fx_vk_shaders_get_pipeline_stencil(shaders, id, color_format, blend, FX_VK_STENCIL_NONE, VK_FORMAT_UNDEFINED);
}

VkPipeline fx_vk_shaders_get_pipeline_stencil(
    struct fx_vk_shaders* shaders, enum fx_vk_shader_id id, VkFormat color_format, enum fx_vk_blend_mode blend,
    enum fx_vk_stencil_mode stencil, VkFormat stencil_format
) {
  VkFormat key_stencil_fmt = stencil != FX_VK_STENCIL_NONE ? stencil_format : VK_FORMAT_UNDEFINED;
  enum fx_vk_blend_mode key_blend = fx_vk_pipeline_key_blend(shaders->vk, blend);
  bool no_color_write = fx_vk_pipeline_key_no_color_write(shaders->vk, stencil);
  for (size_t i = 0; i < shaders->cache_count; i++) {
    if (shaders->cache[i].shader_id == id
        && shaders->cache[i].format == color_format
        && shaders->cache[i].blend == key_blend
        && shaders->cache[i].no_color_write == no_color_write
        && shaders->cache[i].stencil_format == key_stencil_fmt) {
      return shaders->cache[i].pipeline;
    }
  }
  VkPipeline pipe;
  if (id == FX_VK_SHADER_QUAD_INST) {
    pipe = fx_vk_create_graphics_pipeline_layout(
        shaders->vk, shaders->vk->quad_inst_pipe_layout, shaders->quad_inst_vert, shaders->frags[id], color_format,
        key_blend, stencil, key_stencil_fmt
    );
  } else {
    pipe = fx_vk_create_graphics_pipeline_ex(
        shaders->vk, shaders->vert, shaders->frags[id], color_format, key_blend, stencil, key_stencil_fmt
    );
  }
  if (pipe == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  if (shaders->cache_count == shaders->cache_cap) {
    size_t next_cap = shaders->cache_cap == 0 ? 32 : shaders->cache_cap * 2;
    struct fx_vk_pipeline_entry* next = realloc(shaders->cache, next_cap * sizeof(*next));
    if (!next) {
      vkDestroyPipeline(shaders->vk->dev, pipe, NULL);
      return VK_NULL_HANDLE;
    }
    shaders->cache = next;
    shaders->cache_cap = next_cap;
  }
  shaders->cache[shaders->cache_count++] = (struct fx_vk_pipeline_entry){
      .shader_id = id,
      .format = color_format,
      .blend = key_blend,
      .no_color_write = no_color_write,
      .stencil_format = key_stencil_fmt,
      .pipeline = pipe,
  };
  return pipe;
}
