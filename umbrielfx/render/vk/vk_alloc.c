#include "render/vk/vk_alloc.h"

#include "render/vk/vk_device.h"

#include <stdlib.h>
#include <string.h>
#include <wlr/util/log.h>

static bool align_up_checked(VkDeviceSize val, VkDeviceSize align, VkDeviceSize* out) {
  if (align <= 1) {
    *out = val;
    return true;
  }
  VkDeviceSize rem = val % align;
  if (rem == 0) {
    *out = val;
    return true;
  }
  VkDeviceSize pad = align - rem;
  if (pad > UINT64_MAX - val) {
    return false;
  }
  *out = val + pad;
  return true;
}

static bool slab_reserve_free(struct fx_vk_alloc_slab* slab, size_t needed) {
  if (needed <= slab->free_cap) {
    return true;
  }
  size_t new_cap = slab->free_cap == 0 ? 16 : slab->free_cap * 2;
  if (new_cap < needed) {
    new_cap = needed;
  }
  struct fx_vk_alloc_range* ranges = realloc(slab->free_list, new_cap * sizeof(*ranges));
  if (!ranges) {
    return false;
  }
  slab->free_list = ranges;
  slab->free_cap = new_cap;
  return true;
}

static bool
slab_try_alloc(struct fx_vk_alloc_slab* slab, VkDeviceSize size, VkDeviceSize align, VkDeviceSize* out_offset) {
  if (slab->memory == VK_NULL_HANDLE) {
    return false;
  }
  for (size_t i = 0; i < slab->free_count; i++) {
    struct fx_vk_alloc_range range = slab->free_list[i];
    VkDeviceSize aligned = 0;
    if (!align_up_checked(range.offset, align, &aligned)) {
      continue;
    }
    VkDeviceSize pad = aligned - range.offset;
    if (range.size < pad || range.size - pad < size) {
      continue;
    }
    VkDeviceSize tail = range.size - pad - size;
    if (pad == 0 && tail == 0) {
      memmove(&slab->free_list[i], &slab->free_list[i + 1], (slab->free_count - i - 1) * sizeof(*slab->free_list));
      slab->free_count--;
    } else if (pad == 0) {
      slab->free_list[i].offset = aligned + size;
      slab->free_list[i].size = tail;
    } else if (tail == 0) {
      slab->free_list[i].size = pad;
    } else {
      if (!slab_reserve_free(slab, slab->free_count + 1)) {
        return false;
      }
      memmove(&slab->free_list[i + 2], &slab->free_list[i + 1], (slab->free_count - i - 1) * sizeof(*slab->free_list));
      slab->free_list[i].size = pad;
      slab->free_list[i + 1].offset = aligned + size;
      slab->free_list[i + 1].size = tail;
      slab->free_count++;
    }
    *out_offset = aligned;
    return true;
  }
  return false;
}

static void slab_return_range(struct fx_vk_alloc_slab* slab, VkDeviceSize offset, VkDeviceSize size) {
  if (size == 0) {
    return;
  }
  size_t pos = 0;
  while (pos < slab->free_count && slab->free_list[pos].offset < offset) {
    pos++;
  }

  bool merge_prev = (pos > 0 && slab->free_list[pos - 1].offset + slab->free_list[pos - 1].size == offset);
  bool merge_next = (pos < slab->free_count && offset + size == slab->free_list[pos].offset);

  if (merge_prev && merge_next) {
    slab->free_list[pos - 1].size += size + slab->free_list[pos].size;
    memmove(&slab->free_list[pos], &slab->free_list[pos + 1], (slab->free_count - pos - 1) * sizeof(*slab->free_list));
    slab->free_count--;
  } else if (merge_prev) {
    slab->free_list[pos - 1].size += size;
  } else if (merge_next) {
    slab->free_list[pos].offset = offset;
    slab->free_list[pos].size += size;
  } else {
    if (!slab_reserve_free(slab, slab->free_count + 1)) {
      wlr_log(
          WLR_ERROR, "fx_vk_alloc_free: OOM tracking freed range (%llu bytes at %llu)", (unsigned long long)size,
          (unsigned long long)offset
      );
      return;
    }
    memmove(&slab->free_list[pos + 1], &slab->free_list[pos], (slab->free_count - pos) * sizeof(*slab->free_list));
    slab->free_list[pos].offset = offset;
    slab->free_list[pos].size = size;
    slab->free_count++;
  }
}

