#ifndef UMBRIELFX_VK_IMAGE_H
#define UMBRIELFX_VK_IMAGE_H

#include "render/vk/vk_device.h"

#include <pixman.h>
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include <wayland-util.h>
#include <wlr/render/dmabuf.h>

struct wlr_buffer;

struct fx_vk_image {
  struct fx_vk_device* vk;
  struct wlr_buffer* backing_buffer;
  VkImage image;
  struct fx_vk_allocation alloc;
  VkDeviceMemory mem;
  VkDeviceMemory plane_mems[4];
  VkImageView view;
  VkImageView sample_view;
  VkFormat format;
  VkFormatFeatureFlags external_format_features;
  uint32_t drm_format;
  int width;
  int height;
  int depth; // 1 for 2D, >1 for 3D LUT
  VkImageLayout layout;
  VkPipelineStageFlags2 last_stage;
  VkAccessFlags2 last_access;
  bool owned;
  bool is_external;
  bool foreign_owned;
  bool has_alpha;
  bool has_host_transfer;
  bool has_storage;
  uint64_t last_read_timeline;
  uint64_t last_write_timeline;
  struct wl_list* layout_updates;
  struct wl_list layout_link;
  VkImageLayout saved_layout;
  VkPipelineStageFlags2 saved_stage;
  VkAccessFlags2 saved_access;
  bool saved_foreign_owned;
};

bool fx_vk_format_has_depth(VkFormat format);

bool fx_vk_image_create_2d(
    struct fx_vk_device* vk, int width, int height, uint32_t drm_format, VkImageUsageFlags usage,
    struct fx_vk_image* out
);

bool fx_vk_image_create_stencil(struct fx_vk_device* vk, int width, int height, struct fx_vk_image* out);

bool fx_vk_image_create_lut_3d(struct fx_vk_device* vk, uint32_t dim, const float* rgb_data, struct fx_vk_image* out);

bool fx_vk_image_create_lut_1d(struct fx_vk_device* vk, uint32_t len, const float* rgb_data, struct fx_vk_image* out);

bool fx_vk_image_import_dmabuf(
    struct fx_vk_device* vk, const struct wlr_dmabuf_attributes* attribs, VkImageUsageFlags usage,
    struct fx_vk_image* out
);

bool fx_vk_image_upload_shm(
    struct fx_vk_image* img, const void* data, uint32_t stride, int dst_x, int dst_y, int width, int height
);

bool fx_vk_image_upload_shm_regions(
    struct fx_vk_device* vk, struct fx_vk_image* img, const void* src, uint32_t src_stride, uint32_t bpp,
    const pixman_box32_t* rects, int rects_len
);

bool fx_vk_image_readback(
    struct fx_vk_image* img, void* dst, uint32_t dst_stride, int src_x, int src_y, int width, int height
);

void fx_vk_image_finish_layout_updates(struct wl_list* updates, bool submitted);

void fx_vk_image_forget_layout_update(struct fx_vk_image* img);

void fx_vk_image_destroy(struct fx_vk_image* img);

void fx_vk_image_transition(
    struct fx_vk_image* img, VkCommandBuffer cmd, VkImageLayout new_layout, VkPipelineStageFlags2 src_stage,
    VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access
);

void fx_vk_image_release_foreign(struct fx_vk_image* img, VkCommandBuffer cmd);

#endif
