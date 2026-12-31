#include "render/fx_renderer/fx_renderer.h"

#include <assert.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <linux/dma-buf.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/interface.h>
#include <wlr/util/log.h>

static VkImageUsageFlags custom_fb_usage(const struct fx_vk_device* vk, uint32_t drm_format) {
  const struct fx_vk_format* fmt = fx_vk_format_from_drm(drm_format);
  if (fmt != NULL && !fmt->force_opaque && fx_vk_format_supports_storage(vk, fmt->vk_format)) {
    return FX_VK_FRAMEBUFFER_USAGE | VK_IMAGE_USAGE_STORAGE_BIT;
  }
  return FX_VK_FRAMEBUFFER_USAGE;
}

static void handle_buffer_destroy(struct wlr_addon* addon) {
  struct fx_framebuffer* buffer = wl_container_of(addon, buffer, addon);
  fx_framebuffer_destroy(buffer);
}

static const struct wlr_addon_interface buffer_addon_impl = {
    .name = "fx_framebuffer",
    .destroy = handle_buffer_destroy,
};

uint64_t fx_framebuffer_bytes(const struct fx_framebuffer* fb) {
  if (fb == NULL) {
    return 0;
  }
  int width = fb->buffer != NULL ? fb->buffer->width : fb->image.width;
  int height = fb->buffer != NULL ? fb->buffer->height : fb->image.height;
  uint64_t bpp = fb->drm_format == DRM_FORMAT_ABGR16161616F ? 8 : 4;
  return (uint64_t)width * (uint64_t)height * bpp;
}

static void clear_framebuffer_image(struct fx_vk_device* vk, struct fx_vk_image* img) {
  VkCommandBuffer cmd = fx_vk_begin_oneshot(vk);
  if (cmd == VK_NULL_HANDLE) {
    return;
  }

  fx_vk_image_transition(
      img, cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT
  );

  VkClearColorValue clear_color = {.float32 = {0.0F, 0.0F, 0.0F, 0.0F}};
  VkImageSubresourceRange range = {
      .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
      .baseMipLevel = 0,
      .levelCount = 1,
      .baseArrayLayer = 0,
      .layerCount = 1,
  };
  vkCmdClearColorImage(cmd, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear_color, 1, &range);

  fx_vk_image_transition(
      img, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
      VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
  );

  fx_vk_end_oneshot(vk, cmd);
}