static bool allocator_create_slab(struct fx_vk_device* vk, uint32_t mem_type, uint32_t* out_index) {
  struct fx_vk_allocator* a = &vk->allocator;
  uint32_t idx = UINT32_MAX;
  for (size_t i = 0; i < a->slab_count; i++) {
    if (a->slabs[i].memory == VK_NULL_HANDLE) {
      idx = (uint32_t)i;
      break;
    }
  }
  if (idx == UINT32_MAX) {
    if (a->slab_count == a->slab_cap) {
      size_t new_cap = a->slab_cap == 0 ? 4 : a->slab_cap * 2;
      struct fx_vk_alloc_slab* slabs = realloc(a->slabs, new_cap * sizeof(*slabs));
      if (!slabs) {
        return false;
      }
      a->slabs = slabs;
      a->slab_cap = new_cap;
    }
    idx = (uint32_t)a->slab_count;
  }

  VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = FX_VK_ALLOC_SLAB_SIZE,
      .memoryTypeIndex = mem_type,
  };
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkResult res = vkAllocateMemory(vk->dev, &alloc_info, NULL, &memory);
  if (res != VK_SUCCESS) {
    wlr_log(
        WLR_ERROR, "fx_vk_alloc: failed to allocate %u-byte slab (type %u): %d", FX_VK_ALLOC_SLAB_SIZE, mem_type, res
    );
    return false;
  }

  struct fx_vk_alloc_slab* slab = &a->slabs[idx];
  memset(slab, 0, sizeof(*slab));
  if (!slab_reserve_free(slab, 1)) {
    vkFreeMemory(vk->dev, memory, NULL);
    return false;
  }
  slab->memory = memory;
  slab->size = FX_VK_ALLOC_SLAB_SIZE;
  slab->memory_type_index = mem_type;
  slab->free_list[0].offset = 0;
  slab->free_list[0].size = FX_VK_ALLOC_SLAB_SIZE;
  slab->free_count = 1;

  if (idx == a->slab_count) {
    a->slab_count++;
  }
  *out_index = idx;
  return true;
}

static bool alloc_dedicated(
    struct fx_vk_device* vk, VkImage image, VkDeviceSize size, uint32_t mem_type, struct fx_vk_allocation* out
) {
  VkMemoryDedicatedAllocateInfo ded_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = image,
  };
  VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &ded_info,
      .allocationSize = size,
      .memoryTypeIndex = mem_type,
  };
  VkDeviceMemory memory = VK_NULL_HANDLE;
  if (vkAllocateMemory(vk->dev, &alloc_info, NULL, &memory) != VK_SUCCESS) {
    return false;
  }
  if (vkBindImageMemory(vk->dev, image, memory, 0) != VK_SUCCESS) {
    vkFreeMemory(vk->dev, memory, NULL);
    return false;
  }
  out->memory = memory;
  out->offset = 0;
  out->size = size;
  out->slab_index = UINT32_MAX;
  out->dedicated = true;
  return true;
}

void fx_vk_allocator_init(struct fx_vk_allocator* alloc) { memset(alloc, 0, sizeof(*alloc)); }

void fx_vk_allocator_destroy(struct fx_vk_device* vk) {
  if (!vk) {
    return;
  }
  struct fx_vk_allocator* a = &vk->allocator;
  for (size_t i = 0; i < a->slab_count; i++) {
    if (a->slabs[i].memory != VK_NULL_HANDLE && vk->dev != VK_NULL_HANDLE) {
      vkFreeMemory(vk->dev, a->slabs[i].memory, NULL);
    }
    free(a->slabs[i].free_list);
  }
  free(a->slabs);
  memset(a, 0, sizeof(*a));
}

