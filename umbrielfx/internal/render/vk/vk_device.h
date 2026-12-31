#ifndef UMBRIELFX_VK_DEVICE_H
#define UMBRIELFX_VK_DEVICE_H

#include "render/vk/vk_alloc.h"
#include "render/vk/vk_caps.h"

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include <wlr/render/drm_format_set.h>

#define FX_VK_MAX_SAMPLERS 6
#define FX_VK_FRAMEBUFFER_USAGE (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT \
    | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
#define FX_VK_MAX_FRAMES_IN_FLIGHT 3
#define FX_VK_ASYNC_ONESHOT_SLOTS 4
#define FX_VK_STAGING_POOL_MAX_BUFFERS 4
#define FX_VK_STAGING_POOL_MAX_BYTES (96u * 1024u * 1024u)
#define FX_VK_STAGING_POOL_MAX_SINGLE (64u * 1024u * 1024u)
#define FX_VK_STAGING_BUFFER_MIN_SIZE (16u * 1024u * 1024u)
#define FX_VK_READBACK_MAX_SIZE (64u * 1024u * 1024u)

struct fx_vk_async_oneshot {
  VkCommandBuffer cmd;
  uint64_t timeline_val;
};

struct fx_vk_staging_slot {
  VkBuffer buf;
  VkDeviceMemory mem;
  void* mapped;
  size_t size;
  size_t offset;
  uint64_t retire_timeline;
  bool in_use;
};

struct fx_vk_format {
  uint32_t drm_format;
  VkFormat vk_format;
  bool has_alpha;
  uint32_t bytes_per_pixel;
  // For formats without alpha (XRGB/XBGR), component swizzle forces alpha to 1.0
  bool force_opaque;
};

struct fx_vk_device {
  VkInstance instance;
  VkPhysicalDevice phdev;
  VkDevice dev;
  uint32_t queue_family;
  VkQueue queue;
  VkCommandPool cmd_pool;
  VkCommandBuffer oneshot_cmd;
  VkFence oneshot_fence;
  bool oneshot_in_use;
  struct fx_vk_async_oneshot async_oneshots[FX_VK_ASYNC_ONESHOT_SLOTS];
  uint32_t async_oneshot_next;

  struct fx_vk_staging_slot staging_pool[FX_VK_STAGING_POOL_MAX_BUFFERS];
  uint32_t staging_pool_count;
  size_t staging_pool_bytes;

  VkBuffer readback_buf;
  VkDeviceMemory readback_mem;
  void* readback_mapped;
  size_t readback_size;
  bool readback_in_use;

  VkSemaphore timeline_sem;
  uint64_t timeline_value;

  VkDescriptorPool desc_pool;
  VkDescriptorSetLayout desc_layout;
  VkPipelineLayout pipe_layout;
  VkDescriptorSetLayout quad_inst_desc_layout;
  VkPipelineLayout quad_inst_pipe_layout;
  VkDescriptorSetLayout blur_comp_desc_layout;
  VkPipelineLayout blur_comp_pipe_layout;
  VkPipelineCache pipeline_cache;
  char* pipeline_cache_path;
  size_t pipeline_cache_initial_size;

  VkSampler sampler_linear;
  VkSampler sampler_nearest;

  void* shaderc_compiler;
  void* shaderc_opts;

  VkPhysicalDeviceMemoryProperties mem_props;
  VkDeviceSize buffer_image_granularity;
  VkDeviceSize min_ubo_align;
  VkDeviceSize min_ssbo_align;
  struct fx_vk_allocator allocator;
  float timestamp_period;
  uint32_t timestamp_valid_bits;
  char device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
  VkCommandBuffer active_cmd;
  struct wl_list* layout_updates;

  struct fx_vk_caps caps;

  int drm_fd;
  bool has_drm_modifiers;
  bool has_eds3;
  bool has_external_memory_dma_buf;
  bool has_external_semaphore_fd;
  bool has_host_image_copy;
  bool has_host_query_reset;
  bool has_physical_device_drm;
  bool has_push_descriptor;
  bool has_queue_family_foreign;
  bool has_storage_image_write_without_format;
  bool is_software;

  struct {
    PFN_vkGetMemoryFdPropertiesKHR get_memory_fd_properties;
    PFN_vkImportSemaphoreFdKHR import_semaphore_fd;
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT get_image_drm_format_modifier_properties;
    PFN_vkCmdPushDescriptorSetKHR cmd_push_descriptor_set;
#ifdef VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME
    PFN_vkCmdSetColorBlendEnableEXT cmd_set_color_blend_enable;
    PFN_vkCmdSetColorBlendEquationEXT cmd_set_color_blend_equation;
    PFN_vkCmdSetColorWriteMaskEXT cmd_set_color_write_mask;
#endif
#ifdef VK_VERSION_1_4
    PFN_vkCopyMemoryToImage copy_memory_to_image;
    PFN_vkCopyImageToMemory copy_image_to_memory;
    PFN_vkTransitionImageLayout transition_image_layout;
#endif
  } procs;

  struct wlr_drm_format_set shm_formats;
  struct wlr_drm_format_set data_ptr_render_formats;
  struct wlr_drm_format_set readback_formats;
  struct wlr_drm_format_set output_formats;
  struct wlr_drm_format_set dmabuf_texture_formats;
  struct wlr_drm_format_set dmabuf_render_formats;
};

struct fx_vk_device* fx_vk_device_create(int drm_fd, bool force_software);
void fx_vk_device_destroy(struct fx_vk_device* vk);

const struct fx_vk_format* fx_vk_format_from_drm(uint32_t drm_format);
bool fx_vk_format_supports_storage(const struct fx_vk_device* vk, VkFormat format);
uint32_t fx_vk_find_memory_type(const struct fx_vk_device* vk, uint32_t type_filter, VkMemoryPropertyFlags properties);

bool fx_vk_create_buffer(
    struct fx_vk_device* vk, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
    VkBuffer* out_buf, VkDeviceMemory* out_mem, void** out_mapped
);
bool fx_vk_ensure_parent_dirs(const char* path);

VkCommandBuffer fx_vk_begin_oneshot(struct fx_vk_device* vk);
bool fx_vk_end_oneshot(struct fx_vk_device* vk, VkCommandBuffer cmd);
VkCommandBuffer fx_vk_begin_oneshot_async(struct fx_vk_device* vk, uint32_t* out_slot);
VkResult
fx_vk_end_oneshot_async(struct fx_vk_device* vk, VkCommandBuffer cmd, uint32_t slot_idx, uint64_t* out_timeline);
VkResult fx_vk_wait_timeline(struct fx_vk_device* vk, uint64_t value);

void fx_vk_cmd_transition_image(
    VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
    VkAccessFlags2 dst_access, VkImageAspectFlags aspect
);

void fx_vk_cmd_transition_image_queue(
    VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
    VkAccessFlags2 dst_access, uint32_t src_queue_family, uint32_t dst_queue_family, VkImageAspectFlags aspect
);

static inline uint32_t fx_vk_foreign_queue_family(const struct fx_vk_device* vk) {
  return vk->has_queue_family_foreign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
}

#endif