void fx_framebuffer_get_or_create_custom(
    struct fx_renderer* renderer, struct wlr_allocator* allocator, int width, int height, uint32_t format,
    struct fx_framebuffer** fx_framebuffer, bool* failed
) {
  if (*failed) {
    return;
  }

  if (*fx_framebuffer != NULL) {
    struct wlr_buffer* wlr_buffer = (*fx_framebuffer)->buffer;
    int cur_w = wlr_buffer != NULL ? wlr_buffer->width : (*fx_framebuffer)->image.width;
    int cur_h = wlr_buffer != NULL ? wlr_buffer->height : (*fx_framebuffer)->image.height;
    if (cur_w == width && cur_h == height && (*fx_framebuffer)->drm_format == format) {
      return;
    }
    if (wlr_buffer != NULL) {
      wlr_buffer_drop(wlr_buffer);
    } else {
      fx_framebuffer_destroy(*fx_framebuffer);
    }
    *fx_framebuffer = NULL;
  }

  if (allocator != NULL) {
    const struct wlr_drm_format_set* formats = allocator->buffer_caps & WLR_BUFFER_CAP_DMABUF
        ? &renderer->vk->dmabuf_render_formats : &renderer->vk->data_ptr_render_formats;
    const struct wlr_drm_format* drm_format = wlr_drm_format_set_get(formats, format);
    if (drm_format != NULL) {
      struct wlr_buffer* wlr_buffer = wlr_allocator_create_buffer(allocator, width, height, drm_format);
      if (wlr_buffer != NULL) {
        struct fx_framebuffer* fb = NULL;
        if (renderer->vk->is_software && (allocator->buffer_caps & WLR_BUFFER_CAP_DMABUF)) {
          // On software Vulkan (lavapipe), internal offscreen/scratch framebuffers must use
          // native VK_IMAGE_TILING_OPTIMAL images rather than linear DMA-BUFs so llvmpipe's
          // 4-row tile rasterizer never reads/writes past a page-aligned linear buffer.
          fb = calloc(1, sizeof(*fb));
          if (fb != NULL) {
            fb->buffer = wlr_buffer;
            fb->renderer = renderer;
            fb->drm_format = format;
            fb->owned = true;
            if (fx_vk_image_create_2d(
                    renderer->vk, width, height, format, custom_fb_usage(renderer->vk, format), &fb->image
                )) {
              wlr_addon_init(&fb->addon, &wlr_buffer->addons, renderer, &buffer_addon_impl);
              wl_list_insert(&renderer->buffers, &fb->link);
            } else {
              free(fb);
              fb = NULL;
            }
          }
        } else {
          fb = fx_framebuffer_get_or_create(renderer, wlr_buffer);
        }
        if (fb != NULL) {
          fb->owned = true;
          *fx_framebuffer = fb;
        } else {
          wlr_buffer_drop(wlr_buffer);
        }
      }
    }
  }

  if (*fx_framebuffer == NULL) {
    struct fx_framebuffer* fb = calloc(1, sizeof(*fb));
    if (fb == NULL) {
      wlr_log_errno(WLR_ERROR, "Allocation failed");
      *failed = true;
      return;
    }
    fb->renderer = renderer;
    fb->drm_format = format;
    fb->owned = true;
    if (!fx_vk_image_create_2d(
            renderer->vk, width, height, format, custom_fb_usage(renderer->vk, format), &fb->image
        )) {
      wlr_log(WLR_ERROR, "Failed to create owned Vulkan 2D image for custom framebuffer");
      free(fb);
      *failed = true;
      return;
    }
    wl_list_insert(&renderer->buffers, &fb->link);
    *fx_framebuffer = fb;
  }

  renderer->stats.alloc_count++;
  clear_framebuffer_image(renderer->vk, &(*fx_framebuffer)->image);
}

struct fx_framebuffer* fx_framebuffer_lookup(struct fx_renderer* renderer, struct wlr_buffer* wlr_buffer) {
  struct wlr_addon* addon = wlr_addon_find(&wlr_buffer->addons, renderer, &buffer_addon_impl);
  if (addon == NULL) {
    return NULL;
  }
  struct fx_framebuffer* buffer = wl_container_of(addon, buffer, addon);
  return buffer;
}

struct fx_framebuffer* fx_framebuffer_get_or_create(struct fx_renderer* renderer, struct wlr_buffer* wlr_buffer) {
  struct wlr_addon* addon = wlr_addon_find(&wlr_buffer->addons, renderer, &buffer_addon_impl);
  if (addon) {
    struct fx_framebuffer* buffer = wl_container_of(addon, buffer, addon);
    return buffer;
  }

  struct fx_framebuffer* buffer = calloc(1, sizeof(*buffer));
  if (buffer == NULL) {
    wlr_log_errno(WLR_ERROR, "Allocation failed");
    return NULL;
  }
  buffer->buffer = wlr_buffer;
  buffer->renderer = renderer;

