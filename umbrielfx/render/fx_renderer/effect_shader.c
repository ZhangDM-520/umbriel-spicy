#define _GNU_SOURCE
#include "corner_shape_glsl_src.h"
#include "render/fx_renderer/corner_shape.h"
#include "render/fx_renderer/effect.h"
#include "render/fx_renderer/fx_renderer.h"
#include "render/vk/vk_pipeline.h"
#include "util/env.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <shaderc/shaderc.h>
#include <spirv/unified1/spirv.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/util/log.h>

_Static_assert(FX_AUDIO_BANDS == 64, "audio shader coordinates require 64 bands");

static const char kHeader[] =
    "#version 450\n"
    "layout(location = 0) in vec2 v_texcoord;\n"
    "layout(location = 0) out vec4 frag_color;\n"
    "#define texture2D texture\n"
    "#define sin(x) sin(mod((x), 6.283185307179586))\n"
    "#define cos(x) cos(mod((x), 6.283185307179586))\n"
    "layout(set = 0, binding = 2) uniform sampler2D umbriel_texture;\n"
    "layout(set = 0, binding = 3) uniform sampler2D umbriel_incoming_texture;\n"
    "layout(set = 0, binding = 4) uniform sampler2D umbriel_previous_texture;\n"
    "layout(set = 0, binding = 5) uniform sampler2D umbriel_audio_bands;\n"
    "layout(set = 0, binding = 6) uniform sampler2D umbriel_raw_texture;\n"
    "layout(set = 0, binding = 7) uniform sampler2D umbriel_blurred_texture;\n";

static const char kPreambleHelpers[] =
    "float umbriel_audio_available() { return umbriel_audio_ready; }\n"
    "float umbriel_audio_entry(float index) {\n"
    "  return texture(umbriel_audio_bands, vec2((index + 0.5) / 64.0, 0.5)).r;\n"
    "}\n"
    "float umbriel_audio_spectrum(float position) {\n"
    "  float index = clamp(position, 0.0, 1.0) * 63.0;\n"
    "  float low = floor(index);\n"
    "  return mix(umbriel_audio_entry(low), umbriel_audio_entry(min(low + 1.0, 63.0)), index - low);\n"
    "}\n"
    "vec4 umbriel_sample(vec2 uv) {\n"
    "  if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) return vec4(0.0);\n"
    "  vec2 p = (vec3(uv, 1.0) * umbriel_sample_matrix).xy;\n"
    "  if (any(lessThan(p, vec2(0.0))) || any(greaterThan(p, vec2(1.0)))) return vec4(0.0);\n"
    "  return texture(umbriel_texture, p);\n"
    "}\n"
    "vec4 umbriel_sample_incoming(vec2 uv) {\n"
    "  if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) return vec4(0.0);\n"
    "  vec2 p = (vec3(uv, 1.0) * umbriel_sample_matrix).xy;\n"
    "  if (any(lessThan(p, vec2(0.0))) || any(greaterThan(p, vec2(1.0)))) return vec4(0.0);\n"
    "  return texture(umbriel_incoming_texture, p);\n"
    "}\n"
    "vec4 umbriel_sample_previous(vec2 uv) {\n"
    "  if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) return vec4(0.0);\n"
    "  vec2 p = (vec3(uv, 1.0) * umbriel_previous_sample_matrix).xy;\n"
    "  if (any(lessThan(p, vec2(0.0))) || any(greaterThan(p, vec2(1.0)))) return vec4(0.0);\n"
    "  return texture(umbriel_previous_texture, p);\n"
    "}\n"
    "vec4 umbriel_palette_at(float t) {\n"
    "  if (umbriel_palette_count <= 0) return vec4(0.0);\n"
    "  float span = float(umbriel_palette_count);\n"
    "  float scaled = fract(t) * span;\n"
    "  float index = floor(scaled);\n"
    "  float next = mod(index + 1.0, span);\n"
    "  vec4 from = umbriel_palette[0];\n"
    "  vec4 to = umbriel_palette[0];\n"
    "  for (int i = 0; i < 4; i++) {\n"
    "    if (i >= umbriel_palette_count) break;\n"
    "    if (float(i) == index) from = umbriel_palette[i];\n"
    "    if (float(i) == next) to = umbriel_palette[i];\n"
    "  }\n"
    "  return mix(from, to, scaled - index);\n"
    "}\n";

static const char kAnimationSection[] =
    "#define umbriel_clamped_progress clamp(umbriel_progress, 0.0, 1.0)\n";
static const char kAnimationSuffix[] = "\nvoid main() { frag_color = animation(v_texcoord); }\n";

static const char kBorderSection[] =
    "float umbriel_border_distance(vec2 uv) {\n"
    "  vec2 half_size = umbriel_border_hole.zw * umbriel_size * 0.5;\n"
    "  vec2 p = (uv - umbriel_border_hole.xy) * umbriel_size - half_size;\n"
    "  float r = p.y < 0.0 ? (p.x < 0.0 ? umbriel_border_radius.x : umbriel_border_radius.y)\n"
    "                      : (p.x < 0.0 ? umbriel_border_radius.w : umbriel_border_radius.z);\n"
    "  r = min(r, min(half_size.x, half_size.y));\n"
    "  return umbriel_rounded_rect_distance(p, half_size, r);\n"
    "}\n";
static const char kBorderSuffix[] =
    "\nvoid main() {\n"
    "  vec4 c = border(v_texcoord);\n"
    "  frag_color = c * smoothstep(-0.5, 0.5, umbriel_border_distance(v_texcoord) * umbriel_scale);\n"
    "}\n";

static const char kMaskSection[] =
    "float umbriel_mask(vec2 uv) {\n"
    "  vec2 half_size = umbriel_size * 0.5;\n"
    "  vec2 p = uv * umbriel_size - half_size;\n"
    "  float r = p.y < 0.0 ? (p.x < 0.0 ? umbriel_corner_radius.x : umbriel_corner_radius.y)\n"
    "                      : (p.x < 0.0 ? umbriel_corner_radius.w : umbriel_corner_radius.z);\n"
    "  r = min(r, min(half_size.x, half_size.y));\n"
    "  float d = umbriel_rounded_rect_distance(p, half_size, r);\n"
    "  return 1.0 - smoothstep(-0.5, 0.5, d * umbriel_scale);\n"
    "}\n";
static const char kWindowSuffix[] =
    "\nvoid main() { frag_color = mix(umbriel_sample_backdrop(v_texcoord), "
    "window(v_texcoord), umbriel_apply_mask ? umbriel_mask(v_texcoord) : 1.0); }\n";

static const char kBackdropSection[] =
    "vec4 umbriel_sample_backdrop(vec2 uv) {\n"
    "  vec2 p = (vec3(uv, 1.0) * umbriel_raw_sample_matrix).xy;\n"
    "  return texture(umbriel_raw_texture, clamp(p, umbriel_backdrop_bounds.xy, umbriel_backdrop_bounds.zw));\n"
    "}\n"
    "vec4 umbriel_sample_blurred(vec2 uv) {\n"
    "  vec2 p = (vec3(uv, 1.0) * umbriel_blurred_sample_matrix).xy;\n"
    "  return texture(umbriel_blurred_texture, clamp(p, umbriel_blurred_bounds.xy, umbriel_blurred_bounds.zw));\n"
    "}\n";
