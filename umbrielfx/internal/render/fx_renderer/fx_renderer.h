#ifndef UMBRIELFX_INTERNAL_RENDER_FX_RENDERER_H
#define UMBRIELFX_INTERNAL_RENDER_FX_RENDERER_H

#include "render/fx_renderer/effect.h"
#include "render/tracy.h"
#include "render/vk/vk_device.h"
#include "render/vk/vk_image.h"
#include "render/vk/vk_pipeline.h"
#include "render/vk/vk_shaders.h"

#include <stdbool.h>
#include <time.h>
#include <umbrielfx/render/fx_renderer/fx_renderer.h>
#include <wlr/render/interface.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/util/addon.h>
#include <wlr/util/box.h>

struct fx_framebuffer;
struct fx_effect_shader;
struct fx_vk_pass_state;
struct wlr_allocator;

void fx_renderer_set_allocator(struct wlr_renderer* renderer, struct wlr_allocator* allocator);
bool fx_output_set_sdr_transfer_function(struct wlr_output* output, enum wlr_color_transfer_function transfer_function);
enum wlr_color_transfer_function fx_output_get_sdr_transfer_function(struct wlr_output* output);

bool fx_renderer_sdr_direct_matches_composition(struct wlr_buffer* buffer);
bool fx_renderer_optimized_blur_ready(struct wlr_output* output, struct wlr_buffer* buffer, bool needs_no_blur);
struct wlr_render_pass* fx_renderer_begin_output_buffer_pass_with_hint(
    struct wlr_output* output, struct wlr_buffer* buffer, const struct wlr_buffer_pass_options* options,
    bool offscreen_composition, bool prefer_blend_buffer
);

struct fx_renderer_stats {
  uint64_t alloc_count;
  uint64_t live_scratch_bytes;
  uint64_t live_cache_bytes;
};

void fx_renderer_reset_stats_for_test(struct wlr_renderer* renderer);
struct fx_renderer_stats fx_renderer_get_stats_for_test(struct wlr_renderer* renderer);
uint64_t fx_framebuffer_bytes(const struct fx_framebuffer* fb);

bool fx_framebuffer_write_back(struct fx_framebuffer* buffer);

///
/// fx_framebuffer
///

struct fx_framebuffer {
  struct wlr_buffer* buffer;
  struct fx_renderer* renderer;
  struct wl_list link; // fx_renderer.buffers
  bool external_only;
  bool readback;
  bool owned;
  uint32_t drm_format;
  struct fx_offscreen_buffers* output_buffers;
  uint64_t output_generation;
  struct fx_framebuffer* blend_buffer;
  struct fx_framebuffer* blend_parent;
  struct fx_framebuffer* sdr_capture_buffer;
  struct fx_framebuffer* sdr_capture_parent;
  bool capture_sdr;
  bool sdr_capture_valid;
  enum wlr_color_transfer_function sdr_capture_tf;
  struct fx_framebuffer* effect_capture_buffer;
  struct fx_framebuffer* effect_capture_parent;
  bool effect_capture_valid;
  const void* effect_capture_owner;
  const void* capture_policy_owner;
  bool capture_protected;

  struct fx_vk_image image;
  struct fx_vk_image readback_sample;

  struct wlr_addon addon;
};

static inline int fx_framebuffer_width(const struct fx_framebuffer* fb) {
  return fb->buffer != NULL ? fb->buffer->width : fb->image.width;
}

static inline int fx_framebuffer_height(const struct fx_framebuffer* fb) {
  return fb->buffer != NULL ? fb->buffer->height : fb->image.height;
}

void fx_framebuffer_get_or_create_custom(
    struct fx_renderer* fx_renderer, struct wlr_allocator* allocator, int width, int height, uint32_t format,
    struct fx_framebuffer** fx_buffer, bool* failed
);

struct fx_framebuffer* fx_framebuffer_lookup(struct fx_renderer* renderer, struct wlr_buffer* wlr_buffer);
struct fx_framebuffer* fx_framebuffer_get_or_create(struct fx_renderer* renderer, struct wlr_buffer* wlr_buffer);
bool fx_framebuffer_prepare_render(struct fx_framebuffer* buffer);
struct fx_vk_image* fx_framebuffer_sampling_image(struct fx_framebuffer* buffer);
void fx_framebuffer_destroy(struct fx_framebuffer* buffer);
void fx_framebuffer_release_effect_capture(struct fx_framebuffer* buffer);

bool fx_framebuffer_copy(
    struct fx_framebuffer* target, struct fx_framebuffer* source, enum wlr_color_transfer_function transfer_function,
    enum wlr_color_transfer_function target_tf
);

///
/// fx_texture
///

struct fx_texture {
  bool capture_blocked;
  struct wlr_texture wlr_texture;
  struct fx_renderer* fx_renderer;
  struct wl_list link; // fx_renderer.textures

  struct fx_vk_image image;
  bool owns_image;
  bool has_alpha;
  uint8_t full_shm_updates;

