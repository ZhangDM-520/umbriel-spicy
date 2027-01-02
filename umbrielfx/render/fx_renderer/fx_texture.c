#include "render/fx_renderer/fx_renderer.h"
#include "render/pass.h"
#include "umbrielfx/render/fx_renderer/fx_offscreen_buffers.h"
#include "umbrielfx/render/fx_renderer/fx_renderer.h"

#include <assert.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/interface.h>
#include <wlr/render/pass.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/util/log.h>

static const struct wlr_texture_impl texture_impl;

bool wlr_texture_is_fx(struct wlr_texture* wlr_texture) { return wlr_texture->impl == &texture_impl; }

struct fx_texture* fx_get_texture(struct wlr_texture* wlr_texture) {
  assert(wlr_texture_is_fx(wlr_texture));
  struct fx_texture* texture = wl_container_of(wlr_texture, texture, wlr_texture);
  return texture;
}

static bool shm_format_supports_host_transfer(struct fx_vk_device* vk, VkFormat vk_format) {
#ifdef VK_VERSION_1_4
  if (!vk->has_host_image_copy) {
    return false;
  }
  VkFormatProperties3 fmt_props3 = {
      .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3,
  };
  VkFormatProperties2 fmt_props2 = {
      .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
      .pNext = &fmt_props3,
  };
  vkGetPhysicalDeviceFormatProperties2(vk->phdev, vk_format, &fmt_props2);
  return (fmt_props3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT) != 0;
#else
  (void)vk;
  (void)vk_format;
  return false;
#endif
}

static bool fx_texture_update_from_buffer(
    struct wlr_texture* wlr_texture, struct wlr_buffer* buffer, const pixman_region32_t* damage
) {
  struct fx_texture* texture = fx_get_texture(wlr_texture);

  if (texture->drm_format == DRM_FORMAT_INVALID || !texture->owns_image) {
    return false;
  }

  void* data = NULL;
  uint32_t format = DRM_FORMAT_INVALID;
  size_t stride = 0;
  if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride)) {
    return false;
  }

  if (format != texture->drm_format) {
    wlr_buffer_end_data_ptr_access(buffer);
    return false;
  }

  const struct fx_vk_format* fmt = fx_vk_format_from_drm(texture->drm_format);
  if (fmt == NULL) {
    wlr_buffer_end_data_ptr_access(buffer);
    return false;
  }

  int rects_len = 0;
  pixman_box32_t* rects = pixman_region32_rectangles(damage, &rects_len);
  if (rects_len <= 0) {
    wlr_buffer_end_data_ptr_access(buffer);
    return true;
  }

  if (!texture->image.has_host_transfer
      && shm_format_supports_host_transfer(texture->fx_renderer->vk, fmt->vk_format)) {
    const int32_t w = (int32_t)texture->wlr_texture.width;
    const int32_t h = (int32_t)texture->wlr_texture.height;
    const uint64_t tex_area = (uint64_t)w * (uint64_t)h;
    if (tex_area >= 512ULL * 512ULL) {
      uint64_t damage_area = 0;
      for (int i = 0; i < rects_len; i++) {
        int32_t x1 = rects[i].x1 < 0 ? 0 : (rects[i].x1 > w ? w : rects[i].x1);
        int32_t y1 = rects[i].y1 < 0 ? 0 : (rects[i].y1 > h ? h : rects[i].y1);
        int32_t x2 = rects[i].x2 < 0 ? 0 : (rects[i].x2 > w ? w : rects[i].x2);
        int32_t y2 = rects[i].y2 < 0 ? 0 : (rects[i].y2 > h ? h : rects[i].y2);
        if (x2 > x1 && y2 > y1) {
          damage_area += (uint64_t)(x2 - x1) * (uint64_t)(y2 - y1);
          if (damage_area >= tex_area) {
            damage_area = tex_area;
            break;
          }
        }
      }
      if (damage_area * 2 >= tex_area) {
        if (texture->full_shm_updates < UINT8_MAX) {
          texture->full_shm_updates++;
        }
        if (texture->full_shm_updates >= 2) {
          const VkImageUsageFlags usage =
              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
          struct fx_vk_image new_image = {0};
          if (fx_vk_image_create_2d(texture->fx_renderer->vk, w, h, texture->drm_format, usage, &new_image)) {
            if (new_image.has_host_transfer && fx_vk_image_upload_shm(&new_image, data, (uint32_t)stride, 0, 0, w, h)) {
              fx_renderer_retire_image(texture->fx_renderer, NULL, &texture->image);
              texture->image = new_image;
              wlr_buffer_end_data_ptr_access(buffer);
              return true;
            }
            fx_vk_image_destroy(&new_image);
          }
        }
      }
    }
  }

  uint64_t wait_val = texture->image.last_read_timeline > texture->image.last_write_timeline
      ? texture->image.last_read_timeline
      : texture->image.last_write_timeline;
  if (!fx_renderer_wait_timeline(texture->fx_renderer, wait_val)) {
    wlr_buffer_end_data_ptr_access(buffer);
    return false;
  }

  bool ok = fx_vk_image_upload_shm_regions(
      texture->fx_renderer->vk, &texture->image, data, (uint32_t)stride, fmt->bytes_per_pixel, rects, rects_len
  );

  wlr_buffer_end_data_ptr_access(buffer);
  return ok;
}