static const char kBackdropSuffix[] = "\nvoid main() { frag_color = backdrop(v_texcoord); }\n";
static const char kScreenSuffix[] = "\nvoid main() { frag_color = screen(v_texcoord); }\n";
static const char kCursorSuffix[] =
    "\nvoid main() { frag_color = mix(umbriel_sample(v_texcoord), cursor(v_texcoord), umbriel_mask(v_texcoord)); }\n";

static const char* kind_name(enum fx_effect_kind kind) {
  switch (kind) {
  case FX_EFFECT_ANIMATION:
    return "animation";
  case FX_EFFECT_BORDER:
    return "border";
  case FX_EFFECT_WINDOW:
    return "window";
  case FX_EFFECT_BACKDROP:
    return "backdrop";
  case FX_EFFECT_SCREEN:
    return "screen";
  case FX_EFFECT_CURSOR:
    return "cursor";
  }
  return "effect";
}

static void kind_sections(enum fx_effect_kind kind, const char** section, const char** extra, const char** suffix) {
  *extra = "";
  switch (kind) {
  case FX_EFFECT_ANIMATION:
    *section = kAnimationSection;
    *suffix = kAnimationSuffix;
    return;
  case FX_EFFECT_BORDER:
    *section = kBorderSection;
    *suffix = kBorderSuffix;
    return;
  case FX_EFFECT_WINDOW:
    *section = kMaskSection;
    *extra = kBackdropSection;
    *suffix = kWindowSuffix;
    return;
  case FX_EFFECT_BACKDROP:
    *section = kBackdropSection;
    *suffix = kBackdropSuffix;
    return;
  case FX_EFFECT_SCREEN:
    *section = "";
    *suffix = kScreenSuffix;
    return;
  case FX_EFFECT_CURSOR:
    *section = kMaskSection;
    *suffix = kCursorSuffix;
    return;
  }
  *section = "";
  *suffix = "";
}

static void destroy_vk_resources(struct fx_effect_shader* shader) {
  if (shader->renderer == NULL || shader->renderer->vk == NULL || shader->renderer->vk->dev == VK_NULL_HANDLE) {
    return;
  }
  VkDevice dev = shader->renderer->vk->dev;
  for (unsigned i = 0; i < shader->pipeline_count; i++) {
    if (shader->pipelines[i].pipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(dev, shader->pipelines[i].pipeline, NULL);
      shader->pipelines[i].pipeline = VK_NULL_HANDLE;
    }
  }
  free(shader->pipelines);
  shader->pipelines = NULL;
  shader->pipeline_count = 0;
  shader->pipeline_cap = 0;
  if (shader->frag_module != VK_NULL_HANDLE) {
    vkDestroyShaderModule(dev, shader->frag_module, NULL);
    shader->frag_module = VK_NULL_HANDLE;
  }
}

static void effect_renderer_destroy(struct wl_listener* listener, void* data) {
  (void)data;
  struct fx_effect_shader* shader = wl_container_of(listener, shader, destroy);
  fx_effect_shader_ref(shader);
  fx_renderer_wait_all_slots(shader->renderer);
  destroy_vk_resources(shader);
  shader->renderer = NULL;
  wl_list_remove(&shader->destroy.link);
  fx_effect_shader_unref(shader);
}

struct fx_effect_shader* fx_effect_shader_ref(struct fx_effect_shader* shader) {
  if (shader != NULL) {
    shader->references++;
  }
  return shader;
}

bool fx_effect_shader_append_pass(struct fx_effect_shader* shader, struct fx_effect_shader* pass) {
  if (shader == NULL
      || pass == NULL
      || shader == pass
      || shader->references != 1
      || shader->pass_count >= FX_MATERIAL_MAX_PASSES - 1
      || pass->pass_count != 0
      || (shader->kind != FX_EFFECT_WINDOW && shader->kind != FX_EFFECT_BACKDROP)
      || pass->kind != shader->kind
      || pass->renderer != shader->renderer) {
    return false;
  }
  shader->passes[shader->pass_count++] = fx_effect_shader_ref(pass);
  shader->uses_history |= pass->uses_history;
  shader->uses_blur |= pass->uses_blur;
  return true;
}

void fx_effect_shader_set_shape_preserving(struct fx_effect_shader* shader, bool shape_preserving) {
  if (shader != NULL) {
    shader->shape_preserving = shape_preserving;
  }
}

void fx_effect_shader_set_bounded(struct fx_effect_shader* shader, bool bounded) {
  if (shader != NULL) {
    shader->bounded = bounded;
  }
}

void fx_effect_shader_set_backdrop_input(struct fx_effect_shader* shader, int radius, int passes, int padding) {
  if (shader == NULL || shader->kind != FX_EFFECT_BACKDROP) {
    return;
  }
  shader->backdrop_radius = fminf(16, fmaxf(0, radius));
  shader->backdrop_passes = fminf(5, fmaxf(1, passes));
  shader->backdrop_padding = fminf(256, fmaxf(0, padding));
  for (unsigned i = 0; i < shader->pass_count; ++i) {
    fx_effect_shader_set_backdrop_input(shader->passes[i], radius, passes, padding);
  }
}

struct blur_data fx_effect_shader_backdrop_blur(const struct fx_effect_shader* shader, float scale) {
  return (struct blur_data){
      .radius = shader->backdrop_radius * scale,
      .num_passes = shader->backdrop_passes,
      .brightness = 1,
      .contrast = 1,
      .saturation = 1,
  };
}

int fx_effect_shader_backdrop_support(const struct fx_effect_shader* shader, float scale) {
  if (shader == NULL || shader->kind != FX_EFFECT_BACKDROP) {
    return 0;
  }
  struct blur_data blur = fx_effect_shader_backdrop_blur(shader, scale);
  return (int)ceilf(shader->backdrop_padding * scale) + blur_data_calc_size(&blur);
}

enum fx_effect_kind fx_effect_shader_kind(const struct fx_effect_shader* shader) { return shader->kind; }

void fx_effect_shader_unref(struct fx_effect_shader* shader) {
  if (shader == NULL || --shader->references != 0) {
    return;
  }
  if (shader->renderer != NULL) {
    destroy_vk_resources(shader);
    wl_list_remove(&shader->destroy.link);
  }
  for (unsigned i = 0; i < shader->pass_count; ++i) {
    fx_effect_shader_unref(shader->passes[i]);
  }
  free(shader->uniform_table);
  free(shader->pipelines);
  free(shader);
}