  uint32_t drm_format;
  struct fx_framebuffer* buffer;
  struct fx_vk_image* framebuffer_image;
  struct wlr_buffer* locked_buffer;
};

static inline struct fx_vk_image* fx_texture_vk_image(struct fx_texture* texture) {
  return texture->framebuffer_image != NULL ? texture->framebuffer_image : &texture->image;
}

struct fx_texture* fx_get_texture(struct wlr_texture* wlr_texture);
struct wlr_texture* fx_texture_from_framebuffer(
    struct fx_renderer* renderer, struct fx_framebuffer* buffer, struct wlr_buffer* locked_buffer
);
void fx_texture_destroy(struct fx_texture* texture);
bool wlr_texture_is_fx(struct wlr_texture* wlr_texture);
bool wlr_renderer_is_fx(struct wlr_renderer* wlr_renderer);

struct fx_render_timer* fx_get_render_timer(struct wlr_render_timer* timer);
bool wlr_render_timer_is_fx(struct wlr_render_timer* timer);

struct fx_render_timer {
  struct wlr_render_timer base;
  struct fx_renderer* renderer;
  struct timespec cpu_start;
  struct timespec cpu_end;
};

struct fx_lut_texture {
  struct wlr_addon addon;
  struct wl_list link; // fx_renderer.lut_textures
  struct fx_renderer* renderer;
  struct fx_vk_image image;
  float dim;
};

void fx_lut_texture_destroy(struct fx_lut_texture* lut);

///
/// fx_renderer
///

#define FX_VK_SYNC_FD_SEM_POOL_CAP 8

struct fx_vk_frame_slot {
  VkCommandPool cmd_pool;
  VkCommandBuffer cmd;
  VkFence fence;
  VkDescriptorPool desc_pool;
  struct fx_vk_ubo_ring ubo_ring;
  VkSemaphore* retire_sems;
  size_t retire_sem_count;
  size_t retire_sem_cap;
  VkSemaphore* retire_sync_fd_sems;
  size_t retire_sync_fd_sem_count;
  size_t retire_sync_fd_sem_cap;
  struct fx_vk_image* retire_images;
  size_t retire_image_count;
  size_t retire_image_cap;
  struct fx_effect_shader** shaders;
  size_t shader_count;
  size_t shader_cap;
  bool in_flight;
};

struct fx_renderer {
  struct wlr_renderer wlr_renderer;

  struct fx_vk_device* vk;
  struct wlr_allocator* allocator;

  bool lost;
  enum fx_corner_shape corner_shape;

  struct fx_vk_shaders shaders;
  struct fx_vk_ubo_ring ubo_ring; // for nested passes
  struct fx_vk_frame_slot frames[FX_VK_MAX_FRAMES_IN_FLIGHT];
  uint64_t frame_idx;
  struct fx_vk_frame_slot* active_slot;
  struct fx_vk_frame_slot* last_submitted_slot;
  struct fx_vk_pass_state* active_pass_state;
  VkSemaphore sync_fd_sem_pool[FX_VK_SYNC_FD_SEM_POOL_CAP];
  size_t sync_fd_sem_pool_len;
  struct fx_vk_image dummy_tex; // 1x1 white fallback for unused sampler bindings

  bool animation_shadow_attempted;
  bool in_place_copy_failure_logged;
  bool effect_capture_failure_logged;
  bool content_decode_fallback_logged;
  bool fail_target_copies_for_test;
  bool fail_effect_capture_for_test;
  bool fail_animation_capture_for_test;
  bool split_blur_composite_for_test;
  struct fx_renderer_stats stats;
  struct fx_effect_shader* animation_shadow_horizontal;
  struct fx_effect_shader* animation_shadow_vertical;

  struct wl_list buffers;           // fx_framebuffer.link
  struct wl_list textures;          // fx_texture.link
  struct wl_list offscreen_buffers; // fx_offscreen_buffers.link
  struct wl_list lut_textures;      // fx_lut_texture.link
  TRACY_FN(struct tracy_data* tracy_data;)
};

bool fx_renderer_frame_slot_wait_and_reset(struct fx_renderer* renderer, struct fx_vk_frame_slot* slot);
bool fx_renderer_wait_timeline(struct fx_renderer* renderer, uint64_t value);
void fx_renderer_wait_all_slots(struct fx_renderer* renderer);
VkSemaphore fx_renderer_acquire_sync_fd_semaphore(struct fx_renderer* renderer);
void fx_renderer_retire_sync_fd_semaphore(struct fx_renderer* renderer, struct fx_vk_frame_slot* slot, VkSemaphore sem);
void fx_renderer_retire_semaphore(struct fx_renderer* renderer, struct fx_vk_frame_slot* slot, VkSemaphore sem);
void fx_renderer_retire_image(struct fx_renderer* renderer, struct fx_vk_frame_slot* slot, struct fx_vk_image* img);
void fx_pass_untrack_image(struct fx_renderer* renderer, const struct fx_vk_image* img);

#endif
