#include "render/fx_renderer/effect.h"
#include "render_fixture.h"

#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/interfaces/wlr_ext_image_capture_source_v1.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>

#define TARGET_WIDTH 64
#define TARGET_HEIGHT 48

// DMA_BUF_SYNC_START also waits for the buffer's write fences, such as the
// render fence a native pass attaches on submit.
static bool dmabuf_sync(int fd, uint64_t flags) {
  struct dma_buf_sync sync = {.flags = flags | DMA_BUF_SYNC_READ};
  return ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0;
}

// Reads one 32-bit pixel from the actual buffer, bypassing Vulkan.
static bool read_mapped_pixel(struct wlr_buffer* buffer, int x, int y, uint32_t* out) {
  struct wlr_dmabuf_attributes dmabuf = {0};
  if (!wlr_buffer_get_dmabuf(buffer, &dmabuf)) {
    void* data;
    uint32_t format;
    size_t stride;
    if (!check(
            wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride),
            "target exposes CPU pixels"
        )) {
      return false;
    }
    memcpy(out, (const uint8_t*)data + (size_t)y * stride + (size_t)x * 4, sizeof(*out));
    wlr_buffer_end_data_ptr_access(buffer);
    return true;
  }
  const size_t size = dmabuf.offset[0] + (size_t)dmabuf.stride[0] * buffer->height;
  uint8_t* map = mmap(NULL, size, PROT_READ, MAP_SHARED, dmabuf.fd[0], 0);
  if (!check(map != MAP_FAILED, "target DMA-BUF maps")) {
    return false;
  }
  const bool synced = check(dmabuf_sync(dmabuf.fd[0], DMA_BUF_SYNC_START), "rendering into the DMA-BUF completes");
  if (synced) {
    memcpy(out, map + dmabuf.offset[0] + (size_t)y * dmabuf.stride[0] + (size_t)x * 4, sizeof(*out));
    dmabuf_sync(dmabuf.fd[0], DMA_BUF_SYNC_END);
  }
  munmap(map, size);
  return synced;
}

static bool expect_pixel(struct wlr_buffer* buffer, int x, int y, uint32_t expected) {
  uint32_t pixel = 0;
  if (!read_mapped_pixel(buffer, x, y, &pixel)) {
    return false;
  }
  if (pixel != expected) {
    fprintf(stderr, "FAIL: pixel (%d, %d) is 0x%08X, expected 0x%08X\n", x, y, pixel, expected);
    return false;
  }
  return true;
}

static bool expect_pixel_rgb(struct wlr_buffer* buffer, int x, int y, uint32_t expected) {
  uint32_t pixel = 0;
  if (!read_mapped_pixel(buffer, x, y, &pixel)) {
    return false;
  }
  if ((pixel & 0x00FFFFFFU) != expected) {
    fprintf(stderr, "FAIL: pixel (%d, %d) is 0x%08X, expected RGB 0x%06X\n", x, y, pixel, expected);
    return false;
  }
  return true;
}

static struct wlr_buffer* create_linear_buffer_format(struct fixture* fixture, uint32_t format) {
  struct wlr_drm_format_set linear = {0};
  wlr_drm_format_set_add(&linear, format, DRM_FORMAT_MOD_LINEAR);
  struct wlr_buffer* buffer = wlr_allocator_create_buffer(
      fixture->allocator, TARGET_WIDTH, TARGET_HEIGHT, wlr_drm_format_set_get(&linear, format)
  );
  wlr_drm_format_set_finish(&linear);
  return buffer;
}

static struct wlr_buffer* create_linear_buffer(struct fixture* fixture) {
  return create_linear_buffer_format(fixture, DRM_FORMAT_ARGB8888);
}

// Red, with a blue block in the top-left quarter of the top rows.
static bool render_pattern(struct fixture* fixture, struct wlr_buffer* buffer) {
  struct wlr_render_pass* pass = wlr_renderer_begin_buffer_pass(fixture->renderer, buffer, NULL);
  if (!check(pass != NULL, "begin a pass on the LINEAR buffer")) {
    return false;
  }
  wlr_render_pass_add_rect(
      pass,
      &(struct wlr_render_rect_options){
          .box = {.width = TARGET_WIDTH, .height = TARGET_HEIGHT},
          .color = {.r = 1.0F, .a = 1.0F},
          .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
      }
  );
  wlr_render_pass_add_rect(
      pass,
      &(struct wlr_render_rect_options){
          .box = {.width = TARGET_WIDTH / 2, .height = TARGET_HEIGHT / 4},
          .color = {.b = 1.0F, .a = 1.0F},
          .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
      }
  );
  return check(wlr_render_pass_submit(pass), "submit the pass");
}