VkPipeline fx_effect_shader_get_pipeline(
    struct fx_effect_shader* shader, VkFormat color_format, enum fx_vk_blend_mode blend
) {
  if (shader == NULL || shader->renderer == NULL || shader->frag_module == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  enum fx_vk_blend_mode key_blend = fx_vk_pipeline_key_blend(shader->renderer->vk, blend);
  for (unsigned i = 0; i < shader->pipeline_count; i++) {
    if (shader->pipelines[i].format == color_format && shader->pipelines[i].blend == key_blend) {
      return shader->pipelines[i].pipeline;
    }
  }
  if (shader->pipeline_count == shader->pipeline_cap) {
    unsigned new_cap = shader->pipeline_cap == 0 ? 8 : shader->pipeline_cap * 2;
    struct fx_effect_pipeline_entry* next = realloc(shader->pipelines, new_cap * sizeof(*next));
    if (next == NULL) {
      return VK_NULL_HANDLE;
    }
    shader->pipelines = next;
    shader->pipeline_cap = new_cap;
  }
  VkPipeline pipe = fx_vk_create_graphics_pipeline(
      shader->renderer->vk, shader->renderer->shaders.vert, shader->frag_module, color_format, key_blend
  );
  if (pipe == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  shader->pipelines[shader->pipeline_count++] = (struct fx_effect_pipeline_entry){
      .format = color_format,
      .blend = key_blend,
      .pipeline = pipe,
  };
  return pipe;
}

static uint64_t uniform_name_hash(const char* name) {
  uint64_t h = 14695981039346656037ull;
  for (const unsigned char* p = (const unsigned char*)name; *p != '\0'; p++) {
    h ^= (uint64_t)*p;
    h *= 1099511628211ull;
  }
  return h;
}

static int32_t find_uniform_index_linear(const struct fx_effect_shader* shader, const char* name) {
  for (unsigned i = 0; i < shader->uniform_count; i++) {
    if (strcmp(shader->uniforms[i].name, name) == 0) {
      return (int32_t)i;
    }
  }
  return -1;
}

static int32_t find_uniform_index(const struct fx_effect_shader* shader, const char* name) {
  if (shader->uniform_table == NULL || shader->uniform_table_cap == 0 || name == NULL) {
    return -1;
  }
  uint32_t mask = shader->uniform_table_cap - 1;
  uint32_t slot = (uint32_t)uniform_name_hash(name) & mask;
  for (;;) {
    int32_t idx = shader->uniform_table[slot];
    if (idx < 0) {
      return -1;
    }
    if (strcmp(shader->uniforms[idx].name, name) == 0) {
      return idx;
    }
    slot = (slot + 1) & mask;
  }
}

static bool build_uniform_index(struct fx_effect_shader* shader) {
  shader->idx_palette_count = -1;
  shader->idx_time = -1;
  shader->idx_live_available = -1;
  free(shader->uniform_table);
  shader->uniform_table = NULL;
  shader->uniform_table_cap = 0;

  if (shader->uniform_count == 0) {
    return true;
  }
  uint32_t cap = 16;
  while (cap < shader->uniform_count * 2u) {
    cap *= 2u;
  }
  int32_t* table = malloc((size_t)cap * sizeof(*table));
  if (table == NULL) {
    return false;
  }
  for (uint32_t i = 0; i < cap; i++) {
    table[i] = -1;
  }
  uint32_t mask = cap - 1;
  for (unsigned i = 0; i < shader->uniform_count; i++) {
    uint32_t slot = (uint32_t)uniform_name_hash(shader->uniforms[i].name) & mask;
    while (table[slot] >= 0) {
      slot = (slot + 1) & mask;
    }
    table[slot] = (int32_t)i;
  }
  shader->uniform_table = table;
  shader->uniform_table_cap = cap;
  shader->idx_palette_count = find_uniform_index(shader, "umbriel_palette_count");
  shader->idx_time = find_uniform_index(shader, "umbriel_time");
  shader->idx_live_available = find_uniform_index(shader, "umbriel_live_available");
  return true;
}

const struct fx_effect_uniform* fx_effect_shader_uniform(const struct fx_effect_shader* shader, const char* name) {
  int32_t idx = find_uniform_index(shader, name);
  return idx >= 0 ? &shader->uniforms[idx] : NULL;
}

bool fx_effect_shader_reads(const struct fx_effect_shader* shader, const char* uniform) {
  if (shader == NULL) {
    return false;
  }
  if (fx_effect_shader_uniform(shader, uniform) != NULL) {
    return true;
  }
  for (unsigned i = 0; i < shader->pass_count; ++i) {
    if (fx_effect_shader_reads(shader->passes[i], uniform)) {
      return true;
    }
  }
  return false;
}

bool fx_effect_shader_uses_history(const struct fx_effect_shader* shader) {
  return shader != NULL && shader->uses_history;
}

bool fx_effect_shader_cacheable(const struct fx_effect_shader* shader) {
  return shader != NULL
      && !fx_effect_shader_uses_history(shader)
      && !fx_effect_shader_reads(shader, "umbriel_audio_bands")
      && !fx_effect_shader_reads(shader, "umbriel_audio_ready");
}

static void fx_effect_shader_bind_uniform_at(
    struct fx_effect_shader* shader, int32_t idx, enum fx_uniform_type type, unsigned element_count,
    const void* data, size_t data_bytes
) {
  if (shader == NULL || idx < 0 || (unsigned)idx >= shader->uniform_count) {
    return;
  }
  struct fx_effect_uniform* cached = &shader->uniforms[idx];
  const unsigned components = fx_uniform_components(type);
  const size_t component_bytes = type == FX_UNIFORM_INT || type == FX_UNIFORM_BOOL ? sizeof(int32_t) : sizeof(float);
  const size_t capacity = data_bytes / component_bytes / components;
  if (cached->type != type || element_count == 0 || element_count > capacity || data == NULL) {
    if (!cached->warned) {
      cached->warned = true;
      wlr_log(
          WLR_ERROR, "Effect uniform '%s' does not match the program's declaration or its own storage; ignoring it",
          cached->name
      );
    }
    return;
  }
  const unsigned active_count = cached->count;
  const unsigned count = element_count < active_count ? element_count : active_count;
  if (element_count > active_count) {
    if (!cached->warned) {
      cached->warned = true;
      wlr_log(
          WLR_INFO, "Effect shader '%s': uniform '%s' supplies %u elements, the program reads %u; binding %u",
          shader->label, cached->name, element_count, active_count, active_count
      );
    }
  }
  const size_t elem_bytes = components * component_bytes;
  const uint8_t* src = (const uint8_t*)data;
  for (unsigned i = 0; i < count; i++) {
    size_t dst_off = (size_t)cached->offset + (size_t)i * cached->stride;
    if (dst_off + elem_bytes <= sizeof(shader->ubo_data)) {
      memcpy(shader->ubo_data + dst_off, src + (size_t)i * elem_bytes, elem_bytes);
    }
  }
}

void fx_effect_shader_bind_uniform_data(
    struct fx_effect_shader* shader, const char* name, enum fx_uniform_type type, unsigned element_count,
    const void* data, size_t data_bytes
) {
  fx_effect_shader_bind_uniform_at(shader, find_uniform_index(shader, name), type, element_count, data, data_bytes);
}

void fx_effect_shader_bind_uniform(struct fx_effect_shader* shader, const struct fx_uniform* uniform) {
  const bool integer = uniform->type == FX_UNIFORM_INT || uniform->type == FX_UNIFORM_BOOL;
  fx_effect_shader_bind_uniform_data(
      shader, uniform->name, uniform->type, uniform->count,
      integer ? (const void*)uniform->ints : (const void*)uniform->floats,
      integer ? sizeof(uniform->ints) : sizeof(uniform->floats)
  );
}

static void reset_optional_uniforms(struct fx_effect_shader* shader) {
  static const int32_t zero_int = 0;
  static const float zero_float = 0.0f;
  fx_effect_shader_bind_uniform_at(
      shader, shader->idx_palette_count, FX_UNIFORM_INT, 1, &zero_int, sizeof(zero_int)
  );
  fx_effect_shader_bind_uniform_at(
      shader, shader->idx_time, FX_UNIFORM_FLOAT, 1, &zero_float, sizeof(zero_float)
  );
}

static void reset_screen_uniforms(struct fx_effect_shader* shader) {
  if (shader->kind != FX_EFFECT_SCREEN) {
    return;
  }
  static const float zeros[FX_UNIFORM_FLOATS_MAX] = {0};
  for (unsigned i = 0; i < shader->uniform_count; i++) {
    const struct fx_effect_uniform* cached = &shader->uniforms[i];
    if (strncmp(cached->name, "umbriel_", 8) == 0 && (int32_t)i != shader->idx_live_available) {
      continue;
    }
    enum fx_uniform_type type = cached->type;
    if (type != FX_UNIFORM_FLOAT && type != FX_UNIFORM_VEC2 && type != FX_UNIFORM_VEC3 && type != FX_UNIFORM_VEC4) {
      continue;
    }
    const unsigned capacity = FX_UNIFORM_FLOATS_MAX / fx_uniform_components(type);
    const unsigned count = cached->count < capacity ? cached->count : capacity;
    fx_effect_shader_bind_uniform_at(shader, (int32_t)i, type, count, zeros, sizeof(zeros));
  }
}

void fx_effect_shader_bind_parameters(
    struct fx_effect_shader* shader, const struct fx_animation_parameters* parameters
) {
  reset_optional_uniforms(shader);
  reset_screen_uniforms(shader);
  for (unsigned i = 0; i < parameters->uniform_count && i < FX_UNIFORMS_MAX; i++) {
    fx_effect_shader_bind_uniform(shader, &parameters->uniforms[i]);
  }
}

// std140 UBO builder for built-in + hoisted user uniforms.
struct ubo_builder {
  struct fx_effect_shader* shader;
  char glsl[8192];
  size_t glsl_len;
  uint32_t offset;
  bool overflow;
};

static uint32_t align_up(uint32_t val, uint32_t align) {
  return (val + align - 1) & ~(align - 1);
}

static void ubo_append_glsl(struct ubo_builder* b, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  if (b->glsl_len < sizeof(b->glsl)) {
    int n = vsnprintf(b->glsl + b->glsl_len, sizeof(b->glsl) - b->glsl_len, fmt, ap);
    if (n > 0) {
      size_t rem = sizeof(b->glsl) - b->glsl_len - 1;
      if ((size_t)n > rem) {
        b->overflow = true;
      } else {
        b->glsl_len += (size_t)n;
      }
    }
  }
  va_end(ap);
}

static void ubo_add_mat3(struct ubo_builder* b, const char* name) {
  b->offset = align_up(b->offset, 16);
  ubo_append_glsl(b, "  mat3 %s;\n", name);
  b->offset += 48; // 3 columns * 16 bytes in std140
}

static const char* uniform_type_glsl(enum fx_uniform_type type) {
  switch (type) {
  case FX_UNIFORM_FLOAT:
    return "float";
  case FX_UNIFORM_VEC2:
    return "vec2";
  case FX_UNIFORM_VEC3:
    return "vec3";
  case FX_UNIFORM_VEC4:
    return "vec4";
  case FX_UNIFORM_INT:
    return "int";
  case FX_UNIFORM_BOOL:
    return "bool";
  }
  return "float";
}

static void ubo_add_field(
    struct ubo_builder* b, const char* name, enum fx_uniform_type type, unsigned count, bool is_array, bool register_cache
) {
  uint32_t align = 4;
  uint32_t elem_size = 4;
  switch (type) {
  case FX_UNIFORM_FLOAT:
  case FX_UNIFORM_INT:
  case FX_UNIFORM_BOOL:
    align = 4;
    elem_size = 4;
    break;
  case FX_UNIFORM_VEC2:
    align = 8;
    elem_size = 8;
    break;
  case FX_UNIFORM_VEC3:
    align = 16;
    elem_size = 12;
    break;
  case FX_UNIFORM_VEC4:
    align = 16;
    elem_size = 16;
    break;
  }
  uint32_t stride = is_array ? 16 : elem_size;
  if (is_array) {
    align = 16;
  }
  b->offset = align_up(b->offset, align);
  uint32_t field_off = b->offset;
  uint64_t size = is_array ? (uint64_t)stride * count : (uint64_t)elem_size;
  if (size > (uint64_t)UINT32_MAX - b->offset || (uint64_t)b->offset + size > sizeof(b->shader->ubo_data)) {
    b->overflow = true;
    return;
  }
  if (is_array) {
    ubo_append_glsl(b, "  %s %s[%u];\n", uniform_type_glsl(type), name, count);
    b->offset += (uint32_t)size;
  } else {
    ubo_append_glsl(b, "  %s %s;\n", uniform_type_glsl(type), name);
    b->offset += elem_size;
  }
  if (register_cache && b->shader->uniform_count < FX_EFFECT_UNIFORM_CACHE && strlen(name) < FX_UNIFORM_NAME_MAX) {
    struct fx_effect_uniform* u = &b->shader->uniforms[b->shader->uniform_count++];
    memset(u, 0, sizeof(*u));
    strcpy(u->name, name);
    u->type = type;
    u->count = count;
    u->offset = field_off;
    u->stride = stride;
  }
}

static bool parse_uniform_type(const char* tok, enum fx_uniform_type* out) {
  if (strcmp(tok, "float") == 0) {
    *out = FX_UNIFORM_FLOAT;
    return true;
  }
  if (strcmp(tok, "vec2") == 0) {
    *out = FX_UNIFORM_VEC2;
    return true;
  }
  if (strcmp(tok, "vec3") == 0) {
    *out = FX_UNIFORM_VEC3;
    return true;
  }
  if (strcmp(tok, "vec4") == 0) {
    *out = FX_UNIFORM_VEC4;
    return true;
  }
  if (strcmp(tok, "int") == 0) {
    *out = FX_UNIFORM_INT;
    return true;
  }
  if (strcmp(tok, "bool") == 0) {
    *out = FX_UNIFORM_BOOL;
    return true;
  }
  return false;
}

static char* strip_glsl_comments(const char* source) {
  size_t len = strlen(source);
  char* out = malloc(len + 1);
  if (out == NULL) {
    return NULL;
  }
  size_t i = 0;
  while (i < len) {
    if (source[i] == '/' && i + 1 < len && source[i + 1] == '/') {
      out[i++] = ' ';
      out[i++] = ' ';
      while (i < len && source[i] != '\n') {
        out[i++] = ' ';
      }
    } else if (source[i] == '/' && i + 1 < len && source[i + 1] == '*') {
      out[i++] = ' ';
      out[i++] = ' ';
      while (i < len) {
        if (source[i] == '*' && i + 1 < len && source[i + 1] == '/') {
          out[i++] = ' ';
          out[i++] = ' ';
          break;
        }
        out[i] = source[i] == '\n' ? '\n' : ' ';
        i++;
      }
    } else {
      out[i] = source[i];
      i++;
    }
  }
  out[len] = '\0';
  return out;
}

static bool source_mentions(const char* src, const char* ident) {
  size_t len = strlen(ident);
  const char* p = src;
  while ((p = strstr(p, ident)) != NULL) {
    bool left_ok = (p == src) || (!isalnum((unsigned char)p[-1]) && p[-1] != '_');
    bool right_ok = (!isalnum((unsigned char)p[len]) && p[len] != '_');
    if (left_ok && right_ok) {
      return true;
    }
    p += len;
  }
  return false;
}

static const char kUserLine[] = "#line 1 1\n";

static char* effect_source(
    const char* source, const char* corner_define, const char* corner_shape,
    const char* section, const char* extra, const char* suffix
) {
  size_t size = sizeof(kHeader) + sizeof(kPreambleHelpers) + sizeof(kUserLine)
      + strlen(source) + strlen(corner_define) + strlen(corner_shape) + strlen(section)
      + strlen(extra) + strlen(suffix);
  char* fragment = malloc(size);
  if (fragment != NULL) {
    snprintf(
        fragment, size, "%s%s%s%s%s%s%s%s%s",
        kHeader, kPreambleHelpers, corner_define, corner_shape, section, extra, kUserLine, source, suffix
    );
  }
  return fragment;
}

static char* insert_ubo(const char* source, const char* glsl, size_t glsl_len) {
  const char* body = strchr(source, '\n') + 1;
  size_t header_size = (size_t)(body - source);
  size_t size = strlen(source) + glsl_len + sizeof("};\n");
  char* fragment = malloc(size);
  if (fragment != NULL) {
    memcpy(fragment, source, header_size);
    memcpy(fragment + header_size, glsl, glsl_len);
    strcpy(fragment + header_size + glsl_len, "};\n");
    strcpy(fragment + header_size + glsl_len + sizeof("};\n") - 1, body);
  }
  return fragment;
}

static shaderc_compilation_result_t compile_effect_source(
    const char* source, const char* label, bool preprocess
) {
  shaderc_compiler_t compiler = shaderc_compiler_initialize();
  shaderc_compile_options_t options = shaderc_compile_options_initialize();
  shaderc_compilation_result_t result = NULL;
  if (compiler != NULL && options != NULL) {
    if (preprocess) {
      shaderc_compile_options_set_target_env(options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
      result = shaderc_compile_into_preprocessed_text(
          compiler, source, strlen(source), shaderc_glsl_fragment_shader, label, "main", options
      );
    } else {
      // The OpenGL target accepts ES-style standalone uniforms. This module is used only for reflection.
      shaderc_compile_options_set_target_env(options, shaderc_target_env_opengl, shaderc_env_version_opengl_4_5);
      shaderc_compile_options_set_auto_map_locations(options, true);
      result = shaderc_compile_into_spv(
          compiler, source, strlen(source), shaderc_glsl_fragment_shader, label, "main", options
      );
    }
  }
  shaderc_compile_options_release(options);
  shaderc_compiler_release(compiler);
  if (result != NULL && shaderc_result_get_compilation_status(result) != shaderc_compilation_status_success) {
    wlr_log(WLR_ERROR, "Effect shader '%s': %s", label, shaderc_result_get_error_message(result));
    shaderc_result_release(result);
    return NULL;
  }
  return result;
}

static const uint32_t* spirv_definition(
    const uint32_t* code, size_t words, SpvOp opcode, uint32_t id, size_t id_word
) {
  for (size_t i = 5; i < words;) {
    const uint32_t* inst = &code[i];
    size_t count = inst[0] >> SpvWordCountShift;
    if (count == 0 || count > words - i) {
      break;
    }
    if (count >= 4 && (inst[0] & SpvOpCodeMask) == opcode && inst[id_word] == id) {
      return inst;
    }
    i += count;
  }
  return NULL;
}

static uint32_t reflected_array_count(shaderc_compilation_result_t result, const char* name) {
  const uint32_t* code = (const uint32_t*)shaderc_result_get_bytes(result);
  size_t words = shaderc_result_get_length(result) / sizeof(*code);
  size_t name_len = strlen(name) + 1;
  for (size_t i = 5; i < words;) {
    const uint32_t* inst = &code[i];
    size_t count = inst[0] >> SpvWordCountShift;
    if (count == 0 || count > words - i) {
      break;
    }
    if ((inst[0] & SpvOpCodeMask) == SpvOpName && count >= 3
        && name_len <= (count - 2) * sizeof(*inst) && memcmp(&inst[2], name, name_len) == 0) {
      const uint32_t* variable = spirv_definition(code, words, SpvOpVariable, inst[1], 2);
      if (variable != NULL && variable[3] == SpvStorageClassUniformConstant) {
        const uint32_t* pointer = spirv_definition(code, words, SpvOpTypePointer, variable[1], 1);
        const uint32_t* array = pointer != NULL ? spirv_definition(code, words, SpvOpTypeArray, pointer[3], 1) : NULL;
        const uint32_t* length = array != NULL ? spirv_definition(code, words, SpvOpConstant, array[3], 2) : NULL;
        return length != NULL ? length[3] : 0;
      }
    }
    i += count;
  }
  return 0;
}

static char* glsl_space(char* p) {
  while (isspace((unsigned char)*p)) {
    p++;
  }
  return p;
}

static char* glsl_identifier_end(char* p) {
  if (isalpha((unsigned char)*p) || *p == '_') {
    do {
      p++;
    } while (isalnum((unsigned char)*p) || *p == '_');
  }
  return p;
}

static bool glsl_token_is(const char* start, const char* end, const char* token) {
  return (size_t)(end - start) == strlen(token) && memcmp(start, token, (size_t)(end - start)) == 0;
}

static char* glsl_array_end(char* p) {
  unsigned depth = 0;
  for (; *p != '\0'; p++) {
    if (*p == '[') {
      depth++;
    } else if (*p == ']' && --depth == 0) {
      return p;
    }
  }
  return NULL;
}

static bool lower_uniforms(const char* original, char* user, struct ubo_builder* b) {
  shaderc_compilation_result_t reflection = NULL;
  const char* label = b->shader->label;
  size_t builtin_glsl_len = b->glsl_len;
  unsigned depth = 0;
  for (char* p = user; *p != '\0';) {
    if (*p == '#') {
      p += strcspn(p, "\n");
      continue;
    }
    if (*p == '{') {
      depth++;
    } else if (*p == '}' && depth > 0) {
      depth--;
    }
    char* end = glsl_identifier_end(p);
    if (depth != 0 || !glsl_token_is(p, end, "uniform")) {
      p = end != p ? end : p + 1;
      continue;
    }
    char* start = p;
    p = glsl_space(end);
    end = glsl_identifier_end(p);
    if (glsl_token_is(p, end, "highp") || glsl_token_is(p, end, "mediump") || glsl_token_is(p, end, "lowp")) {
      p = glsl_space(end);
      end = glsl_identifier_end(p);
    }
    char saved = *end;
    *end = '\0';
    enum fx_uniform_type type;
    bool supported = parse_uniform_type(p, &type);
    *end = saved;
    if (!supported) {
      p = end;
      continue;
    }

    p = glsl_space(end);
    for (;;) {
      char* name = p;
      char* name_end = glsl_identifier_end(name);
      p = glsl_space(name_end);
      bool array = *p == '[';
      uint32_t count = 1;
      if (array) {
        char* close = glsl_array_end(p);
        if (close == NULL) {
          goto invalid;
        }
        char* number = glsl_space(p + 1);
        char* number_end = NULL;
        unsigned long value = strtoul(number, &number_end, 0);
        count = 0;
        if (isdigit((unsigned char)*number) && glsl_space(number_end) == close && value <= UINT32_MAX) {
          count = (uint32_t)value;
        }
        if (count == 0) {
          if (reflection == NULL) {
            char* probe = insert_ubo(original, b->glsl, builtin_glsl_len);
            if (probe == NULL) {
              goto invalid;
            }
            reflection = compile_effect_source(probe, label, false);
            free(probe);
            if (reflection == NULL) {
              goto invalid;
            }
          }
          saved = *name_end;
          *name_end = '\0';
          count = reflected_array_count(reflection, name);
          *name_end = saved;
          if (count == 0) {
            goto invalid;
          }
        }
        p = glsl_space(close + 1);
      }
      if (name_end == name || (*p != ',' && *p != ';')) {
        goto invalid;
      }
      char delimiter = *p++;
      saved = *name_end;
      *name_end = '\0';
      if (find_uniform_index_linear(b->shader, name) < 0) {
        ubo_add_field(b, name, type, count, array, true);
      }
      *name_end = saved;
      if (delimiter == ';') {
        break;
      }
      p = glsl_space(p);
    }
    for (char* token = start; token < p; token++) {
      if (*token != '\n') {
        *token = ' ';
      }
    }
  }
  shaderc_result_release(reflection);
  return true;

invalid:
  shaderc_result_release(reflection);
  wlr_log(WLR_ERROR, "Effect shader '%s' contains an invalid uniform declaration", label);
  return false;
}

#define FX_EFFECT_CACHE_TAG "umbrielfx-effect-v1"
#define FX_EFFECT_CACHE_MAGIC 0x58464555u
#define FX_EFFECT_CACHE_VERSION 1u
#define FX_EFFECT_CACHE_MAX_SPIRV (4u * 1024u * 1024u)
#define FX_EFFECT_CACHE_SPIRV_MAGIC 0x07230203u
#define FX_EFFECT_CACHE_FLAG_HISTORY (1u << 0)
#define FX_EFFECT_CACHE_FLAG_BLUR (1u << 1)

struct fx_effect_cache_header {
  uint32_t magic;
  uint32_t version;
  uint32_t kind;
  uint32_t flags;
  uint32_t ubo_size;
  uint32_t uniform_count;
  uint32_t spirv_bytes;
  uint32_t reserved;
};

struct fx_effect_cache_uniform {
  char name[FX_UNIFORM_NAME_MAX];
  uint32_t type;
  uint32_t count;
  uint32_t offset;
  uint32_t stride;
};

static uint64_t effect_fnv1a_64_update(uint64_t h, const void* data, size_t len) {
  const uint8_t* p = (const uint8_t*)data;
  for (size_t i = 0; i < len; i++) {
    h ^= (uint64_t)p[i];
    h *= 1099511628211ull;
  }
  return h;
}

static char* resolve_effect_cache_path(enum fx_effect_kind kind, const char* source_text, size_t src_len) {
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

  const char tag[] = FX_EFFECT_CACHE_TAG;
  uint32_t kind_u32 = (uint32_t)kind;
  uint64_t h1 = 14695981039346656037ull;
  h1 = effect_fnv1a_64_update(h1, tag, sizeof(tag));
  h1 = effect_fnv1a_64_update(h1, &kind_u32, sizeof(kind_u32));
  h1 = effect_fnv1a_64_update(h1, source_text, src_len);

  uint64_t h2 = 0x9e3779b97f4a7c15ull;
  h2 = effect_fnv1a_64_update(h2, &kind_u32, sizeof(kind_u32));
  h2 = effect_fnv1a_64_update(h2, source_text, src_len);
  h2 = effect_fnv1a_64_update(h2, tag, sizeof(tag));

  char filename[64];
  snprintf(filename, sizeof(filename), "/efx-%016llx%016llx.bin", (unsigned long long)h1, (unsigned long long)h2);
  size_t len = strlen(base) + strlen(dir) + strlen(filename) + 1;
  char* path = malloc(len);
  if (!path) {
    return NULL;
  }
  snprintf(path, len, "%s%s%s", base, dir, filename);
  return path;
}

static bool effect_read_all(int fd, void* dst, size_t size) {
  uint8_t* p = (uint8_t*)dst;
  size_t off = 0;
  while (off < size) {
    ssize_t n = read(fd, p + off, size - off);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      return false;
    }
    off += (size_t)n;
  }
  return true;
}

static bool effect_write_all(int fd, const void* src, size_t size) {
  const uint8_t* p = (const uint8_t*)src;
  size_t off = 0;
  while (off < size) {
    ssize_t n = write(fd, p + off, size - off);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) {
        continue;
      }
      return false;
    }
    off += (size_t)n;
  }
  return true;
}

