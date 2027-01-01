#include "render/fx_renderer/fx_renderer.h"

#include "render/fx_renderer/util.h"
#include "render/pass.h"
#include "render/tracy.h"
#include "umbrielfx/render/fx_renderer/fx_offscreen_buffers.h"
#include "umbrielfx/render/fx_renderer/fx_renderer.h"
#include "umbrielfx/render/pass.h"
#include "util/env.h"
#include "util/time.h"

#include <assert.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <umbrielfx/render/effect.h>
#include <unistd.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/interface.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include <xf86drm.h>

static const struct wlr_renderer_impl renderer_impl;
static const struct wlr_render_timer_impl render_timer_impl;

bool wlr_renderer_is_fx(struct wlr_renderer* wlr_renderer) { return wlr_renderer->impl == &renderer_impl; }

struct fx_renderer* fx_get_renderer(struct wlr_renderer* wlr_renderer) {
  assert(wlr_renderer_is_fx(wlr_renderer));
  struct fx_renderer* renderer = wl_container_of(wlr_renderer, renderer, wlr_renderer);
  return renderer;
}

void fx_renderer_set_allocator(struct wlr_renderer* wlr_renderer, struct wlr_allocator* allocator) {
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);
  renderer->allocator = allocator;
}

void fx_renderer_replace_allocator(
    struct wlr_renderer* wlr_renderer, struct wlr_allocator* allocator, struct wlr_allocator* replacement
) {
  if (!wlr_renderer_is_fx(wlr_renderer)) {
    return;
  }
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);
  if (renderer->allocator == allocator) {
    renderer->allocator = replacement;
  }
}

bool fx_renderer_layout_needs_readback(struct wlr_renderer* wlr_renderer, uint32_t format, uint64_t modifier) {
  const struct fx_vk_device* vk = fx_get_renderer(wlr_renderer)->vk;
  return wlr_drm_format_set_has(&vk->readback_formats, format, modifier);
}

bool wlr_render_timer_is_fx(struct wlr_render_timer* timer) { return timer->impl == &render_timer_impl; }

struct fx_render_timer* fx_get_render_timer(struct wlr_render_timer* wlr_timer) {
  assert(wlr_render_timer_is_fx(wlr_timer));
  struct fx_render_timer* timer = wl_container_of(wlr_timer, timer, base);
  return timer;
}

static const struct wlr_drm_format_set*
fx_get_texture_formats(struct wlr_renderer* wlr_renderer, uint32_t buffer_caps) {
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);
  if (buffer_caps & WLR_BUFFER_CAP_DMABUF) {
    return &renderer->vk->dmabuf_texture_formats;
  } else if (buffer_caps & WLR_BUFFER_CAP_DATA_PTR) {
    return &renderer->vk->shm_formats;
  } else {
    return NULL;
  }
}

static const struct wlr_drm_format_set* fx_get_render_formats(struct wlr_renderer* wlr_renderer) {
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);
  const struct fx_vk_device* vk = renderer->vk;
  return vk->output_formats.len > 0 ? &vk->output_formats : &vk->data_ptr_render_formats;
}

static int fx_get_drm_fd(struct wlr_renderer* wlr_renderer) {
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);
  return renderer->vk->drm_fd;
}

static bool fx_vk_frame_slot_init(struct fx_vk_frame_slot* slot, struct fx_vk_device* vk) {
  memset(slot, 0, sizeof(*slot));

  VkCommandPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      .queueFamilyIndex = vk->queue_family,
  };
  if (vkCreateCommandPool(vk->dev, &pool_info, NULL, &slot->cmd_pool) != VK_SUCCESS) {
    return false;
  }

  VkCommandBufferAllocateInfo cmd_alloc = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = slot->cmd_pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
  };
  if (vkAllocateCommandBuffers(vk->dev, &cmd_alloc, &slot->cmd) != VK_SUCCESS) {
    return false;
  }

  VkFenceCreateInfo fence_info = {
      .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
  };
  if (vkCreateFence(vk->dev, &fence_info, NULL, &slot->fence) != VK_SUCCESS) {
    return false;
  }

  if (!vk->has_push_descriptor) {
    VkDescriptorPoolSize pool_sizes[] = {
        {.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .descriptorCount = 1024},
        {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 4096},
        {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .descriptorCount = 1024},
        {.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 512},
    };
    VkDescriptorPoolCreateInfo dpool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 512,
        .poolSizeCount = 4,
        .pPoolSizes = pool_sizes,
    };
    if (vkCreateDescriptorPool(vk->dev, &dpool_info, NULL, &slot->desc_pool) != VK_SUCCESS) {
      return false;
    }
  }

  if (!fx_vk_ubo_ring_init(&slot->ubo_ring, vk, 4 * 1024 * 1024)) {
    return false;
  }

  return true;
}

