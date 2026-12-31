#ifndef UMBRIELFX_VK_ALLOC_H
#define UMBRIELFX_VK_ALLOC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#define FX_VK_ALLOC_SLAB_SIZE (32u * 1024u * 1024u)
#define FX_VK_ALLOC_DEDICATED_THRESHOLD (FX_VK_ALLOC_SLAB_SIZE / 2u)

struct fx_vk_device;

struct fx_vk_alloc_range {
  VkDeviceSize offset;
  VkDeviceSize size;
};

struct fx_vk_alloc_slab {
  VkDeviceMemory memory;
  VkDeviceSize size;
  uint32_t memory_type_index;
  struct fx_vk_alloc_range* free_list;
  size_t free_count;
  size_t free_cap;
};

struct fx_vk_allocator {
  struct fx_vk_alloc_slab* slabs;
  size_t slab_count;
  size_t slab_cap;
};

struct fx_vk_allocation {
  VkDeviceMemory memory;
  VkDeviceSize offset;
  VkDeviceSize size;
  uint32_t slab_index;
  bool dedicated;
};

void fx_vk_allocator_init(struct fx_vk_allocator* alloc);
void fx_vk_allocator_destroy(struct fx_vk_device* vk);

bool fx_vk_alloc_image_memory(struct fx_vk_device* vk, VkImage image, struct fx_vk_allocation* out);
void fx_vk_alloc_free(struct fx_vk_device* vk, struct fx_vk_allocation* alloc);

#endif