static bool load_cached_effect_shader(
    struct fx_vk_device* vk, const char* path, enum fx_effect_kind kind, struct fx_effect_shader* shader
) {
  if (!path) {
    return false;
  }
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    return false;
  }

  bool ok = false;
  struct stat st;
  const size_t max_file_size = sizeof(struct fx_effect_cache_header)
      + FX_EFFECT_UNIFORM_CACHE * sizeof(struct fx_effect_cache_uniform) + FX_EFFECT_CACHE_MAX_SPIRV;
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= (off_t)sizeof(struct fx_effect_cache_header)
      && (uint64_t)st.st_size <= max_file_size) {
    struct fx_effect_cache_header hdr;
    if (effect_read_all(fd, &hdr, sizeof(hdr))
        && hdr.magic == FX_EFFECT_CACHE_MAGIC
        && hdr.version == FX_EFFECT_CACHE_VERSION
        && hdr.kind == (uint32_t)kind
        && hdr.reserved == 0
        && (hdr.flags & ~(FX_EFFECT_CACHE_FLAG_HISTORY | FX_EFFECT_CACHE_FLAG_BLUR)) == 0
        && hdr.ubo_size <= sizeof(shader->ubo_data)
        && (hdr.ubo_size % 16) == 0
        && hdr.uniform_count <= FX_EFFECT_UNIFORM_CACHE
        && hdr.spirv_bytes >= 20
        && (hdr.spirv_bytes % 4) == 0
        && hdr.spirv_bytes <= FX_EFFECT_CACHE_MAX_SPIRV) {
      size_t uniforms_bytes = (size_t)hdr.uniform_count * sizeof(struct fx_effect_cache_uniform);
      size_t expected_size = sizeof(hdr) + uniforms_bytes + hdr.spirv_bytes;
      if ((uint64_t)st.st_size == expected_size) {
        struct fx_effect_cache_uniform cached_uniforms[FX_EFFECT_UNIFORM_CACHE];
        uint32_t* spirv = malloc(hdr.spirv_bytes);
        if (spirv != NULL
            && (uniforms_bytes == 0 || effect_read_all(fd, cached_uniforms, uniforms_bytes))
            && effect_read_all(fd, spirv, hdr.spirv_bytes)
            && spirv[0] == FX_EFFECT_CACHE_SPIRV_MAGIC) {
          bool uniforms_valid = true;
          for (uint32_t i = 0; i < hdr.uniform_count; i++) {
            const struct fx_effect_cache_uniform* cu = &cached_uniforms[i];
            if (cu->name[0] == '\0'
                || memchr(cu->name, '\0', sizeof(cu->name)) == NULL
                || cu->type > FX_UNIFORM_BOOL
                || cu->count == 0
                || cu->offset > hdr.ubo_size) {
              uniforms_valid = false;
              break;
            }
          }
          if (uniforms_valid) {
            VkShaderModule mod = fx_vk_create_shader_module(vk, spirv, hdr.spirv_bytes);
            if (mod != VK_NULL_HANDLE) {
              shader->frag_module = mod;
              shader->uses_history = (hdr.flags & FX_EFFECT_CACHE_FLAG_HISTORY) != 0;
              shader->uses_blur = (hdr.flags & FX_EFFECT_CACHE_FLAG_BLUR) != 0;
              shader->ubo_size = hdr.ubo_size;
              shader->uniform_count = hdr.uniform_count;
              for (uint32_t i = 0; i < hdr.uniform_count; i++) {
                struct fx_effect_uniform* dst = &shader->uniforms[i];
                const struct fx_effect_cache_uniform* src = &cached_uniforms[i];
                memset(dst, 0, sizeof(*dst));
                memcpy(dst->name, src->name, sizeof(dst->name));
                dst->type = (enum fx_uniform_type)src->type;
                dst->count = src->count;
                dst->offset = src->offset;
                dst->stride = src->stride;
              }
              ok = true;
            }
          }
        }
        free(spirv);
      }
    }
  }
  close(fd);
  return ok;
}