  struct wlr_dmabuf_attributes dmabuf = {0};
  if (wlr_buffer_get_dmabuf(wlr_buffer, &dmabuf)) {
    buffer->drm_format = dmabuf.format;
    const VkImageUsageFlags sample_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (dmabuf.n_planes == 1
        && fx_renderer_layout_needs_readback(&renderer->wlr_renderer, dmabuf.format, dmabuf.modifier)) {
      if (!fx_vk_image_import_dmabuf(renderer->vk, &dmabuf, sample_usage, &buffer->readback_sample)) {
        goto error_buffer;
      }
      buffer->readback = true;
    } else if (!fx_vk_image_import_dmabuf(renderer->vk, &dmabuf, FX_VK_FRAMEBUFFER_USAGE, &buffer->image)) {
      if (!fx_vk_image_import_dmabuf(renderer->vk, &dmabuf, sample_usage, &buffer->image)) {
        goto error_buffer;
      }
      buffer->external_only = true;
    }
    struct fx_vk_image* imported = buffer->readback ? &buffer->readback_sample : &buffer->image;
    imported->backing_buffer = wlr_buffer;
  } else {
    void* data = NULL;
    uint32_t format = DRM_FORMAT_INVALID;
    size_t stride = 0;
    if (!wlr_buffer_begin_data_ptr_access(wlr_buffer, WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &data, &format, &stride)) {
      goto error_buffer;
    }
    wlr_buffer_end_data_ptr_access(wlr_buffer);

    buffer->drm_format = format;
    if (!fx_vk_image_create_2d(
            renderer->vk, wlr_buffer->width, wlr_buffer->height, format, FX_VK_FRAMEBUFFER_USAGE, &buffer->image
        )) {
      goto error_buffer;
    }
    buffer->readback = true;
  }

  wlr_addon_init(&buffer->addon, &wlr_buffer->addons, renderer, &buffer_addon_impl);
  wl_list_insert(&renderer->buffers, &buffer->link);

  wlr_log(WLR_DEBUG, "Created Vulkan framebuffer for buffer %dx%d", wlr_buffer->width, wlr_buffer->height);
  return buffer;

error_buffer:
  free(buffer);
  return NULL;
}

bool fx_framebuffer_prepare_render(struct fx_framebuffer* buffer) {
  if (buffer->image.image != VK_NULL_HANDLE) {
    return true;
  }
  return fx_vk_image_create_2d(
      buffer->renderer->vk, buffer->buffer->width, buffer->buffer->height,
      buffer->drm_format, FX_VK_FRAMEBUFFER_USAGE, &buffer->image
  );
}

struct fx_vk_image* fx_framebuffer_sampling_image(struct fx_framebuffer* buffer) {
  return buffer->readback_sample.image != VK_NULL_HANDLE ? &buffer->readback_sample : &buffer->image;
}

static bool dmabuf_write_sync(int fd, uint64_t flags) {
  struct dma_buf_sync sync = {.flags = flags | DMA_BUF_SYNC_WRITE};
  int result;
  do {
    result = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
  } while (result < 0 && (errno == EINTR || errno == EAGAIN));
  return result == 0;
}

static bool write_back_dmabuf(const struct wlr_dmabuf_attributes* dmabuf, struct fx_vk_image* image) {
  const struct fx_vk_format* format = fx_vk_format_from_drm(dmabuf->format);
  if (dmabuf->n_planes != 1 || dmabuf->modifier != DRM_FORMAT_MOD_LINEAR
      || dmabuf->width <= 0 || dmabuf->height <= 0 || format == NULL) {
    return false;
  }

  const uint64_t row_bytes = (uint64_t)dmabuf->width * format->bytes_per_pixel;
  const uint64_t length = dmabuf->offset[0] + (uint64_t)dmabuf->stride[0] * (dmabuf->height - 1) + row_bytes;
  const int fd = dmabuf->fd[0];
  const off_t size = lseek(fd, 0, SEEK_END);
  if (dmabuf->stride[0] < row_bytes || length > SIZE_MAX || size < 0 || (uint64_t)size < length) {
    wlr_log(WLR_ERROR, "Readback target has an unexpected DMA-BUF layout");
    return false;
  }

  void* mapping = mmap(NULL, (size_t)length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mapping == MAP_FAILED) {
    wlr_log_errno(WLR_ERROR, "Failed to map readback target");
    return false;
  }

  bool ok = dmabuf_write_sync(fd, DMA_BUF_SYNC_START);
  if (ok) {
    ok = fx_vk_image_readback(
        image, (uint8_t*)mapping + dmabuf->offset[0], dmabuf->stride[0], 0, 0, dmabuf->width, dmabuf->height
    );
    ok = dmabuf_write_sync(fd, DMA_BUF_SYNC_END) && ok;
  }
  munmap(mapping, (size_t)length);
  if (!ok) {
    wlr_log(WLR_ERROR, "Failed to copy the rendered pixels to the DMA-BUF");
  }
  return ok;
}