void fx_texture_destroy(struct fx_texture* texture) {
  wl_list_remove(&texture->link);
  if (texture->buffer != NULL) {
    if (texture->locked_buffer != NULL) {
      wlr_buffer_unlock(texture->locked_buffer);
    }
  } else if (texture->owns_image) {
    fx_renderer_retire_image(texture->fx_renderer, NULL, &texture->image);
  }
  free(texture);
}

static int alpha_byte_offset_8888(uint32_t drm_format) {
  switch (drm_format) {
  case DRM_FORMAT_ARGB8888:
  case DRM_FORMAT_ABGR8888:
    return 3;
  case DRM_FORMAT_RGBA8888:
  case DRM_FORMAT_BGRA8888:
    return 0;
  default:
    return -1;
  }
}

static void force_opaque_alpha_8888(void* dst, uint32_t stride, int width, int height, int alpha_off) {
  uint8_t* row = (uint8_t*)dst;
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x++) {
      row[x * 4 + alpha_off] = 0xFF;
    }
    row += stride;
  }
}

struct readback_target {
  struct wlr_buffer base;
  void* data;
  uint32_t format;
  size_t stride;
};

static bool
readback_target_begin_access(struct wlr_buffer* buffer, uint32_t flags, void** data, uint32_t* format, size_t* stride) {
  struct readback_target* target = wl_container_of(buffer, target, base);
  *data = target->data;
  *format = target->format;
  *stride = target->stride;
  return true;
}

static void readback_target_end_access(struct wlr_buffer* buffer) {}

static const struct wlr_buffer_impl readback_target_impl = {
    .destroy = wlr_buffer_finish,
    .begin_data_ptr_access = readback_target_begin_access,
    .end_data_ptr_access = readback_target_end_access,
};

static bool read_pixels_with_draw(
    struct wlr_texture* texture, const struct wlr_box* src, void* dst, uint32_t stride, uint32_t target_fmt
) {
  struct readback_target target = {.data = dst, .format = target_fmt, .stride = stride};
  wlr_buffer_init(&target.base, &readback_target_impl, src->width, src->height);

  bool ok = false;
  struct wlr_render_pass* pass = wlr_renderer_begin_buffer_pass(texture->renderer, &target.base, NULL);
  if (pass != NULL) {
    wlr_render_pass_add_texture(
        pass,
        &(struct wlr_render_texture_options){
            .texture = texture,
            .src_box = {src->x, src->y, src->width, src->height},
            .dst_box = {.width = src->width, .height = src->height},
            .filter_mode = WLR_SCALE_FILTER_NEAREST,
            .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
        }
    );
    ok = wlr_render_pass_submit(pass);
  }
  wlr_buffer_drop(&target.base);
  return ok;
}