static void fx_vk_frame_slot_release_shaders(struct fx_vk_frame_slot* slot) {
  for (size_t i = 0; i < slot->shader_count; i++) {
    fx_effect_shader_unref(slot->shaders[i]);
  }
  slot->shader_count = 0;
}

static void fx_vk_frame_slot_destroy(struct fx_vk_device* vk, struct fx_vk_frame_slot* slot) {
  if (vk != NULL && vk->dev != VK_NULL_HANDLE) {
    for (size_t i = 0; i < slot->retire_sem_count; i++) {
      if (slot->retire_sems[i] != VK_NULL_HANDLE) {
        vkDestroySemaphore(vk->dev, slot->retire_sems[i], NULL);
      }
    }
    for (size_t i = 0; i < slot->retire_sync_fd_sem_count; i++) {
      if (slot->retire_sync_fd_sems[i] != VK_NULL_HANDLE) {
        vkDestroySemaphore(vk->dev, slot->retire_sync_fd_sems[i], NULL);
      }
    }
    for (size_t i = 0; i < slot->retire_image_count; i++) {
      fx_vk_image_destroy(&slot->retire_images[i]);
    }
    if (slot->fence != VK_NULL_HANDLE) {
      vkDestroyFence(vk->dev, slot->fence, NULL);
    }
    if (slot->desc_pool != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(vk->dev, slot->desc_pool, NULL);
    }
    if (slot->cmd_pool != VK_NULL_HANDLE) {
      vkDestroyCommandPool(vk->dev, slot->cmd_pool, NULL);
    }
  }
  fx_vk_ubo_ring_destroy(&slot->ubo_ring);
  free(slot->retire_sems);
  free(slot->retire_sync_fd_sems);
  free(slot->retire_images);
  fx_vk_frame_slot_release_shaders(slot);
  free(slot->shaders);
  memset(slot, 0, sizeof(*slot));
}

bool fx_renderer_frame_slot_wait_and_reset(struct fx_renderer* renderer, struct fx_vk_frame_slot* slot) {
  struct fx_vk_device* vk = renderer->vk;
  if (slot == NULL || vk == NULL || vk->dev == VK_NULL_HANDLE) {
    return false;
  }

  if (slot->in_flight) {
    VkResult res = vkWaitForFences(vk->dev, 1, &slot->fence, VK_TRUE, UINT64_MAX);
    if (res == VK_ERROR_DEVICE_LOST && !renderer->lost) {
      renderer->lost = true;
      wl_signal_emit_mutable(&renderer->wlr_renderer.events.lost, NULL);
    }
    if (res != VK_SUCCESS) {
      wlr_log(WLR_ERROR, "vkWaitForFences (frame slot) failed: %d", res);
      return false;
    }
    slot->in_flight = false;
    if (renderer->last_submitted_slot == slot) {
      renderer->last_submitted_slot = NULL;
    }
  }

  for (size_t i = 0; i < slot->retire_sem_count; i++) {
    if (slot->retire_sems[i] != VK_NULL_HANDLE) {
      vkDestroySemaphore(vk->dev, slot->retire_sems[i], NULL);
    }
  }
  slot->retire_sem_count = 0;

  for (size_t i = 0; i < slot->retire_sync_fd_sem_count; i++) {
    VkSemaphore sem = slot->retire_sync_fd_sems[i];
    if (sem == VK_NULL_HANDLE) {
      continue;
    }
    if (renderer->sync_fd_sem_pool_len < FX_VK_SYNC_FD_SEM_POOL_CAP) {
      renderer->sync_fd_sem_pool[renderer->sync_fd_sem_pool_len++] = sem;
    } else {
      vkDestroySemaphore(vk->dev, sem, NULL);
    }
  }
  slot->retire_sync_fd_sem_count = 0;

  for (size_t i = 0; i < slot->retire_image_count; i++) {
    fx_vk_image_destroy(&slot->retire_images[i]);
  }
  slot->retire_image_count = 0;

  fx_vk_frame_slot_release_shaders(slot);
  vkResetCommandPool(vk->dev, slot->cmd_pool, 0);
  if (slot->desc_pool != VK_NULL_HANDLE) {
    vkResetDescriptorPool(vk->dev, slot->desc_pool, 0);
  }
  fx_vk_ubo_ring_reset(&slot->ubo_ring);
  VkResult reset_res = vkResetFences(vk->dev, 1, &slot->fence);
  if (reset_res != VK_SUCCESS) {
    wlr_log(WLR_ERROR, "vkResetFences (frame slot) failed: %d", reset_res);
    return false;
  }
  return true;
}