static bool linear_is_render_format(struct fixture* fixture) {
  const struct wlr_drm_format_set* formats = fixture->renderer->impl->get_render_formats(fixture->renderer);
  return check(
      wlr_drm_format_set_has(formats, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR), "ARGB8888 LINEAR is a render format"
  );
}

static bool buffer_needs_readback(struct fixture* fixture, struct wlr_buffer* buffer) {
  struct wlr_dmabuf_attributes dmabuf;
  return !wlr_buffer_get_dmabuf(buffer, &dmabuf)
      || fx_renderer_layout_needs_readback(fixture->renderer, dmabuf.format, dmabuf.modifier);
}

static bool test_staged_effect_capture(struct fixture* fixture) {
  struct fx_renderer* renderer = fx_get_renderer(fixture->renderer);
  if (!wlr_drm_format_set_add(&renderer->vk->readback_formats, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR)) {
    return false;
  }
  struct wlr_buffer* buffer = create_linear_buffer(fixture);
  if (!check(buffer != NULL, "allocate a staged LINEAR buffer")) {
    return false;
  }

  struct wlr_dmabuf_attributes dmabuf;
  if (!wlr_buffer_get_dmabuf(buffer, &dmabuf)) {
    wlr_buffer_drop(buffer);
    return true;
  }

  bool ok = render_pattern(fixture, buffer);
  struct fx_framebuffer* framebuffer = fx_framebuffer_lookup(renderer, buffer);
  ok = ok && check(
      framebuffer != NULL && framebuffer->readback && framebuffer->readback_sample.is_external,
      "force separate staging and external images"
  );
  struct wlr_render_pass* pass = ok ? wlr_renderer_begin_buffer_pass(fixture->renderer, buffer, NULL) : NULL;
  if (check(pass != NULL, "begin a new staged frame")) {
    wlr_render_pass_add_rect(
        pass,
        &(struct wlr_render_rect_options){
            .box = {.width = TARGET_WIDTH, .height = TARGET_HEIGHT},
            .color = {.g = 1.0F, .a = 1.0F},
            .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
        }
    );
    ok = check(
        fx_render_pass_save_effect_capture(fx_get_render_pass(pass)),
        "capture the new frame before LINEAR writeback"
    );
    ok = check(wlr_render_pass_submit(pass), "submit the staged frame") && ok;
  } else {
    ok = false;
  }

  uint32_t pixels[TARGET_WIDTH * TARGET_HEIGHT] = {0};
  ok = ok
      && check(framebuffer->effect_capture_valid, "publish the saved effect capture")
      && check(read_buffer(fixture, buffer, DRM_FORMAT_ARGB8888, TARGET_WIDTH * sizeof(pixels[0]), pixels),
               "read the saved staged frame")
      && check(pixels[0] == 0xFF00FF00, "capture uses the new staged frame instead of stale DMA-BUF pixels");
  wlr_buffer_drop(buffer);
  return ok;
}

// The cursor plane path: wlroots intersects the plane's LINEAR-only ARGB8888
// with the render formats and renders the cursor into that buffer.
static bool test_linear_target(struct fixture* fixture) {
  struct fx_renderer* renderer = fx_get_renderer(fixture->renderer);
  if (!linear_is_render_format(fixture)) {
    return false;
  }

  struct wlr_buffer* buffer = create_linear_buffer(fixture);
  if (!check(buffer != NULL, "allocate an ARGB8888 LINEAR buffer")) {
    return false;
  }

  bool ok = render_pattern(fixture, buffer);

  struct fx_framebuffer* framebuffer = fx_framebuffer_get_or_create(renderer, buffer);
  const bool expect_readback = buffer_needs_readback(fixture, buffer);
  ok = ok && check(
      framebuffer != NULL && framebuffer->readback == expect_readback,
      "ARGB8888 readback matches the allocated buffer"
  );
  // Rows in memory run top to bottom, as the cursor plane scans them out.
  ok = ok && expect_pixel(buffer, 0, 0, 0xFF0000FF);
  ok = ok && expect_pixel(buffer, TARGET_WIDTH / 2 - 1, TARGET_HEIGHT / 4 - 1, 0xFF0000FF);
  ok = ok && expect_pixel(buffer, TARGET_WIDTH / 2, 0, 0xFFFF0000);
  ok = ok && expect_pixel(buffer, TARGET_WIDTH - 1, TARGET_HEIGHT - 1, 0xFFFF0000);

  wlr_buffer_drop(buffer);
  return ok && test_staged_effect_capture(fixture);
}

