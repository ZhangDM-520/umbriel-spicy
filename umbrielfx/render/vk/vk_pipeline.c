#define _GNU_SOURCE
#include "render/vk/vk_pipeline.h"

#include "render/vk/vk_image.h"
#include "util/env.h"

#include <errno.h>
#include <fcntl.h>
#include <shaderc/shaderc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/util/log.h>

#define FX_VK_SPIRV_CACHE_VERSION "umbrielfx-spv-v1"
#define FX_VK_SPIRV_CACHE_MAX_SIZE (4u * 1024u * 1024u)
#define FX_VK_SPIRV_MAGIC 0x07230203u

static uint64_t fnv1a_64_update(uint64_t h, const void* data, size_t len) {
  const uint8_t* p = (const uint8_t*)data;
  for (size_t i = 0; i < len; i++) {
    h ^= (uint64_t)p[i];
    h *= 1099511628211ull;
  }
  return h;
}

static char* resolve_spirv_cache_path(bool is_vertex, const char* glsl_src, size_t src_len) {
  if (env_is_enabled("UMBRIELFX_NO_PIPELINE_CACHE")) {
    return NULL;
  }
  const char* dir = NULL;
  const char* base = getenv("XDG_CACHE_HOME");
  if (base && base[0] != '\0') {
    dir = "/umbriel/spirv";
  } else {
    base = getenv("HOME");
    if (!base || base[0] == '\0') {
      return NULL;
    }
    dir = "/.cache/umbriel/spirv";
  }

  uint64_t h = 14695981039346656037ull;
  const char tag[] = FX_VK_SPIRV_CACHE_VERSION;
  uint8_t stage = is_vertex ? 1u : 0u;
  h = fnv1a_64_update(h, tag, sizeof(tag));
  h = fnv1a_64_update(h, &stage, 1);
  h = fnv1a_64_update(h, glsl_src, src_len);

  char filename[32];
  snprintf(filename, sizeof(filename), "/%016llx.spv", (unsigned long long)h);
  size_t len = strlen(base) + strlen(dir) + strlen(filename) + 1;
  char* path = malloc(len);
  if (!path) {
    return NULL;
  }
  snprintf(path, len, "%s%s%s", base, dir, filename);
  return path;
}

static VkShaderModule load_cached_spirv_module(struct fx_vk_device* vk, const char* path) {
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    return VK_NULL_HANDLE;
  }

  VkShaderModule mod = VK_NULL_HANDLE;
  struct stat st;
  if (fstat(fd, &st) == 0
      && S_ISREG(st.st_mode)
      && st.st_size >= 20
      && (st.st_size % 4) == 0
      && (uint64_t)st.st_size <= FX_VK_SPIRV_CACHE_MAX_SIZE) {
    size_t sz = (size_t)st.st_size;
    uint32_t* buf = malloc(sz);
    if (buf) {
      size_t off = 0;
      uint8_t* dst = (uint8_t*)buf;
      while (off < sz) {
        ssize_t n = read(fd, dst + off, sz - off);
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          break;
        }
        if (n == 0) {
          break;
        }
        off += (size_t)n;
      }
      if (off == sz && buf[0] == FX_VK_SPIRV_MAGIC) {
        mod = fx_vk_create_shader_module(vk, buf, sz);
      }
      free(buf);
    }
  }
  close(fd);
  return mod;
}

static void save_cached_spirv(const char* path, const void* data, size_t size) {
  if (!path || !data || size < 20 || (size % 4) != 0 || size > FX_VK_SPIRV_CACHE_MAX_SIZE) {
    return;
  }
  if (!fx_vk_ensure_parent_dirs(path)) {
    return;
  }

  size_t tmp_len = strlen(path) + sizeof(".tmp.XXXXXX");
  char* tmp_path = malloc(tmp_len);
  if (!tmp_path) {
    return;
  }
  snprintf(tmp_path, tmp_len, "%s.tmp.XXXXXX", path);

  int fd = mkostemp(tmp_path, O_CLOEXEC);
  if (fd < 0) {
    free(tmp_path);
    return;
  }

  const uint8_t* src = (const uint8_t*)data;
  size_t off = 0;
  bool write_ok = true;
  while (off < size) {
    ssize_t n = write(fd, src + off, size - off);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) {
        continue;
      }
      write_ok = false;
      break;
    }
    off += (size_t)n;
  }
  if (close(fd) != 0) {
    write_ok = false;
  }
  if (!write_ok || rename(tmp_path, path) != 0) {
    unlink(tmp_path);
  }
  free(tmp_path);
}