static bool read_pixels_with_blit(
    struct fx_vk_image* img, const struct wlr_box* src, void* dst, uint32_t stride, uint32_t target_fmt
) {
  struct fx_vk_image tmp = {0};
  if (!fx_vk_image_create_2d(
          img->vk, src->width, src->height, target_fmt,
          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &tmp
      )) {
    return false;
  }

  VkCommandBuffer cmd = fx_vk_begin_oneshot(img->vk);
  if (cmd == VK_NULL_HANDLE) {
    fx_vk_image_destroy(&tmp);
    return false;
  }

  bool was_foreign = img->foreign_owned;
  VkImageLayout prev_layout = img->layout;
  VkPipelineStageFlags2 prev_stage = img->last_stage;
  VkAccessFlags2 prev_access = img->last_access;
  fx_vk_image_transition(
      img, cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, prev_stage, prev_access, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT
  );
  fx_vk_image_transition(
      &tmp, cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT
  );

  VkImageBlit blit = {
      .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
      .srcOffsets = {{src->x, src->y, 0}, {src->x + src->width, src->y + src->height, 1}},
      .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
      .dstOffsets = {{0, 0, 0}, {src->width, src->height, 1}},
  };
  vkCmdBlitImage(
      cmd, img->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tmp.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
      VK_FILTER_NEAREST
  );

  if (was_foreign) {
    fx_vk_image_release_foreign(img, cmd);
  } else if (prev_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
    fx_vk_image_transition(
        img, cmd, prev_layout, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
        prev_stage, prev_access
    );
  }

  bool ok = fx_vk_end_oneshot(img->vk, cmd);
  if (!ok) {
    img->layout = prev_layout;
    img->last_stage = prev_stage;
    img->last_access = prev_access;
    img->foreign_owned = was_foreign;
  } else {
    ok = fx_vk_image_readback(&tmp, dst, stride, 0, 0, src->width, src->height);
  }
  fx_vk_image_destroy(&tmp);
  return ok;
}

static bool wait_for_readback_source(const struct fx_texture* texture, const struct fx_vk_image* img) {
  if (!img->is_external) {
    return true;
  }

  struct wlr_dmabuf_attributes dmabuf;
  if (texture->buffer == NULL || texture->buffer->buffer == NULL
      || !wlr_buffer_get_dmabuf(texture->buffer->buffer, &dmabuf)
      || dmabuf.n_planes <= 0 || dmabuf.n_planes > WLR_DMABUF_MAX_PLANES) {
    return false;
  }

  // DMA-BUF POLLIN waits for writes recorded in the reservation object.
  for (int i = 0; i < dmabuf.n_planes; i++) {
    if (dmabuf.fd[i] < 0) {
      return false;
    }
    struct pollfd pfd = {.fd = dmabuf.fd[i], .events = POLLIN};
    int result;
    do {
      result = poll(&pfd, 1, -1);
    } while (result < 0 && errno == EINTR);
    if (result != 1 || pfd.revents != POLLIN) {
      return false;
    }
  }
  return true;
}