bool fx_renderer_wait_timeline(struct fx_renderer* renderer, uint64_t value) {
  VkResult res = fx_vk_wait_timeline(renderer->vk, value);
  if (res == VK_ERROR_DEVICE_LOST && !renderer->lost) {
    renderer->lost = true;
    wl_signal_emit_mutable(&renderer->wlr_renderer.events.lost, NULL);
  }
  return res == VK_SUCCESS;
}

void fx_renderer_wait_all_slots(struct fx_renderer* renderer) {
  if (renderer == NULL || renderer->vk == NULL || renderer->vk->dev == VK_NULL_HANDLE) {
    return;
  }
  for (size_t i = 0; i < FX_VK_MAX_FRAMES_IN_FLIGHT; i++) {
    if (renderer->frames[i].in_flight) {
      fx_renderer_frame_slot_wait_and_reset(renderer, &renderer->frames[i]);
    }
  }
  renderer->last_submitted_slot = NULL;
}

VkSemaphore fx_renderer_acquire_sync_fd_semaphore(struct fx_renderer* renderer) {
  if (renderer == NULL || renderer->vk == NULL || renderer->vk->dev == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  if (renderer->sync_fd_sem_pool_len > 0) {
    return renderer->sync_fd_sem_pool[--renderer->sync_fd_sem_pool_len];
  }
  VkExportSemaphoreCreateInfo export_info = {
      .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
      .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
  };
  VkSemaphoreCreateInfo sem_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
      .pNext = &export_info,
  };
  VkSemaphore sem = VK_NULL_HANDLE;
  if (vkCreateSemaphore(renderer->vk->dev, &sem_info, NULL, &sem) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return sem;
}

void fx_renderer_retire_sync_fd_semaphore(
    struct fx_renderer* renderer, struct fx_vk_frame_slot* slot, VkSemaphore sem
) {
  if (sem == VK_NULL_HANDLE || slot == NULL) {
    return;
  }
  if (slot->retire_sync_fd_sem_count == slot->retire_sync_fd_sem_cap) {
    size_t new_cap = slot->retire_sync_fd_sem_cap == 0 ? 8 : slot->retire_sync_fd_sem_cap * 2;
    VkSemaphore* next = realloc(slot->retire_sync_fd_sems, new_cap * sizeof(*next));
    if (next == NULL) {
      wlr_log_errno(WLR_ERROR, "Allocation failed");
      struct fx_vk_device* vk = renderer != NULL ? renderer->vk : NULL;
      if (vk != NULL && vk->dev != VK_NULL_HANDLE) {
        if (slot->in_flight) {
          vkWaitForFences(vk->dev, 1, &slot->fence, VK_TRUE, UINT64_MAX);
        }
        vkDestroySemaphore(vk->dev, sem, NULL);
      }
      return;
    }
    slot->retire_sync_fd_sems = next;
    slot->retire_sync_fd_sem_cap = new_cap;
  }
  slot->retire_sync_fd_sems[slot->retire_sync_fd_sem_count++] = sem;
}

void fx_renderer_retire_semaphore(struct fx_renderer* renderer, struct fx_vk_frame_slot* slot, VkSemaphore sem) {
  if (sem == VK_NULL_HANDLE) {
    return;
  }
  if (slot == NULL) {
    return;
  }
  if (slot->retire_sem_count == slot->retire_sem_cap) {
    size_t new_cap = slot->retire_sem_cap == 0 ? 16 : slot->retire_sem_cap * 2;
    VkSemaphore* next = realloc(slot->retire_sems, new_cap * sizeof(*next));
    if (next == NULL) {
      wlr_log_errno(WLR_ERROR, "Allocation failed");
      struct fx_vk_device* vk = renderer != NULL ? renderer->vk : NULL;
      if (vk != NULL && vk->dev != VK_NULL_HANDLE) {
        if (slot->in_flight) {
          vkWaitForFences(vk->dev, 1, &slot->fence, VK_TRUE, UINT64_MAX);
        }
        vkDestroySemaphore(vk->dev, sem, NULL);
      }
      return;
    }
    slot->retire_sems = next;
    slot->retire_sem_cap = new_cap;
  }
  slot->retire_sems[slot->retire_sem_count++] = sem;
}

void fx_renderer_retire_image(struct fx_renderer* renderer, struct fx_vk_frame_slot* slot, struct fx_vk_image* img) {
  if (img == NULL || img->image == VK_NULL_HANDLE) {
    return;
  }
  fx_pass_untrack_image(renderer, img);
  fx_vk_image_forget_layout_update(img);
  if (slot == NULL && renderer != NULL) {
    if (renderer->active_slot != NULL) {
      slot = renderer->active_slot;
    } else if (renderer->last_submitted_slot != NULL && renderer->last_submitted_slot->in_flight) {
      slot = renderer->last_submitted_slot;
    } else {
      for (size_t i = 0; i < FX_VK_MAX_FRAMES_IN_FLIGHT; i++) {
        if (renderer->frames[i].in_flight) {
          slot = &renderer->frames[i];
          break;
        }
      }
    }
  }
  if (slot == NULL) {
    fx_vk_image_destroy(img);
    return;
  }
  if (slot->retire_image_count == slot->retire_image_cap) {
    size_t new_cap = slot->retire_image_cap == 0 ? 8 : slot->retire_image_cap * 2;
    struct fx_vk_image* next = realloc(slot->retire_images, new_cap * sizeof(*next));
    if (next == NULL) {
      wlr_log_errno(WLR_ERROR, "Allocation failed growing retire_images");
      if (slot->in_flight) {
        fx_renderer_frame_slot_wait_and_reset(renderer, slot);
        fx_vk_image_destroy(img);
      } else if (renderer == NULL || slot != renderer->active_slot) {
        fx_vk_image_destroy(img);
      } else {
        memset(img, 0, sizeof(*img));
      }
      return;
    }
    slot->retire_images = next;
    slot->retire_image_cap = new_cap;
  }
  slot->retire_images[slot->retire_image_count++] = *img;
  memset(img, 0, sizeof(*img));
}

static void fx_renderer_destroy(struct wlr_renderer* wlr_renderer) {
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);
  fx_effect_shader_unref(renderer->animation_shadow_horizontal);
  fx_effect_shader_unref(renderer->animation_shadow_vertical);

  if (renderer->vk != NULL && renderer->vk->dev != VK_NULL_HANDLE) {
    vkDeviceWaitIdle(renderer->vk->dev);
    fx_renderer_wait_all_slots(renderer);
  }
  TRACY_GPU_CONTEXT_DESTROY(renderer->tracy_data);
  TRACY_FN(renderer->tracy_data = NULL;)

  struct fx_texture *tex, *tex_tmp;
  wl_list_for_each_safe(tex, tex_tmp, &renderer->textures, link) { fx_texture_destroy(tex); }

  struct fx_lut_texture *lut, *lut_tmp;
  wl_list_for_each_safe(lut, lut_tmp, &renderer->lut_textures, link) { fx_lut_texture_destroy(lut); }

  struct fx_offscreen_buffers *fbos, *fbos_tmp;
  wl_list_for_each_safe(fbos, fbos_tmp, &renderer->offscreen_buffers, link) { fx_offscreen_buffers_destroy(fbos); }

  while (!wl_list_empty(&renderer->buffers)) {
    struct fx_framebuffer* buffer = wl_container_of(renderer->buffers.next, buffer, link);
    if (buffer->owned && buffer->buffer != NULL) {
      wlr_buffer_drop(buffer->buffer);
    } else {
      fx_framebuffer_destroy(buffer);
    }
  }

  for (size_t i = 0; i < FX_VK_MAX_FRAMES_IN_FLIGHT; i++) {
    fx_vk_frame_slot_destroy(renderer->vk, &renderer->frames[i]);
  }
  if (renderer->vk != NULL && renderer->vk->dev != VK_NULL_HANDLE) {
    for (size_t i = 0; i < renderer->sync_fd_sem_pool_len; i++) {
      if (renderer->sync_fd_sem_pool[i] != VK_NULL_HANDLE) {
        vkDestroySemaphore(renderer->vk->dev, renderer->sync_fd_sem_pool[i], NULL);
      }
    }
  }
  renderer->sync_fd_sem_pool_len = 0;
  fx_vk_image_destroy(&renderer->dummy_tex);
  fx_vk_ubo_ring_destroy(&renderer->ubo_ring);
  fx_vk_shaders_destroy(&renderer->shaders);
  fx_vk_device_destroy(renderer->vk);

  free(renderer);
}