bool fx_framebuffer_write_back(struct fx_framebuffer* buffer) {
  assert(buffer->readback);
  if (buffer->buffer == NULL) {
    return false;
  }

  struct wlr_dmabuf_attributes dmabuf = {0};
  if (wlr_buffer_get_dmabuf(buffer->buffer, &dmabuf)) {
    return write_back_dmabuf(&dmabuf, &buffer->image);
  }

  void* data = NULL;
  uint32_t format = DRM_FORMAT_INVALID;
  size_t stride = 0;
  if (!wlr_buffer_begin_data_ptr_access(buffer->buffer, WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &data, &format, &stride)) {
    return false;
  }

  if (!fx_renderer_wait_timeline(buffer->renderer, buffer->image.last_write_timeline)) {
    wlr_buffer_end_data_ptr_access(buffer->buffer);
    return false;
  }
  bool ok =
      fx_vk_image_readback(&buffer->image, data, (uint32_t)stride, 0, 0, buffer->buffer->width, buffer->buffer->height);
  wlr_buffer_end_data_ptr_access(buffer->buffer);
  return ok;
}

void fx_framebuffer_release_effect_capture(struct fx_framebuffer* fx_buffer) {
  struct fx_framebuffer* capture = fx_buffer->effect_capture_buffer;
  fx_buffer->effect_capture_valid = false;
  fx_buffer->effect_capture_owner = NULL;
  if (capture == NULL) {
    return;
  }
  fx_buffer->effect_capture_buffer = NULL;
  capture->effect_capture_parent = NULL;
  if (capture->buffer != NULL) {
    wlr_buffer_drop(capture->buffer);
  } else {
    fx_framebuffer_destroy(capture);
  }
}

void fx_framebuffer_destroy(struct fx_framebuffer* fx_buffer) {
  if (!fx_buffer) {
    wlr_log(WLR_ERROR, "Trying to destroy an already destroyed fx_framebuffer");
    return;
  }

  if (fx_buffer->blend_buffer != NULL) {
    struct fx_framebuffer* blend = fx_buffer->blend_buffer;
    blend->blend_parent = NULL;
    fx_buffer->blend_buffer = NULL;
    if (blend->buffer != NULL) {
      wlr_buffer_drop(blend->buffer);
    } else {
      fx_framebuffer_destroy(blend);
    }
  }
  if (fx_buffer->blend_parent != NULL) {
    fx_buffer->blend_parent->blend_buffer = NULL;
    fx_buffer->blend_parent = NULL;
  }
  if (fx_buffer->sdr_capture_buffer != NULL) {
    struct fx_framebuffer* capture = fx_buffer->sdr_capture_buffer;
    capture->sdr_capture_parent = NULL;
    fx_buffer->sdr_capture_buffer = NULL;
    if (capture->buffer != NULL) {
      wlr_buffer_drop(capture->buffer);
    } else {
      fx_framebuffer_destroy(capture);
    }
  }
  if (fx_buffer->sdr_capture_parent != NULL) {
    fx_buffer->sdr_capture_parent->sdr_capture_buffer = NULL;
    fx_buffer->sdr_capture_parent->sdr_capture_valid = false;
    fx_buffer->sdr_capture_parent = NULL;
  }
  fx_framebuffer_release_effect_capture(fx_buffer);
  if (fx_buffer->effect_capture_parent != NULL) {
    fx_buffer->effect_capture_parent->effect_capture_buffer = NULL;
    fx_buffer->effect_capture_parent->effect_capture_valid = false;
    fx_buffer->effect_capture_parent = NULL;
  }

  wl_list_remove(&fx_buffer->link);
  if (fx_buffer->buffer != NULL) {
    wlr_addon_finish(&fx_buffer->addon);
  }

  fx_renderer_retire_image(fx_buffer->renderer, NULL, &fx_buffer->image);
  fx_renderer_retire_image(fx_buffer->renderer, NULL, &fx_buffer->readback_sample);
  free(fx_buffer);
}