static bool test_linear_xrgb_target(struct fixture* fixture) {
  struct fx_renderer* renderer = fx_get_renderer(fixture->renderer);
  const struct wlr_drm_format_set* formats = fixture->renderer->impl->get_render_formats(fixture->renderer);
  if (!wlr_drm_format_set_has(formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR)) {
    fprintf(stderr, "SKIP: XRGB8888 LINEAR is not a render format on this device\n");
    return true;
  }

  struct wlr_buffer* buffer = create_linear_buffer_format(fixture, DRM_FORMAT_XRGB8888);
  if (!check(buffer != NULL, "allocate an XRGB8888 LINEAR buffer")) {
    return false;
  }

  bool ok = render_pattern(fixture, buffer);

  struct fx_framebuffer* framebuffer = fx_framebuffer_get_or_create(renderer, buffer);
  const bool expect_readback = buffer_needs_readback(fixture, buffer);
  ok = ok
      && check(
           framebuffer != NULL && framebuffer->readback == expect_readback,
           "XRGB8888 readback matches the allocated buffer"
      );
  // Alpha is not part of XRGB8888; compare RGB bytes only.
  ok = ok && expect_pixel_rgb(buffer, 0, 0, 0x0000FF);
  ok = ok && expect_pixel_rgb(buffer, TARGET_WIDTH / 2, 0, 0xFF0000);
  if (ok) {
    struct fx_vk_image* image = fx_framebuffer_sampling_image(framebuffer);
    const VkFormatFeatureFlags saved_features = image->external_format_features;
    image->external_format_features &= ~VK_FORMAT_FEATURE_BLIT_SRC_BIT;
    struct wlr_texture* texture = wlr_texture_from_buffer(fixture->renderer, buffer);
    uint32_t pixels[8] = {0};
    ok = check(texture != NULL, "create the readback source texture")
        && check(
             wlr_texture_read_pixels(
                 texture,
                 &(struct wlr_texture_read_pixels_options){
                     .data = pixels,
                     .format = DRM_FORMAT_ABGR8888,
                     .stride = 4 * sizeof(pixels[0]),
                     .dst_x = 1,
                     .src_box = {.x = TARGET_WIDTH / 2 - 1, .width = 2, .height = 2},
                 }
             ),
             "convert an XRGB crop to ABGR"
        );
    ok = ok
        && check(
             pixels[0] == 0
                 && pixels[1] == 0xFFFF0000
                 && pixels[2] == 0xFF0000FF
                 && pixels[3] == 0
                 && pixels[4] == 0
                 && pixels[5] == 0xFFFF0000
                 && pixels[6] == 0xFF0000FF
                 && pixels[7] == 0,
             "conversion preserves channels, opacity, crop and destination padding"
        );
    wlr_texture_destroy(texture);
    image->external_format_features = saved_features;
  }
  wlr_buffer_drop(buffer);
  return ok;
}

static const struct wlr_ext_image_capture_source_v1_interface capture_source_impl = {0};