static struct wlr_render_pass* begin_buffer_pass_with_output(
    struct wlr_renderer* wlr_renderer, struct wlr_buffer* wlr_buffer, const struct wlr_buffer_pass_options* options,
    struct fx_offscreen_buffers* output_buffers, enum wlr_color_transfer_function pq_sdr_transfer,
    bool offscreen_composition, bool prefer_blend_buffer
) {
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);

  struct fx_render_timer* timer = NULL;
  if (options->timer) {
    timer = fx_get_render_timer(options->timer);
    clock_gettime(CLOCK_MONOTONIC, &timer->cpu_start);
  }

  struct fx_framebuffer* buffer = fx_framebuffer_get_or_create(renderer, wlr_buffer);
  if (!buffer) {
    return NULL;
  }

  struct fx_render_pass* pass = fx_begin_buffer_pass(
      buffer, timer, options->signal_timeline, options->signal_point, options->color_transform, output_buffers,
      pq_sdr_transfer, offscreen_composition, prefer_blend_buffer
  );
  if (!pass) {
    return NULL;
  }

  return &pass->base;
}

static struct wlr_render_pass* begin_buffer_pass(
    struct wlr_renderer* wlr_renderer, struct wlr_buffer* wlr_buffer, const struct wlr_buffer_pass_options* options
) {
  struct wlr_render_pass* pass = begin_buffer_pass_with_output(
      wlr_renderer, wlr_buffer, options, NULL, WLR_COLOR_TRANSFER_FUNCTION_GAMMA22, false, false
  );
  if (pass != NULL && options->signal_timeline == NULL) {
    fx_get_render_pass(pass)->implicit_sync_target = true;
  }
  return pass;
}