VkShaderModule fx_vk_create_shader_module(struct fx_vk_device* vk, const uint32_t* code, size_t byte_size) {
  if (!code || byte_size == 0 || (byte_size % 4) != 0) {
    return VK_NULL_HANDLE;
  }
  VkShaderModuleCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = byte_size,
      .pCode = code,
  };
  VkShaderModule mod = VK_NULL_HANDLE;
  if (vkCreateShaderModule(vk->dev, &info, NULL, &mod) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return mod;
}

bool fx_vk_compile_glsl_to_spirv(
    struct fx_vk_device* vk, const char* glsl_src, bool is_vertex, const char* label,
    uint32_t** out_code, size_t* out_size
) {
  *out_code = NULL;
  *out_size = 0;
  size_t src_len = strlen(glsl_src);

  if (!vk->shaderc_compiler) {
    shaderc_compiler_t compiler = shaderc_compiler_initialize();
    if (!compiler) {
      return false;
    }
    shaderc_compile_options_t opts = shaderc_compile_options_initialize();
    if (!opts) {
      shaderc_compiler_release(compiler);
      return false;
    }
    shaderc_compile_options_set_target_env(opts, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    // Skip heavy SPIRV-Tools optimization passes on the compositor thread; the GPU driver optimizes on pipeline create.
    shaderc_compile_options_set_optimization_level(opts, shaderc_optimization_level_zero);
    vk->shaderc_compiler = compiler;
    vk->shaderc_opts = opts;
  }

  shaderc_shader_kind kind = is_vertex ? shaderc_glsl_vertex_shader : shaderc_glsl_fragment_shader;
  shaderc_compilation_result_t result = shaderc_compile_into_spv(
      (shaderc_compiler_t)vk->shaderc_compiler, glsl_src, src_len, kind, label ? label : "effect.glsl", "main",
      (shaderc_compile_options_t)vk->shaderc_opts
  );
  if (!result) {
    return false;
  }

  bool ok = false;
  if (shaderc_result_get_compilation_status(result) != shaderc_compilation_status_success) {
    wlr_log(WLR_ERROR, "shaderc failed for %s: %s", label ? label : "shader", shaderc_result_get_error_message(result));
  } else {
    size_t len = shaderc_result_get_length(result);
    const void* bytes = shaderc_result_get_bytes(result);
    if (len >= 20 && (len % 4) == 0 && bytes != NULL) {
      uint32_t* copy = malloc(len);
      if (copy != NULL) {
        memcpy(copy, bytes, len);
        *out_code = copy;
        *out_size = len;
        ok = true;
      }
    }
  }

  shaderc_result_release(result);
  return ok;
}

VkShaderModule
fx_vk_compile_glsl_to_module(struct fx_vk_device* vk, const char* glsl_src, bool is_vertex, const char* label) {
  size_t src_len = strlen(glsl_src);
  char* cache_path = resolve_spirv_cache_path(is_vertex, glsl_src, src_len);
  if (cache_path) {
    VkShaderModule cached = load_cached_spirv_module(vk, cache_path);
    if (cached != VK_NULL_HANDLE) {
      free(cache_path);
      return cached;
    }
  }

  uint32_t* code = NULL;
  size_t len = 0;
  VkShaderModule mod = VK_NULL_HANDLE;
  if (fx_vk_compile_glsl_to_spirv(vk, glsl_src, is_vertex, label, &code, &len)) {
    mod = fx_vk_create_shader_module(vk, code, len);
    if (mod != VK_NULL_HANDLE && cache_path) {
      save_cached_spirv(cache_path, code, len);
    }
    free(code);
  }

  free(cache_path);
  return mod;
}

VkPipeline fx_vk_create_graphics_pipeline(
    struct fx_vk_device* vk, VkShaderModule vert, VkShaderModule frag, VkFormat color_format,
    enum fx_vk_blend_mode blend
) {
  return fx_vk_create_graphics_pipeline_ex(
      vk, vert, frag, color_format, blend, FX_VK_STENCIL_NONE, VK_FORMAT_UNDEFINED
  );
}

VkPipeline fx_vk_create_graphics_pipeline_ex(
    struct fx_vk_device* vk, VkShaderModule vert, VkShaderModule frag, VkFormat color_format,
    enum fx_vk_blend_mode blend, enum fx_vk_stencil_mode stencil, VkFormat stencil_format
) {
  return fx_vk_create_graphics_pipeline_layout(
      vk, vk->pipe_layout, vert, frag, color_format, blend, stencil, stencil_format
  );
}

static void fill_blend_attachment(
    enum fx_vk_blend_mode blend, bool no_color_write, VkPipelineColorBlendAttachmentState* out
) {
  *out = (VkPipelineColorBlendAttachmentState){
      .colorWriteMask = no_color_write
          ? 0
          : (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT),
      .blendEnable = VK_FALSE,
      .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO,
      .colorBlendOp = VK_BLEND_OP_ADD,
      .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
      .alphaBlendOp = VK_BLEND_OP_ADD,
  };
  if (blend == FX_VK_BLEND_PREMULTIPLIED) {
    out->blendEnable = VK_TRUE;
    out->dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    out->dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  } else if (blend == FX_VK_BLEND_SCREEN) {
    out->blendEnable = VK_TRUE;
    out->dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    out->dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  }
}

VkPipeline fx_vk_create_graphics_pipeline_layout(
    struct fx_vk_device* vk, VkPipelineLayout layout, VkShaderModule vert, VkShaderModule frag, VkFormat color_format,
    enum fx_vk_blend_mode blend, enum fx_vk_stencil_mode stencil, VkFormat stencil_format
) {
  VkPipelineShaderStageCreateInfo stages[2] = {
      {
          .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = vert,
          .pName = "main",
      },
      {
          .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = frag,
          .pName = "main",
      },
  };

  VkPipelineVertexInputStateCreateInfo vertex_input = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
  };
  VkPipelineInputAssemblyStateCreateInfo input_assembly = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
  };
  VkPipelineViewportStateCreateInfo viewport_state = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1,
      .scissorCount = 1,
  };
  VkPipelineRasterizationStateCreateInfo raster = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL,
      .cullMode = VK_CULL_MODE_NONE,
      .frontFace = VK_FRONT_FACE_CLOCKWISE,
      .lineWidth = 1.0f,
  };
  VkPipelineMultisampleStateCreateInfo msaa = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
  };

  VkPipelineColorBlendAttachmentState blend_att;
  fill_blend_attachment(
      fx_vk_pipeline_key_blend(vk, blend), fx_vk_pipeline_key_no_color_write(vk, stencil), &blend_att
  );

  VkPipelineColorBlendStateCreateInfo color_blend = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &blend_att,
  };

  const bool has_stencil = stencil_format != VK_FORMAT_UNDEFINED;
  VkDynamicState dyn_states[10];
  uint32_t dyn_count = 0;
  dyn_states[dyn_count++] = VK_DYNAMIC_STATE_VIEWPORT;
  dyn_states[dyn_count++] = VK_DYNAMIC_STATE_SCISSOR;
  if (has_stencil) {
    dyn_states[dyn_count++] = VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE;
    dyn_states[dyn_count++] = VK_DYNAMIC_STATE_STENCIL_OP;
    dyn_states[dyn_count++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
    dyn_states[dyn_count++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
    dyn_states[dyn_count++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
  }
#ifdef VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME
  if (vk->has_eds3) {
    dyn_states[dyn_count++] = VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT;
    dyn_states[dyn_count++] = VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT;
    dyn_states[dyn_count++] = VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT;
  }
#endif
  VkPipelineDynamicStateCreateInfo dyn_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = dyn_count,
      .pDynamicStates = dyn_states,
  };

  VkPipelineDepthStencilStateCreateInfo depth_stencil = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
  };

  VkPipelineRenderingCreateInfo rendering_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      .colorAttachmentCount = 1,
      .pColorAttachmentFormats = &color_format,
      .depthAttachmentFormat =
          (has_stencil && fx_vk_format_has_depth(stencil_format)) ? stencil_format : VK_FORMAT_UNDEFINED,
      .stencilAttachmentFormat = has_stencil ? stencil_format : VK_FORMAT_UNDEFINED,
  };

  VkGraphicsPipelineCreateInfo pipe_info = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .pNext = &rendering_info,
      .stageCount = 2,
      .pStages = stages,
      .pVertexInputState = &vertex_input,
      .pInputAssemblyState = &input_assembly,
      .pViewportState = &viewport_state,
      .pRasterizationState = &raster,
      .pMultisampleState = &msaa,
      .pDepthStencilState = has_stencil ? &depth_stencil : NULL,
      .pColorBlendState = &color_blend,
      .pDynamicState = &dyn_info,
      .layout = layout,
  };

  VkPipeline pipe = VK_NULL_HANDLE;
  if (vkCreateGraphicsPipelines(vk->dev, vk->pipeline_cache, 1, &pipe_info, NULL, &pipe) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return pipe;
}