// Cursor capture sessions take their shared-memory format from the cursor
// swapchain: wlroots asks a texture of one of its buffers for the preferred
// read format and offers wl_shm only when there is one. The copy into the
// client's wl_shm buffer then reads the texture's pixels.
static bool test_linear_shm_capture(struct fixture* fixture) {
  if (!linear_is_render_format(fixture)) {
    return false;
  }

  struct wlr_drm_format_set linear = {0};
  wlr_drm_format_set_add(&linear, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
  struct wlr_swapchain* swapchain = wlr_swapchain_create(
      fixture->allocator, TARGET_WIDTH, TARGET_HEIGHT, wlr_drm_format_set_get(&linear, DRM_FORMAT_ARGB8888)
  );
  wlr_drm_format_set_finish(&linear);
  if (!check(swapchain != NULL, "create an ARGB8888 LINEAR swapchain")) {
    return false;
  }

  struct wlr_ext_image_capture_source_v1 source;
  wlr_ext_image_capture_source_v1_init(&source, &capture_source_impl);
  bool ok = check(
      wlr_ext_image_capture_source_v1_set_constraints_from_swapchain(&source, swapchain, fixture->renderer),
      "set capture constraints"
  );
  ok = ok
      && check(
           source.shm_formats_len == 1 && source.shm_formats[0] != DRM_FORMAT_INVALID,
           "the capture source offers a shared-memory format"
      );
  const uint32_t shm_format = ok ? source.shm_formats[0] : DRM_FORMAT_INVALID;
  wlr_ext_image_capture_source_v1_finish(&source);
  wlr_swapchain_destroy(swapchain);
  if (!ok) {
    return false;
  }

  struct wlr_buffer* buffer = create_linear_buffer(fixture);
  if (!check(buffer != NULL, "allocate an ARGB8888 LINEAR buffer")) {
    return false;
  }
  ok = render_pattern(fixture, buffer);

  uint32_t pixels[TARGET_WIDTH * TARGET_HEIGHT] = {0};
  ok = ok
      && check(
           shm_format == DRM_FORMAT_ARGB8888 || shm_format == DRM_FORMAT_ABGR8888,
           "the offered format is 8-bit with alpha"
      );
  ok = ok
      && check(
           read_buffer(fixture, buffer, DRM_FORMAT_ARGB8888, TARGET_WIDTH * sizeof(pixels[0]), pixels),
           "read the LINEAR buffer back as ARGB8888"
      );
  const struct {
    int x, y;
    uint32_t expected;
  } probes[] = {
      {0, 0, 0xFF0000FF},
      {TARGET_WIDTH / 2 - 1, TARGET_HEIGHT / 4 - 1, 0xFF0000FF},
      {TARGET_WIDTH / 2, 0, 0xFFFF0000},
      {TARGET_WIDTH - 1, TARGET_HEIGHT - 1, 0xFFFF0000},
  };
  for (size_t i = 0; ok && i < sizeof(probes) / sizeof(probes[0]); i++) {
    const uint32_t pixel = pixels[probes[i].y * TARGET_WIDTH + probes[i].x];
    if (pixel != probes[i].expected) {
      fprintf(
          stderr, "FAIL: read pixel (%d, %d) is 0x%08X, expected 0x%08X\n", probes[i].x, probes[i].y, pixel,
          probes[i].expected
      );
      ok = false;
    }
  }

  wlr_buffer_drop(buffer);
  return ok;
}

// A full-format DMA-BUF uses a native render modifier. A CPU buffer
// receives the same frame through writeback.
static bool test_full_format_avoids_readback(struct fixture* fixture) {
  struct fx_renderer* renderer = fx_get_renderer(fixture->renderer);
  struct wlr_buffer* buffer = create_output_buffer(fixture, DRM_FORMAT_ARGB8888, TARGET_WIDTH, TARGET_HEIGHT);
  if (!check(buffer != NULL, "allocate from the full ARGB8888 render format")) {
    return false;
  }
  struct fx_framebuffer* framebuffer = fx_framebuffer_get_or_create(renderer, buffer);
  struct wlr_dmabuf_attributes dmabuf;
  const bool dmabuf_target = wlr_buffer_get_dmabuf(buffer, &dmabuf);
  bool ok = check(
      framebuffer != NULL && framebuffer->readback == !dmabuf_target,
      "full-format DMA-BUF renders natively and CPU buffer receives writeback"
  );
  uint32_t pixels[TARGET_WIDTH * TARGET_HEIGHT] = {0};
  ok = ok && render_pattern(fixture, buffer)
      && check(read_buffer(fixture, buffer, DRM_FORMAT_ARGB8888, TARGET_WIDTH * sizeof(pixels[0]), pixels),
               "read the full-format frame")
      && check(pixels[0] == 0xFF0000FF && pixels[TARGET_WIDTH - 1] == 0xFFFF0000,
               "full-format rendering preserves the pattern");
  wlr_buffer_drop(buffer);
  return ok;
}

static bool test_modifier_foreign_release(struct fixture* fixture) {
  struct fx_renderer* renderer = fx_get_renderer(fixture->renderer);
  if (renderer->vk->is_software) {
    // Software Vulkan (lavapipe) has no hardware modifiers or DCC.
    return true;
  }

  struct fx_vk_device* reader_vk = fx_vk_device_create(renderer->vk->drm_fd, false);
  if (!check(reader_vk != NULL, "create independent Vulkan device for readback")) {
    return false;
  }

  const uint32_t formats[] = {DRM_FORMAT_XRGB2101010, DRM_FORMAT_ARGB8888};
  size_t tested = 0;
  bool ok = true;

  for (size_t fi = 0; fi < sizeof(formats) / sizeof(formats[0]) && ok; fi++) {
    const uint32_t drm_fmt = formats[fi];
    const struct wlr_drm_format* fmt =
        wlr_drm_format_set_get(&renderer->vk->dmabuf_render_formats, drm_fmt);
    if (fmt == NULL) {
      continue;
    }

    for (size_t mi = 0; mi < fmt->len && ok; mi++) {
      const uint64_t mod = fmt->modifiers[mi];
      if (mod == DRM_FORMAT_MOD_INVALID) {
        continue;
      }

      struct wlr_drm_format_set single = {0};
      wlr_drm_format_set_add(&single, drm_fmt, mod);
      struct wlr_buffer* buffer = wlr_allocator_create_buffer(
          fixture->allocator, TARGET_WIDTH, TARGET_HEIGHT,
          wlr_drm_format_set_get(&single, drm_fmt)
      );
      wlr_drm_format_set_finish(&single);
      if (buffer == NULL) {
        continue;
      }

      struct wlr_render_pass* pass = wlr_renderer_begin_buffer_pass(fixture->renderer, buffer, NULL);
      if (!check(pass != NULL, "begin pass on modifier buffer")) {
        wlr_buffer_drop(buffer);
        ok = false;
        break;
      }
      wlr_render_pass_add_rect(
          pass,
          &(struct wlr_render_rect_options){
              .box = {.width = TARGET_WIDTH, .height = TARGET_HEIGHT},
              .color = {.r = 0.2F, .g = 0.6F, .b = 0.8F, .a = 1.0F},
              .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
          }
      );
      if (!check(wlr_render_pass_submit(pass), "submit pass on modifier buffer")) {
        wlr_buffer_drop(buffer);
        ok = false;
        break;
      }

      struct fx_framebuffer* fb = fx_framebuffer_get_or_create(renderer, buffer);
      if (!check(fb != NULL && fb->image.foreign_owned,
                 "output buffer released to FOREIGN_EXT after submit")) {
        wlr_buffer_drop(buffer);
        ok = false;
        break;
      }

      struct wlr_dmabuf_attributes dmabuf = {0};
      if (!check(wlr_buffer_get_dmabuf(buffer, &dmabuf), "export modifier DMA-BUF")) {
        wlr_buffer_drop(buffer);
        ok = false;
        break;
      }

      struct fx_vk_image reader_img = {0};
      if (!check(fx_vk_image_import_dmabuf(
                     reader_vk, &dmabuf,
                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &reader_img),
                 "independent Vulkan device imports modifier DMA-BUF")) {
        wlr_buffer_drop(buffer);
        ok = false;
        break;
      }

      uint32_t pixel = 0;
      bool rb_ok = check(
          fx_vk_image_readback(&reader_img, &pixel, sizeof(pixel), TARGET_WIDTH / 2, TARGET_HEIGHT / 2, 1, 1),
          "independent Vulkan device reads back modifier DMA-BUF"
      );
      fx_vk_image_destroy(&reader_img);
      wlr_buffer_drop(buffer);
      if (!rb_ok) {
        ok = false;
        break;
      }

      uint8_t r = 0, g = 0, b = 0;
      if (drm_fmt == DRM_FORMAT_XRGB2101010) {
        r = (uint8_t)(((pixel >> 20) & 0x3FFu) >> 2);
        g = (uint8_t)(((pixel >> 10) & 0x3FFu) >> 2);
        b = (uint8_t)((pixel & 0x3FFu) >> 2);
      } else {
        r = (uint8_t)((pixel >> 16) & 0xFFu);
        g = (uint8_t)((pixel >> 8) & 0xFFu);
        b = (uint8_t)(pixel & 0xFFu);
      }
      // Expected ~(51, 153, 204) for (0.2, 0.6, 0.8)
      if (abs((int)r - 51) > 4 || abs((int)g - 153) > 4 || abs((int)b - 204) > 4) {
        fprintf(stderr,
                "FAIL: fmt=0x%08x mod=0x%016llx pixel=(%u,%u,%u) expected~(51,153,204)\n",
                drm_fmt, (unsigned long long)mod, r, g, b);
        ok = false;
        break;
      }
      tested++;
    }
  }

  fx_vk_device_destroy(reader_vk);
  if (ok && tested == 0) {
    fprintf(stderr, "FAIL: no GBM modifiers were tested on hardware Vulkan\n");
    ok = false;
  }
  return ok;
}

struct shm_test_buffer {
  struct wlr_buffer base;
  void* data;
  uint32_t format;
  size_t stride;
};

static bool
shm_test_buffer_begin_access(struct wlr_buffer* buffer, uint32_t flags, void** data, uint32_t* format, size_t* stride) {
  struct shm_test_buffer* buf = wl_container_of(buffer, buf, base);
  *data = buf->data;
  *format = buf->format;
  *stride = buf->stride;
  return true;
}

static void shm_test_buffer_end_access(struct wlr_buffer* buffer) {}

static const struct wlr_buffer_impl shm_test_buffer_impl = {
    .destroy = wlr_buffer_finish,
    .begin_data_ptr_access = shm_test_buffer_begin_access,
    .end_data_ptr_access = shm_test_buffer_end_access,
};

static bool verify_shm_pixels(struct wlr_texture* tex, const uint32_t* expected, int w, int h, uint32_t* readback) {
  const uint32_t stride = (uint32_t)w * 4U;
  memset(readback, 0, (size_t)stride * (size_t)h);
  if (!check(
          wlr_texture_read_pixels(
              tex,
              &(struct wlr_texture_read_pixels_options){
                  .data = readback,
                  .format = DRM_FORMAT_ABGR8888,
                  .stride = stride,
                  .src_box = {.width = w, .height = h},
              }
          ),
          "wlr_texture_read_pixels succeeds"
      )) {
    return false;
  }
  if (memcmp(readback, expected, (size_t)stride * (size_t)h) != 0) {
    size_t n = (size_t)w * (size_t)h;
    size_t mismatch = 0;
    for (size_t i = 0; i < n; i++) {
      if (readback[i] != expected[i]) {
        mismatch = i;
        break;
      }
    }
    fprintf(
        stderr, "FAIL: SHM pixel mismatch at (%zu, %zu) (got 0x%08X, expected 0x%08X)\n", mismatch % (size_t)w,
        mismatch / (size_t)w, readback[mismatch], expected[mismatch]
    );
    return false;
  }
  return true;
}

static bool test_shm_hybrid_dcc_demotion(struct fixture* fixture) {
  const int w = 512;
  const int h = 512;
  const uint32_t stride = (uint32_t)w * 4U;
  const size_t n_pixels = (size_t)w * (size_t)h;
  uint32_t* pixels = malloc(n_pixels * sizeof(uint32_t));
  uint32_t* readback = malloc(n_pixels * sizeof(uint32_t));
  if (!check(pixels != NULL && readback != NULL, "allocate 512x512 SHM test buffers")) {
    free(pixels);
    free(readback);
    return false;
  }

  for (size_t i = 0; i < n_pixels; i++) {
    pixels[i] = 0xFF102030U;
  }

  struct wlr_texture* wlr_tex = wlr_texture_from_pixels(fixture->renderer, DRM_FORMAT_ABGR8888, stride, w, h, pixels);
  if (!check(wlr_tex != NULL, "create 512x512 SHM texture")) {
    free(pixels);
    free(readback);
    return false;
  }

  struct fx_texture* fx_tex = fx_get_texture(wlr_tex);
  struct fx_renderer* fx_r = fx_tex->fx_renderer;
  bool ok = check(fx_tex->owns_image, "SHM texture owns its Vulkan image")
      && check(!fx_tex->image.has_host_transfer,
               "initial 512x512 SHM texture uses DCC path (has_host_transfer == false)")
      && verify_shm_pixels(wlr_tex, pixels, w, h, readback);

  struct shm_test_buffer buf = {.data = pixels, .format = DRM_FORMAT_ABGR8888, .stride = stride};
  wlr_buffer_init(&buf.base, &shm_test_buffer_impl, w, h);

  // 3 small partial updates (< 50% area) must NOT demote.
  for (int iter = 0; ok && iter < 3; iter++) {
    uint32_t color = 0xFF405000U + (uint32_t)iter;
    int px = iter * 64;
    for (int y = 0; y < 64; y++) {
      for (int x = 0; x < 64; x++) {
        pixels[(size_t)y * (size_t)w + (size_t)(px + x)] = color;
      }
    }
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, px, 0, 64, 64);
    ok = check(wlr_texture_update_from_buffer(wlr_tex, &buf.base, &damage), "partial SHM update succeeds")
        && check(!fx_tex->image.has_host_transfer, "partial SHM update does not demote")
        && verify_shm_pixels(wlr_tex, pixels, w, h, readback);
    pixman_region32_fini(&damage);
  }

  // 2 full-frame updates demote when vk->has_host_image_copy is true, else stay false.
  for (int iter = 0; ok && iter < 2; iter++) {
    uint32_t color = iter == 0 ? 0xFF708090U : 0xFFA0B0C0U;
    for (size_t i = 0; i < n_pixels; i++) {
      pixels[i] = color;
    }
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, 0, 0, w, h);
    ok = check(wlr_texture_update_from_buffer(wlr_tex, &buf.base, &damage), "full-frame SHM update succeeds");
    pixman_region32_fini(&damage);
    if (ok && iter == 0) {
      ok = check(!fx_tex->image.has_host_transfer, "first full-frame update does not yet demote");
    }
    if (ok && iter == 1) {
      ok = check(
          fx_tex->image.has_host_transfer == fx_r->vk->has_host_image_copy,
          "second full-frame update demotes iff vk->has_host_image_copy"
      );
    }
    if (ok) {
      ok = verify_shm_pixels(wlr_tex, pixels, w, h, readback);
    }
  }

  // 3rd full-frame update on the demoted (or non-demoted 1.3) image.
  if (ok) {
    for (size_t i = 0; i < n_pixels; i++) {
      pixels[i] = 0xFFD0E0F0U;
    }
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, 0, 0, w, h);
    ok = check(wlr_texture_update_from_buffer(wlr_tex, &buf.base, &damage), "third full-frame SHM update succeeds")
        && check(
             fx_tex->image.has_host_transfer == fx_r->vk->has_host_image_copy,
             "third full-frame update preserves has_host_transfer state"
        )
        && verify_shm_pixels(wlr_tex, pixels, w, h, readback);
    pixman_region32_fini(&damage);
  }

  wlr_buffer_drop(&buf.base);
  wlr_texture_destroy(wlr_tex);
  free(pixels);
  free(readback);
  return ok;
}