struct wlr_render_pass* fx_renderer_begin_output_buffer_pass_with_hint(
    struct wlr_output* output, struct wlr_buffer* buffer, const struct wlr_buffer_pass_options* options,
    bool offscreen_composition, bool prefer_blend_buffer
) {
  if (output == NULL || buffer == NULL || output->renderer == NULL || !wlr_renderer_is_fx(output->renderer)) {
    return NULL;
  }

  const struct wlr_buffer_pass_options default_options = {0};
  if (options == NULL) {
    options = &default_options;
  }

  struct fx_offscreen_buffers* output_buffers = NULL;
  if (options->color_transform != NULL || offscreen_composition) {
    output_buffers = fx_offscreen_buffers_try_get(output);
    if (output_buffers != NULL) {
      output_buffers->allocator = output->allocator;
      if (options->color_transform != NULL) {
        output_buffers->sdr_composition_valid = false;
      } else {
        output_buffers->blend_valid = false;
        output_buffers->sdr_capture_generation = 0;
      }
    } else if (offscreen_composition) {
      return NULL;
    }
  } else {
    fx_offscreen_buffers_invalidate_blend(output);
  }

  struct wlr_render_pass* pass = begin_buffer_pass_with_output(
      output->renderer, buffer, options, output_buffers, fx_output_get_sdr_transfer_function(output),
      offscreen_composition, prefer_blend_buffer
  );
  if (pass != NULL) {
    fx_get_render_pass(pass)->output_target = true;
  }
  return pass;
}