void fx_vk_cmd_set_blend_state(
    const struct fx_vk_device* vk, VkCommandBuffer cmd, enum fx_vk_blend_mode blend, bool no_color_write
) {
#ifdef VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME
  if (!vk->has_eds3) {
    return;
  }
  VkPipelineColorBlendAttachmentState att;
  fill_blend_attachment(blend, no_color_write, &att);
  VkColorBlendEquationEXT eq = {
      .srcColorBlendFactor = att.srcColorBlendFactor,
      .dstColorBlendFactor = att.dstColorBlendFactor,
      .colorBlendOp = att.colorBlendOp,
      .srcAlphaBlendFactor = att.srcAlphaBlendFactor,
      .dstAlphaBlendFactor = att.dstAlphaBlendFactor,
      .alphaBlendOp = att.alphaBlendOp,
  };
  vk->procs.cmd_set_color_blend_enable(cmd, 0, 1, &att.blendEnable);
  vk->procs.cmd_set_color_blend_equation(cmd, 0, 1, &eq);
  vk->procs.cmd_set_color_write_mask(cmd, 0, 1, &att.colorWriteMask);
#else
  (void)vk;
  (void)cmd;
  (void)blend;
  (void)no_color_write;
#endif
}

bool fx_vk_ubo_ring_init(struct fx_vk_ubo_ring* ring, struct fx_vk_device* vk, VkDeviceSize capacity) {
  memset(ring, 0, sizeof(*ring));
  ring->vk = vk;
  ring->capacity = capacity;
  void* mapped = NULL;
  if (!fx_vk_create_buffer(
          vk, capacity,
          VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &ring->buf, &ring->mem, &mapped
      )) {
    return false;
  }
  ring->mapped = mapped;
  return true;
}