int main(int argc, char* argv[]) {
  if (argc != 2) {
    fprintf(stderr, "usage: %s CASE\n", argv[0]);
    return EXIT_FAILURE;
  }

  struct fixture fixture;
  if (!fixture_init(&fixture)) {
    fprintf(stderr, "SKIP: no FP16-capable DRM render node\n");
    fixture_finish(&fixture);
    return 77;
  }

  bool ok;
  if (strcmp(argv[1], "linear-target") == 0) {
    ok = test_linear_target(&fixture);
  } else if (strcmp(argv[1], "linear-xrgb-target") == 0) {
    ok = test_linear_xrgb_target(&fixture);
  } else if (strcmp(argv[1], "linear-shm-capture") == 0) {
    ok = test_linear_shm_capture(&fixture);
  } else if (strcmp(argv[1], "full-format-avoids-readback") == 0) {
    ok = test_full_format_avoids_readback(&fixture);
  } else if (strcmp(argv[1], "modifier-foreign-release") == 0) {
    ok = test_modifier_foreign_release(&fixture);
  } else if (strcmp(argv[1], "shm-hybrid-dcc-demotion") == 0) {
    ok = test_shm_hybrid_dcc_demotion(&fixture);
  } else {
    fprintf(stderr, "unknown case: %s\n", argv[1]);
    ok = false;
  }

  fixture_finish(&fixture);
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