struct wlr_render_pass* fx_renderer_begin_output_buffer_pass(
    struct wlr_output* output, struct wlr_buffer* buffer, const struct wlr_buffer_pass_options* options
) {
  return fx_renderer_begin_output_buffer_pass_with_hint(output, buffer, options, false, false);
}

struct wlr_render_pass* fx_renderer_begin_offscreen_output_buffer_pass(
    struct wlr_output* output, struct wlr_buffer* buffer, const struct wlr_buffer_pass_options* options
) {
  return fx_renderer_begin_output_buffer_pass_with_hint(output, buffer, options, true, false);
}

bool fx_renderer_ignores_implicit_fences(struct wlr_renderer* renderer) {
  if (renderer == NULL || !wlr_renderer_is_fx(renderer)) {
    return true;
  }
  struct fx_renderer* fx = fx_get_renderer(renderer);
  return fx->vk == NULL || fx->vk->procs.import_semaphore_fd == NULL;
}

void fx_renderer_set_corner_shape(struct wlr_renderer* renderer, enum fx_corner_shape shape) {
  fx_get_renderer(renderer)->corner_shape = shape;
}

static struct wlr_render_timer* fx_render_timer_create(struct wlr_renderer* wlr_renderer) {
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);
  struct fx_render_timer* timer = calloc(1, sizeof(*timer));
  if (!timer) {
    return NULL;
  }
  timer->base.impl = &render_timer_impl;
  timer->renderer = renderer;
  return &timer->base;
}

static int fx_get_render_time(struct wlr_render_timer* wlr_timer) {
  struct fx_render_timer* timer = fx_get_render_timer(wlr_timer);
  int64_t cpu_nsec_total = timespec_to_nsec(&timer->cpu_end) - timespec_to_nsec(&timer->cpu_start);
  return (int)cpu_nsec_total;
}

static void fx_render_timer_destroy(struct wlr_render_timer* wlr_timer) {
  struct fx_render_timer* timer = wl_container_of(wlr_timer, timer, base);
  free(timer);
}

static const struct wlr_renderer_impl renderer_impl = {
    .destroy = fx_renderer_destroy,
    .get_texture_formats = fx_get_texture_formats,
    .get_render_formats = fx_get_render_formats,
    .get_drm_fd = fx_get_drm_fd,
    .texture_from_buffer = fx_texture_from_buffer,
    .begin_buffer_pass = begin_buffer_pass,
    .render_timer_create = fx_render_timer_create,
};

static const struct wlr_render_timer_impl render_timer_impl = {
    .get_duration_ns = fx_get_render_time,
    .destroy = fx_render_timer_destroy,
};

static struct wlr_renderer* fx_renderer_create_vk(struct fx_vk_device* vk) {
  struct fx_renderer* renderer = calloc(1, sizeof(*renderer));
  if (renderer == NULL) {
    return NULL;
  }

  uint32_t caps = WLR_BUFFER_CAP_DATA_PTR;
  if (vk->output_formats.len > 0) {
    caps |= WLR_BUFFER_CAP_DMABUF;
  }
  wlr_renderer_init(&renderer->wlr_renderer, &renderer_impl, caps);
  renderer->wlr_renderer.color_encodings = 0;
  renderer->wlr_renderer.features.input_color_transform = true;
  renderer->wlr_renderer.features.output_color_transform =
      wlr_drm_format_set_get(&vk->dmabuf_render_formats, DRM_FORMAT_ABGR16161616F) != NULL;

  wl_list_init(&renderer->buffers);
  wl_list_init(&renderer->textures);
  wl_list_init(&renderer->offscreen_buffers);
  wl_list_init(&renderer->lut_textures);

  renderer->vk = vk;
  renderer->corner_shape = FX_CORNER_SHAPE_SMOOTH;

  if (!fx_vk_shaders_init(&renderer->shaders, vk)) {
    wlr_log(WLR_ERROR, "Failed to initialize Vulkan shaders");
    goto error;
  }

  if (!fx_vk_ubo_ring_init(&renderer->ubo_ring, vk, 4 * 1024 * 1024)) {
    wlr_log(WLR_ERROR, "Failed to initialize Vulkan UBO ring");
    goto error;
  }