void fx_vk_ubo_ring_destroy(struct fx_vk_ubo_ring* ring) {
  if (!ring || !ring->vk || ring->vk->dev == VK_NULL_HANDLE) {
    return;
  }
  if (ring->mem) {
    vkUnmapMemory(ring->vk->dev, ring->mem);
    vkFreeMemory(ring->vk->dev, ring->mem, NULL);
  }
  if (ring->buf) {
    vkDestroyBuffer(ring->vk->dev, ring->buf, NULL);
  }
  memset(ring, 0, sizeof(*ring));
}

void fx_vk_ubo_ring_reset(struct fx_vk_ubo_ring* ring) { ring->offset = 0; }

uint32_t fx_vk_ubo_ring_push(struct fx_vk_ubo_ring* ring, const void* data, size_t size) {
  VkDeviceSize align = ring->vk->min_ubo_align;
  if (align == 0) {
    align = 256;
  }
  VkDeviceSize aligned = (ring->offset + align - 1) & ~(align - 1);
  if (aligned + size > ring->capacity) {
    return UINT32_MAX;
  }
  memcpy(ring->mapped + aligned, data, size);
  ring->offset = aligned + size;
  return (uint32_t)aligned;
}

uint32_t fx_vk_ubo_ring_push_ssbo(struct fx_vk_ubo_ring* ring, const void* data, size_t size) {
  VkDeviceSize align = ring->vk->min_ssbo_align;
  if (align == 0) {
    align = 256;
  }
  VkDeviceSize aligned = (ring->offset + align - 1) & ~(align - 1);
  if (aligned + size > ring->capacity) {
    return UINT32_MAX;
  }
  memcpy(ring->mapped + aligned, data, size);
  ring->offset = aligned + size;
  return (uint32_t)aligned;
}