static bool
fx_texture_read_pixels(struct wlr_texture* wlr_texture, const struct wlr_texture_read_pixels_options* options) {
  struct fx_texture* texture = fx_get_texture(wlr_texture);
  if (texture->capture_blocked) {
    return false;
  }

  struct wlr_box src;
  wlr_texture_read_pixels_options_get_src_box(options, wlr_texture, &src);

  struct fx_vk_image* img = fx_texture_vk_image(texture);
  uint32_t target_fmt = options->format != DRM_FORMAT_INVALID ? options->format : img->drm_format;
  const struct fx_vk_format* format = fx_vk_format_from_drm(target_fmt);
  if (format == NULL
      || options->data == NULL
      || src.width <= 0
      || src.height <= 0
      || src.x < 0
      || src.y < 0
      || src.width > img->width - src.x
      || src.height > img->height - src.y) {
    return false;
  }

  const uint64_t dst_width = (uint64_t)options->dst_x + src.width;
  const uint64_t dst_last_row = (uint64_t)options->dst_y + src.height - 1;
  if (dst_width > options->stride / format->bytes_per_pixel || dst_last_row >= SIZE_MAX / options->stride) {
    return false;
  }

  uint8_t* dst = options->data;
  dst += (size_t)options->dst_y * options->stride + (size_t)options->dst_x * format->bytes_per_pixel;
  if (!fx_renderer_wait_timeline(texture->fx_renderer, img->last_write_timeline)) {
    return false;
  }
  bool ok = false;
  if (target_fmt == img->drm_format) {
    ok = wait_for_readback_source(texture, img)
        && fx_vk_image_readback(img, dst, options->stride, src.x, src.y, src.width, src.height);
  } else {
    VkFormatProperties target_props;
    vkGetPhysicalDeviceFormatProperties(img->vk->phdev, format->vk_format, &target_props);
    VkFormatFeatureFlags src_features = img->external_format_features;
    if (!img->is_external) {
      VkFormatProperties src_props;
      vkGetPhysicalDeviceFormatProperties(img->vk->phdev, img->format, &src_props);
      src_features = src_props.optimalTilingFeatures;
    }
    if ((src_features & VK_FORMAT_FEATURE_BLIT_SRC_BIT)
        && (target_props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
      ok = wait_for_readback_source(texture, img)
          && read_pixels_with_blit(img, &src, dst, options->stride, target_fmt);
    } else if (target_props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) {
      ok = read_pixels_with_draw(wlr_texture, &src, dst, options->stride, target_fmt);
    }
  }

  if (ok && !img->has_alpha) {
    int alpha_off = alpha_byte_offset_8888(target_fmt);
    if (alpha_off >= 0) {
      force_opaque_alpha_8888(dst, options->stride, src.width, src.height, alpha_off);
    }
  }
  return ok;
}

static uint32_t fx_texture_preferred_read_format(struct wlr_texture* wlr_texture) {
  struct fx_texture* texture = fx_get_texture(wlr_texture);
  return texture->has_alpha ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888;
}

static void texture_handle_buffer_destroy(struct wlr_texture* wlr_texture) {
  fx_texture_destroy(fx_get_texture(wlr_texture));
}

static const struct wlr_texture_impl texture_impl = {
    .update_from_buffer = fx_texture_update_from_buffer,
    .read_pixels = fx_texture_read_pixels,
    .preferred_read_format = fx_texture_preferred_read_format,
    .destroy = texture_handle_buffer_destroy,
};

static struct fx_texture* fx_texture_create(struct fx_renderer* renderer, uint32_t width, uint32_t height) {
  struct fx_texture* texture = calloc(1, sizeof(struct fx_texture));
  if (texture == NULL) {
    wlr_log_errno(WLR_ERROR, "Allocation failed");
    return NULL;
  }
  wlr_texture_init(&texture->wlr_texture, &renderer->wlr_renderer, &texture_impl, width, height);
  texture->fx_renderer = renderer;
  wl_list_insert(&renderer->textures, &texture->link);
  return texture;
}

static struct wlr_texture* fx_texture_from_pixels(
    struct wlr_renderer* wlr_renderer, uint32_t drm_format, uint32_t stride, uint32_t width, uint32_t height,
    const void* data
) {
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);

  const struct fx_vk_format* fmt = fx_vk_format_from_drm(drm_format);
  if (fmt == NULL) {
    wlr_log(WLR_ERROR, "Unsupported pixel format 0x%" PRIX32, drm_format);
    return NULL;
  }

  struct fx_texture* texture = fx_texture_create(renderer, width, height);
  if (texture == NULL) {
    return NULL;
  }

  VkFormatProperties fmt_props;
  vkGetPhysicalDeviceFormatProperties(renderer->vk->phdev, fmt->vk_format, &fmt_props);
  VkImageUsageFlags usage =
      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  if ((fmt_props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0) {
    usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  }
  if (!fx_vk_image_create_2d(renderer->vk, (int)width, (int)height, drm_format, usage, &texture->image)) {
    wl_list_remove(&texture->link);
    free(texture);
    return NULL;
  }

  if (!fx_vk_image_upload_shm(&texture->image, data, stride, 0, 0, (int)width, (int)height)) {
    fx_vk_image_destroy(&texture->image);
    wl_list_remove(&texture->link);
    free(texture);
    return NULL;
  }

  texture->owns_image = true;
  texture->has_alpha = fmt->has_alpha;
  texture->drm_format = drm_format;
  return &texture->wlr_texture;
}

static struct wlr_texture* texture_from_framebuffer(
    struct fx_renderer* renderer, struct fx_framebuffer* buffer, struct wlr_buffer* locked_buffer,
    struct fx_vk_image* image
) {
  if (image->image == VK_NULL_HANDLE) {
    return NULL;
  }
  int width = buffer->buffer != NULL ? buffer->buffer->width : buffer->image.width;
  int height = buffer->buffer != NULL ? buffer->buffer->height : buffer->image.height;

  struct fx_texture* texture = fx_texture_create(renderer, (uint32_t)width, (uint32_t)height);
  if (texture == NULL) {
    return NULL;
  }

  texture->buffer = buffer;
  texture->framebuffer_image = image;
  texture->owns_image = false;
  texture->drm_format = DRM_FORMAT_INVALID;
  texture->has_alpha = image->has_alpha;
  texture->locked_buffer = locked_buffer != NULL ? wlr_buffer_lock(locked_buffer) : NULL;
  return &texture->wlr_texture;
}

struct wlr_texture* fx_texture_from_framebuffer(
    struct fx_renderer* renderer, struct fx_framebuffer* buffer, struct wlr_buffer* locked_buffer
) {
  return texture_from_framebuffer(renderer, buffer, locked_buffer, &buffer->image);
}

bool fx_framebuffer_copy(
    struct fx_framebuffer* target, struct fx_framebuffer* source, enum wlr_color_transfer_function transfer_function,
    enum wlr_color_transfer_function target_tf
) {
  if (target->buffer == NULL) {
    return false;
  }
  struct fx_renderer* renderer = target->renderer;
  struct wlr_texture* texture = fx_texture_from_framebuffer(renderer, source, source->buffer);
  if (texture == NULL) {
    return false;
  }

  struct wlr_render_pass* pass = wlr_renderer_begin_buffer_pass(&renderer->wlr_renderer, target->buffer, NULL);
  if (pass == NULL) {
    wlr_texture_destroy(texture);
    return false;
  }
  fx_get_render_pass(pass)->implicit_sync_target = false;
  fx_get_render_pass(pass)->sdr_tf = target_tf;

  struct wlr_box box = {
      .width = target->buffer->width,
      .height = target->buffer->height,
  };
  wlr_render_pass_add_texture(
      pass,
      &(struct wlr_render_texture_options){
          .texture = texture,
          .dst_box = box,
          .filter_mode = WLR_SCALE_FILTER_NEAREST,
          .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
          .transfer_function = transfer_function,
      }
  );
  bool ok = wlr_render_pass_submit(pass);
  wlr_texture_destroy(texture);
  return ok;
}

static bool update_sdr_capture_buffer(struct fx_framebuffer* output_buffer) {
  struct fx_offscreen_buffers* output_buffers = output_buffer->output_buffers;
  struct fx_framebuffer* blend_buffer = output_buffer->blend_buffer;
  struct fx_framebuffer** capture_buffer = &output_buffer->sdr_capture_buffer;
  if (output_buffers != NULL) {
    if (output_buffer->output_generation != 0
        && output_buffers->sdr_capture_generation == output_buffer->output_generation
        && output_buffers->sdr_capture_buffer != NULL
        && output_buffers->sdr_capture_buffer->buffer != NULL
        && output_buffers->sdr_capture_buffer->buffer->width == output_buffer->buffer->width
        && output_buffers->sdr_capture_buffer->buffer->height == output_buffer->buffer->height
        && output_buffers->sdr_capture_buffer->drm_format == output_buffer->drm_format) {
      return true;
    }
    if (!output_buffers->blend_valid || output_buffer->output_generation != output_buffers->blend_generation) {
      return false;
    }
    blend_buffer = output_buffers->blend_buffer;
    capture_buffer = &output_buffers->sdr_capture_buffer;
  } else if (output_buffer->sdr_capture_valid) {
    return true;
  }
  if (blend_buffer == NULL) {
    return false;
  }
  if (*capture_buffer != NULL && (*capture_buffer)->buffer != NULL && (*capture_buffer)->buffer->n_locks > 0) {
    wlr_log(WLR_DEBUG, "SDR capture buffer is still in use");
    return false;
  }

  struct fx_renderer* renderer = output_buffer->renderer;
  uint32_t format = output_buffer->drm_format;
  struct wlr_allocator* allocator = output_buffers != NULL ? output_buffers->allocator : renderer->allocator;
  if (allocator == NULL) {
    return false;
  }

  bool failed = false;
  fx_framebuffer_get_or_create_custom(
      renderer, allocator, output_buffer->buffer->width, output_buffer->buffer->height, format, capture_buffer, &failed
  );
  if (failed || *capture_buffer == NULL) {
    return false;
  }
  if (output_buffers != NULL) {
    output_buffers->sdr_capture_generation = 0;
  } else {
    (*capture_buffer)->sdr_capture_parent = output_buffer;
  }

  bool valid = fx_framebuffer_copy(
      *capture_buffer, blend_buffer, WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR, output_buffer->sdr_capture_tf
  );
  if (output_buffers != NULL) {
    output_buffers->sdr_capture_generation = valid ? output_buffer->output_generation : 0;
  } else {
    output_buffer->sdr_capture_valid = valid;
  }
  return valid;
}

static struct wlr_texture* fx_texture_from_dmabuf(struct wlr_renderer* wlr_renderer, struct wlr_buffer* wlr_buffer) {
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);
  struct fx_framebuffer* buffer = fx_framebuffer_get_or_create(renderer, wlr_buffer);
  if (buffer == NULL) {
    return NULL;
  }

  struct fx_framebuffer* texture_buffer = buffer;
  if (buffer->effect_capture_valid && buffer->effect_capture_buffer != NULL) {
    texture_buffer = buffer->effect_capture_buffer;
  } else if (buffer->capture_protected) {
    struct wlr_texture* texture =
        texture_from_framebuffer(renderer, buffer, buffer->buffer, fx_framebuffer_sampling_image(buffer));
    if (texture != NULL) {
      fx_get_texture(texture)->capture_blocked = true;
    }
    return texture;
  } else if (buffer->capture_sdr) {
    if (!update_sdr_capture_buffer(buffer)) {
      return NULL;
    }
    texture_buffer =
        buffer->output_buffers != NULL ? buffer->output_buffers->sdr_capture_buffer : buffer->sdr_capture_buffer;
  }
  return texture_from_framebuffer(
      renderer, texture_buffer, texture_buffer->buffer, fx_framebuffer_sampling_image(texture_buffer)
  );
}

struct wlr_texture* fx_texture_from_buffer(struct wlr_renderer* wlr_renderer, struct wlr_buffer* buffer) {
  struct fx_renderer* renderer = fx_get_renderer(wlr_renderer);

  void* data = NULL;
  uint32_t format = DRM_FORMAT_INVALID;
  size_t stride = 0;
  struct wlr_dmabuf_attributes dmabuf;
  if (wlr_buffer_get_dmabuf(buffer, &dmabuf) || fx_framebuffer_lookup(renderer, buffer) != NULL) {
    return fx_texture_from_dmabuf(&renderer->wlr_renderer, buffer);
  } else if (wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride)) {
    struct wlr_texture* tex = fx_texture_from_pixels(wlr_renderer, format, stride, buffer->width, buffer->height, data);
    wlr_buffer_end_data_ptr_access(buffer);
    return tex;
  } else {
    return NULL;
  }
}