  for (size_t i = 0; i < FX_VK_MAX_FRAMES_IN_FLIGHT; i++) {
    if (!fx_vk_frame_slot_init(&renderer->frames[i], vk)) {
      wlr_log(WLR_ERROR, "Failed to initialize Vulkan frame slot %zu", i);
      goto error;
    }
  }

  if (!fx_vk_image_create_2d(
          vk, 1, 1, DRM_FORMAT_ABGR8888, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
          &renderer->dummy_tex
      )) {
    wlr_log(WLR_ERROR, "Failed to create Vulkan dummy texture");
    goto error;
  }

  const uint32_t white = 0xFFFFFFFF;
  if (!fx_vk_image_upload_shm(&renderer->dummy_tex, &white, 4, 0, 0, 1, 1)) {
    wlr_log(WLR_ERROR, "Failed to upload Vulkan dummy texture");
    goto error;
  }

  int drm_fd = fx_get_drm_fd(&renderer->wlr_renderer);
  uint64_t cap_syncobj_timeline = 0;
  if (drm_fd >= 0
      && vk->has_external_semaphore_fd
      && drmGetCap(drm_fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap_syncobj_timeline) == 0) {
    renderer->wlr_renderer.features.timeline = cap_syncobj_timeline != 0;
  }

  TRACY_FN(renderer->tracy_data = TRACY_GPU_CONTEXT_NEW(renderer);)

  wlr_log(WLR_INFO, "Created umbrielfx Vulkan renderer");
  return &renderer->wlr_renderer;

error:
  for (size_t i = 0; i < FX_VK_MAX_FRAMES_IN_FLIGHT; i++) {
    fx_vk_frame_slot_destroy(vk, &renderer->frames[i]);
  }
  fx_vk_image_destroy(&renderer->dummy_tex);
  fx_vk_ubo_ring_destroy(&renderer->ubo_ring);
  fx_vk_shaders_destroy(&renderer->shaders);
  free(renderer);
  return NULL;
}

static struct wlr_renderer* renderer_autocreate(struct wlr_backend* backend, int drm_fd, bool strict) {
  bool own_drm_fd = false;
  bool has_render_device_env = getenv("WLR_RENDER_DRM_DEVICE") != NULL;
  bool force_software = env_is_enabled("WLR_RENDERER_FORCE_SOFTWARE");
  if (strict && force_software) {
    wlr_log(WLR_ERROR, "Software Vulkan cannot satisfy a strict DRM device request");
    return NULL;
  }

  if (drm_fd < 0 && !force_software && (backend != NULL || has_render_device_env)) {
    if (!open_preferred_drm_fd(backend, &drm_fd, &own_drm_fd) && has_render_device_env) {
      return NULL;
    }
  }

  struct fx_vk_device* vk = fx_vk_device_create(drm_fd, force_software);
  if (vk == NULL && !strict && !force_software) {
    /* Fall back to software Vulkan (e.g. Lavapipe) when no hardware Vulkan 1.3
     * ICD matches the DRM FD (including non-DRM fds like STDOUT_FILENO). */
    vk = fx_vk_device_create(-1, true);
  }
  if (own_drm_fd && drm_fd >= 0) {
    close(drm_fd);
  }
  if (vk == NULL) {
    wlr_log(WLR_ERROR, "Could not initialize Vulkan device");
    return NULL;
  }

  struct wlr_renderer* renderer = fx_renderer_create_vk(vk);
  if (!renderer) {
    wlr_log(WLR_ERROR, "Failed to create the FX Vulkan renderer");
    fx_vk_device_destroy(vk);
    return NULL;
  }

  return renderer;
}

struct wlr_renderer* fx_renderer_create_with_drm_fd(int drm_fd) {
  assert(drm_fd >= 0);
  return renderer_autocreate(NULL, drm_fd, false);
}

struct wlr_renderer* fx_renderer_create_with_drm_fd_gbm(int drm_fd) {
  assert(drm_fd >= 0);
  return renderer_autocreate(NULL, drm_fd, true);
}

struct wlr_renderer* fx_renderer_create(struct wlr_backend* backend) { return renderer_autocreate(backend, -1, false); }