bool fx_vk_alloc_image_memory(struct fx_vk_device* vk, VkImage image, struct fx_vk_allocation* out) {
  memset(out, 0, sizeof(*out));
  if (!vk || vk->dev == VK_NULL_HANDLE || image == VK_NULL_HANDLE) {
    return false;
  }

  VkImageMemoryRequirementsInfo2 image_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
      .image = image,
  };
  VkMemoryDedicatedRequirements dedicated = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
  };
  VkMemoryRequirements2 requirements = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
      .pNext = &dedicated,
  };
  vkGetImageMemoryRequirements2(vk->dev, &image_info, &requirements);
  VkMemoryRequirements req = requirements.memoryRequirements;
  uint32_t mem_type = fx_vk_find_memory_type(vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (mem_type == UINT32_MAX) {
    mem_type = fx_vk_find_memory_type(vk, req.memoryTypeBits, 0);
  }
  if (mem_type == UINT32_MAX) {
    return false;
  }

  if (dedicated.requiresDedicatedAllocation || req.size > FX_VK_ALLOC_DEDICATED_THRESHOLD) {
    return alloc_dedicated(vk, image, req.size, mem_type, out);
  }

  VkDeviceSize align = req.alignment > 0 ? req.alignment : 1;
  if (vk->buffer_image_granularity > align) {
    align = vk->buffer_image_granularity;
  }

  struct fx_vk_allocator* a = &vk->allocator;
  VkDeviceSize offset = 0;
  uint32_t slab_index = UINT32_MAX;
  for (size_t i = 0; i < a->slab_count; i++) {
    struct fx_vk_alloc_slab* slab = &a->slabs[i];
    if (slab->memory == VK_NULL_HANDLE || slab->memory_type_index != mem_type) {
      continue;
    }
    if (slab_try_alloc(slab, req.size, align, &offset)) {
      slab_index = (uint32_t)i;
      break;
    }
  }

  if (slab_index == UINT32_MAX) {
    if (!allocator_create_slab(vk, mem_type, &slab_index)
        || !slab_try_alloc(&a->slabs[slab_index], req.size, align, &offset)) {
      return alloc_dedicated(vk, image, req.size, mem_type, out);
    }
  }

  struct fx_vk_alloc_slab* slab = &a->slabs[slab_index];
  if (vkBindImageMemory(vk->dev, image, slab->memory, offset) != VK_SUCCESS) {
    slab_return_range(slab, offset, req.size);
    return false;
  }

  out->memory = slab->memory;
  out->offset = offset;
  out->size = req.size;
  out->slab_index = slab_index;
  out->dedicated = false;
  return true;
}

void fx_vk_alloc_free(struct fx_vk_device* vk, struct fx_vk_allocation* alloc) {
  if (!vk || vk->dev == VK_NULL_HANDLE || !alloc || alloc->memory == VK_NULL_HANDLE) {
    return;
  }

  if (alloc->dedicated) {
    vkFreeMemory(vk->dev, alloc->memory, NULL);
    memset(alloc, 0, sizeof(*alloc));
    return;
  }

  struct fx_vk_allocator* a = &vk->allocator;
  if (alloc->slab_index >= a->slab_count) {
    wlr_log(WLR_ERROR, "fx_vk_alloc_free: invalid slab index %u", alloc->slab_index);
    memset(alloc, 0, sizeof(*alloc));
    return;
  }

  struct fx_vk_alloc_slab* slab = &a->slabs[alloc->slab_index];
  if (slab->memory != alloc->memory) {
    wlr_log(WLR_ERROR, "fx_vk_alloc_free: slab %u memory mismatch", alloc->slab_index);
    memset(alloc, 0, sizeof(*alloc));
    return;
  }

  slab_return_range(slab, alloc->offset, alloc->size);

  if (slab->free_count == 1 && slab->free_list[0].offset == 0 && slab->free_list[0].size == slab->size) {
    size_t same_type_count = 0;
    for (size_t i = 0; i < a->slab_count; i++) {
      if (a->slabs[i].memory != VK_NULL_HANDLE && a->slabs[i].memory_type_index == slab->memory_type_index) {
        same_type_count++;
      }
    }
    if (same_type_count > 1) {
      vkFreeMemory(vk->dev, slab->memory, NULL);
      free(slab->free_list);
      memset(slab, 0, sizeof(*slab));
    }
  }

  memset(alloc, 0, sizeof(*alloc));
}