static void save_cached_effect_shader(
    const char* path, const struct fx_effect_shader* shader, const uint32_t* spirv, size_t spirv_bytes
) {
  if (!path || !shader || !spirv || spirv_bytes < 20 || (spirv_bytes % 4) != 0
      || spirv_bytes > FX_EFFECT_CACHE_MAX_SPIRV || shader->uniform_count > FX_EFFECT_UNIFORM_CACHE) {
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

  struct fx_effect_cache_header hdr = {
      .magic = FX_EFFECT_CACHE_MAGIC,
      .version = FX_EFFECT_CACHE_VERSION,
      .kind = (uint32_t)shader->kind,
      .flags = (shader->uses_history ? FX_EFFECT_CACHE_FLAG_HISTORY : 0u)
          | (shader->uses_blur ? FX_EFFECT_CACHE_FLAG_BLUR : 0u),
      .ubo_size = (uint32_t)shader->ubo_size,
      .uniform_count = shader->uniform_count,
      .spirv_bytes = (uint32_t)spirv_bytes,
      .reserved = 0,
  };

  struct fx_effect_cache_uniform cached_uniforms[FX_EFFECT_UNIFORM_CACHE];
  for (unsigned i = 0; i < shader->uniform_count; i++) {
    const struct fx_effect_uniform* src = &shader->uniforms[i];
    struct fx_effect_cache_uniform* dst = &cached_uniforms[i];
    memset(dst, 0, sizeof(*dst));
    memcpy(dst->name, src->name, sizeof(dst->name));
    dst->type = (uint32_t)src->type;
    dst->count = src->count;
    dst->offset = src->offset;
    dst->stride = src->stride;
  }

  size_t uniforms_bytes = (size_t)shader->uniform_count * sizeof(struct fx_effect_cache_uniform);
  bool write_ok = effect_write_all(fd, &hdr, sizeof(hdr))
      && (uniforms_bytes == 0 || effect_write_all(fd, cached_uniforms, uniforms_bytes))
      && effect_write_all(fd, spirv, spirv_bytes);
  if (close(fd) != 0) {
    write_ok = false;
  }
  if (!write_ok || rename(tmp_path, path) != 0) {
    unlink(tmp_path);
  }
  free(tmp_path);
}

struct fx_effect_shader* fx_effect_shader_create(
    struct wlr_renderer* renderer, enum fx_effect_kind kind, const char* source, const char* label
) {
  if (source == NULL || !wlr_renderer_is_fx(renderer)) {
    return NULL;
  }
  const char* section = NULL;
  const char* extra = NULL;
  const char* suffix = NULL;
  kind_sections(kind, &section, &extra, &suffix);
  const bool corners = section == kBorderSection || section == kMaskSection;
  const char* corner_define = corners ? FX_CORNER_SHAPE_GLSL_DEFINE : "";
  const char* corner_shape = corners ? corner_shape_glsl_src : "";
  struct fx_renderer* fx = fx_get_renderer(renderer);

  struct fx_effect_shader* shader = calloc(1, sizeof(*shader));
  if (shader == NULL) {
    return NULL;
  }
  shader->renderer = fx;
  snprintf(shader->label, sizeof(shader->label), "%s", label != NULL ? label : "");
  shader->kind = kind;
  shader->references = 1;

  char* stripped = strip_glsl_comments(source);
  if (stripped == NULL) {
    free(shader);
    return NULL;
  }

  char* source_text = effect_source(stripped, corner_define, corner_shape, section, extra, suffix);
  bool needs_preprocess = strchr(stripped, '#') != NULL;
  free(stripped);
  if (source_text == NULL) {
    free(shader);
    return NULL;
  }

  char* cache_path = resolve_effect_cache_path(kind, source_text, strlen(source_text));
  if (load_cached_effect_shader(fx->vk, cache_path, kind, shader)) {
    free(cache_path);
    free(source_text);
    if (!build_uniform_index(shader)) {
      destroy_vk_resources(shader);
      free(shader);
      return NULL;
    }
    shader->destroy.notify = effect_renderer_destroy;
    wl_signal_add(&renderer->events.destroy, &shader->destroy);
    return shader;
  }

  if (needs_preprocess) {
    shaderc_compilation_result_t result = compile_effect_source(source_text, shader->label, true);
    free(source_text);
    if (result == NULL) {
      free(cache_path);
      free(shader);
      return NULL;
    }
    source_text = strdup(shaderc_result_get_bytes(result));
    shaderc_result_release(result);
  }
  char* user = source_text != NULL ? strstr(source_text, kUserLine) : NULL;
  if (user == NULL) {
    free(cache_path);
    free(source_text);
    free(shader);
    return NULL;
  }
  user += sizeof(kUserLine) - 1;

  struct ubo_builder b = {.shader = shader};
  ubo_append_glsl(&b, "layout(set = 0, binding = 1, std140) uniform EffectUBO {\n");
  ubo_add_field(&b, "umbriel_corner_shape", FX_UNIFORM_INT, 1, false, true);
  ubo_add_mat3(&b, "umbriel_sample_matrix");
  ubo_add_mat3(&b, "umbriel_previous_sample_matrix");
  ubo_add_mat3(&b, "umbriel_raw_sample_matrix");
  ubo_add_mat3(&b, "umbriel_blurred_sample_matrix");
  ubo_add_field(&b, "umbriel_size", FX_UNIFORM_VEC2, 1, false, true);
  ubo_add_field(&b, "umbriel_expand", FX_UNIFORM_VEC2, 1, false, true);
  ubo_add_field(&b, "umbriel_scale", FX_UNIFORM_FLOAT, 1, false, true);
  ubo_add_field(&b, "umbriel_time", FX_UNIFORM_FLOAT, 1, false, source_mentions(user, "umbriel_time"));
  ubo_add_field(&b, "umbriel_audio_ready", FX_UNIFORM_FLOAT, 1, false, source_mentions(user, "umbriel_audio_ready") || source_mentions(user, "umbriel_audio_available"));
  ubo_add_field(&b, "umbriel_palette_count", FX_UNIFORM_INT, 1, false, true);
  ubo_add_field(&b, "umbriel_palette", FX_UNIFORM_VEC4, 4, true, true);
  ubo_add_field(&b, "umbriel_progress", FX_UNIFORM_FLOAT, 1, false, true);
  ubo_add_field(&b, "umbriel_linear_progress", FX_UNIFORM_FLOAT, 1, false, true);
  ubo_add_field(&b, "umbriel_direction", FX_UNIFORM_FLOAT, 1, false, true);
  ubo_add_field(&b, "umbriel_apply_mask", FX_UNIFORM_BOOL, 1, false, true);
  ubo_add_field(&b, "umbriel_random_seed", FX_UNIFORM_VEC4, 1, false, true);
  ubo_add_field(&b, "umbriel_border_hole", FX_UNIFORM_VEC4, 1, false, true);
  ubo_add_field(&b, "umbriel_border_radius", FX_UNIFORM_VEC4, 1, false, true);
  ubo_add_field(&b, "umbriel_corner_radius", FX_UNIFORM_VEC4, 1, false, true);
  ubo_add_field(&b, "umbriel_backdrop_bounds", FX_UNIFORM_VEC4, 1, false, true);
  ubo_add_field(&b, "umbriel_blurred_bounds", FX_UNIFORM_VEC4, 1, false, true);
  ubo_add_field(&b, "umbriel_pointer", FX_UNIFORM_VEC2, 1, false, true);
  ubo_add_field(&b, "umbriel_pointer_count", FX_UNIFORM_INT, 1, false, true);
  ubo_add_field(&b, "umbriel_pointer_history", FX_UNIFORM_VEC4, 8, true, source_mentions(user, "umbriel_pointer_history"));
  ubo_add_field(&b, "umbriel_pointer_path", FX_UNIFORM_VEC4, 64, true, source_mentions(user, "umbriel_pointer_path"));

  bool uses_history = source_mentions(user, "umbriel_previous_texture")
      || source_mentions(user, "umbriel_sample_previous");
  bool uses_blur = source_mentions(user, "umbriel_blurred_texture")
      || source_mentions(user, "umbriel_sample_blurred");
  bool uses_audio = source_mentions(user, "umbriel_audio_bands") || source_mentions(user, "umbriel_audio_spectrum");

  char* lowered = strdup(source_text);
  bool lowered_ok = lowered != NULL && lower_uniforms(source_text, lowered + (user - source_text), &b);
  free(source_text);
  if (!lowered_ok) {
    free(cache_path);
    free(lowered);
    free(shader);
    return NULL;
  }
  shader->ubo_size = align_up(b.offset, 16);
  if (b.overflow || shader->ubo_size > sizeof(shader->ubo_data)) {
    wlr_log(
        WLR_ERROR, "Effect shader '%s' UBO size (%zu) exceeds maximum (%zu); rejecting",
        shader->label, shader->ubo_size, sizeof(shader->ubo_data)
    );
    free(cache_path);
    free(lowered);
    free(shader);
    return NULL;
  }
  char* fragment = insert_ubo(lowered, b.glsl, b.glsl_len);
  free(lowered);
  if (fragment == NULL) {
    free(cache_path);
    free(shader);
    return NULL;
  }

  wlr_log(WLR_INFO, "Compiling %s shader: %s", kind_name(kind), label);
  uint32_t* spirv_code = NULL;
  size_t spirv_bytes = 0;
  if (fx_vk_compile_glsl_to_spirv(fx->vk, fragment, false, label, &spirv_code, &spirv_bytes)) {
    shader->frag_module = fx_vk_create_shader_module(fx->vk, spirv_code, spirv_bytes);
  }
  free(fragment);
  if (shader->frag_module == VK_NULL_HANDLE) {
    wlr_log(WLR_ERROR, "Animation effect '%s' [%s] rejected; using built-in animation", label, kind_name(kind));
    free(spirv_code);
    free(cache_path);
    free(shader);
    return NULL;
  }

  shader->destroy.notify = effect_renderer_destroy;
  wl_signal_add(&renderer->events.destroy, &shader->destroy);

  shader->uses_history = uses_history;
  shader->uses_blur = uses_blur;

  if (uses_audio) {
    if (shader->uniform_count < FX_EFFECT_UNIFORM_CACHE && find_uniform_index_linear(shader, "umbriel_audio_bands") < 0) {
      struct fx_effect_uniform* u = &shader->uniforms[shader->uniform_count++];
      memset(u, 0, sizeof(*u));
      strcpy(u->name, "umbriel_audio_bands");
      u->type = FX_UNIFORM_INT;
      u->count = 1;
    }
  }

  if (!build_uniform_index(shader)) {
    destroy_vk_resources(shader);
    wl_list_remove(&shader->destroy.link);
    free(spirv_code);
    free(cache_path);
    free(shader);
    return NULL;
  }

  if (cache_path != NULL) {
    save_cached_effect_shader(cache_path, shader, spirv_code, spirv_bytes);
    free(cache_path);
  }
  free(spirv_code);

  return shader;
}
