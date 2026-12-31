#include "render/vk/vk_image.h"

#include <assert.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/util/log.h>

static bool create_color_views(
    struct fx_vk_image* image, const struct fx_vk_format* format, VkImageUsageFlags usage
) {
  const VkImageUsageFlags attachment_usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
  const bool needs_attachment_view = (usage & attachment_usage) != 0;
  const bool needs_sampling_view = (usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
  if (!needs_attachment_view && !needs_sampling_view) {
    return true;
  }

  VkImageViewCreateInfo view_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = image->image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = format->vk_format,
      .subresourceRange = {
          .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
          .levelCount = 1,
          .layerCount = 1,
      },
  };
  const bool opaque_sampling = format->force_opaque && needs_sampling_view;
  if (opaque_sampling && !needs_attachment_view) {
    view_info.components.a = VK_COMPONENT_SWIZZLE_ONE;
  }
  VkDevice device = image->vk->dev;
  if (vkCreateImageView(device, &view_info, NULL, &image->view) != VK_SUCCESS) {
    return false;
  }
  if (opaque_sampling && needs_attachment_view) {
    const VkImageViewUsageCreateInfo usage_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
    };
    view_info.pNext = &usage_info;
    view_info.components.a = VK_COMPONENT_SWIZZLE_ONE;
    return vkCreateImageView(device, &view_info, NULL, &image->sample_view) == VK_SUCCESS;
  }
  return true;
}

bool fx_vk_image_create_2d(
    struct fx_vk_device* vk, int width, int height, uint32_t drm_format, VkImageUsageFlags usage,
    struct fx_vk_image* out
) {
  memset(out, 0, sizeof(*out));
  const struct fx_vk_format* fmt = fx_vk_format_from_drm(drm_format);
  if (!fmt || width <= 0 || height <= 0) {
    return false;
  }

  bool host_transfer = false;
#ifdef VK_VERSION_1_4
  if (vk->has_host_image_copy
      && (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT)) == 0) {
    VkFormatProperties3 fmt_props3 = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3,
    };
    VkFormatProperties2 fmt_props2 = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
        .pNext = &fmt_props3,
    };
    vkGetPhysicalDeviceFormatProperties2(vk->phdev, fmt->vk_format, &fmt_props2);
    if ((fmt_props3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT) != 0) {
      usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
      host_transfer = true;
    }
  }
#endif

  VkImageCreateInfo img_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = fmt->vk_format,
      .extent = {(uint32_t)width, (uint32_t)height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = usage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  out->vk = vk;
  if (vkCreateImage(vk->dev, &img_info, NULL, &out->image) != VK_SUCCESS) {
    return false;
  }

  if (!fx_vk_alloc_image_memory(vk, out->image, &out->alloc)) {
    fx_vk_image_destroy(out);
    return false;
  }

  if (!create_color_views(out, fmt, usage)) {
    fx_vk_image_destroy(out);
    return false;
  }

  out->format = fmt->vk_format;
  out->drm_format = drm_format;
  out->width = width;
  out->height = height;
  out->depth = 1;
  out->layout = VK_IMAGE_LAYOUT_UNDEFINED;
  out->owned = true;
  out->has_alpha = fmt->has_alpha;
  out->has_host_transfer = host_transfer;
  out->has_storage = (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
  return true;
}

bool fx_vk_format_has_depth(VkFormat format) {
  return format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

static VkFormat pick_stencil_format(struct fx_vk_device* vk) {
  static const VkFormat candidates[] = {
      VK_FORMAT_S8_UINT,
      VK_FORMAT_D24_UNORM_S8_UINT,
      VK_FORMAT_D32_SFLOAT_S8_UINT,
  };
  for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
    VkFormatProperties props;
    vkGetPhysicalDeviceFormatProperties(vk->phdev, candidates[i], &props);
    if ((props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0) {
      return candidates[i];
    }
  }
  return VK_FORMAT_UNDEFINED;
}

bool fx_vk_image_create_stencil(struct fx_vk_device* vk, int width, int height, struct fx_vk_image* out) {
  memset(out, 0, sizeof(*out));
  if (width <= 0 || height <= 0) {
    return false;
  }
  VkFormat fmt = pick_stencil_format(vk);
  if (fmt == VK_FORMAT_UNDEFINED) {
    return false;
  }
  VkImageCreateInfo img_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = fmt,
      .extent = {(uint32_t)width, (uint32_t)height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  out->vk = vk;
  if (vkCreateImage(vk->dev, &img_info, NULL, &out->image) != VK_SUCCESS) {
    return false;
  }

  if (!fx_vk_alloc_image_memory(vk, out->image, &out->alloc)) {
    fx_vk_image_destroy(out);
    return false;
  }

  VkImageAspectFlags aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
  if (fx_vk_format_has_depth(fmt)) {
    aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
  }
  VkImageViewCreateInfo view_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = out->image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = fmt,
      .subresourceRange = {
          .aspectMask = aspect,
          .baseMipLevel = 0,
          .levelCount = 1,
          .baseArrayLayer = 0,
          .layerCount = 1,
      },
  };
  if (vkCreateImageView(vk->dev, &view_info, NULL, &out->view) != VK_SUCCESS) {
    fx_vk_image_destroy(out);
    return false;
  }

  out->format = fmt;
  out->width = width;
  out->height = height;
  out->depth = 1;
  out->layout = VK_IMAGE_LAYOUT_UNDEFINED;
  out->owned = true;
  return true;
}

bool fx_vk_image_import_dmabuf(
    struct fx_vk_device* vk, const struct wlr_dmabuf_attributes* attribs, VkImageUsageFlags usage,
    struct fx_vk_image* out
) {
  memset(out, 0, sizeof(*out));
  const struct fx_vk_format* fmt = fx_vk_format_from_drm(attribs->format);
  if (!fmt || attribs->n_planes < 1 || attribs->n_planes > 4 || attribs->width <= 0 || attribs->height <= 0) {
    return false;
  }
  if (!vk->has_external_memory_dma_buf || !vk->procs.get_memory_fd_properties) {
    return false;
  }

  VkFormatFeatureFlags format_features = 0;
  bool use_modifier = vk->has_drm_modifiers && attribs->modifier != DRM_FORMAT_MOD_INVALID;
  if (use_modifier) {
    VkDrmFormatModifierPropertiesListEXT mod_list = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
    };
    VkFormatProperties2 fmt_props2 = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
        .pNext = &mod_list,
    };
    vkGetPhysicalDeviceFormatProperties2(vk->phdev, fmt->vk_format, &fmt_props2);
    if (mod_list.drmFormatModifierCount == 0) {
      return false;
    }
    VkDrmFormatModifierPropertiesEXT* mods = calloc(mod_list.drmFormatModifierCount, sizeof(*mods));
    if (!mods) {
      return false;
    }
    mod_list.pDrmFormatModifierProperties = mods;
    vkGetPhysicalDeviceFormatProperties2(vk->phdev, fmt->vk_format, &fmt_props2);

    bool mod_matched = false;
    for (uint32_t m = 0; m < mod_list.drmFormatModifierCount; m++) {
      if (mods[m].drmFormatModifier == attribs->modifier) {
        mod_matched = (mods[m].drmFormatModifierPlaneCount == (uint32_t)attribs->n_planes);
        format_features = mods[m].drmFormatModifierTilingFeatures;
        break;
      }
    }
    free(mods);
    if (!mod_matched) {
      return false;
    }
  } else {
    if (attribs->n_planes != 1) {
      return false;
    }
    VkFormatProperties props;
    vkGetPhysicalDeviceFormatProperties(vk->phdev, fmt->vk_format, &props);
    format_features = props.linearTilingFeatures;
  }

  bool disjoint = false;
  if (attribs->n_planes > 1) {
    struct stat st0;
    if (fstat(attribs->fd[0], &st0) != 0) {
      return false;
    }
    for (int i = 1; i < attribs->n_planes; i++) {
      struct stat sti;
      if (fstat(attribs->fd[i], &sti) != 0) {
        return false;
      }
      if (sti.st_dev != st0.st_dev || sti.st_ino != st0.st_ino) {
        disjoint = true;
        break;
      }
    }
  }

  VkSubresourceLayout plane_layouts[4] = {0};
  for (int i = 0; i < attribs->n_planes; i++) {
    plane_layouts[i].offset = attribs->offset[i];
    plane_layouts[i].rowPitch = attribs->stride[i];
  }

  VkImageDrmFormatModifierExplicitCreateInfoEXT mod_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
      .drmFormatModifier = attribs->modifier,
      .drmFormatModifierPlaneCount = (uint32_t)attribs->n_planes,
      .pPlaneLayouts = plane_layouts,
  };
  VkExternalMemoryImageCreateInfo ext_img_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .pNext = use_modifier ? &mod_info : NULL,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
  };
  VkImageCreateInfo img_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .pNext = &ext_img_info,
      .flags = disjoint ? VK_IMAGE_CREATE_DISJOINT_BIT : 0,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = fmt->vk_format,
      .extent = {(uint32_t)attribs->width, (uint32_t)attribs->height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = use_modifier ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR,
      .usage = usage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };

  out->vk = vk;
  if (vkCreateImage(vk->dev, &img_info, NULL, &out->image) != VK_SUCCESS) {
    return false;
  }

  if (!use_modifier) {
    VkImageSubresource subres = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .mipLevel = 0,
        .arrayLayer = 0,
    };
    VkSubresourceLayout layout = {0};
    vkGetImageSubresourceLayout(vk->dev, out->image, &subres, &layout);
    if (layout.rowPitch != attribs->stride[0] || layout.offset != attribs->offset[0]) {
      wlr_log(
          WLR_DEBUG, "Linear DMA-BUF layout mismatch: dmabuf(offset=%u, stride=%u) != vk(offset=%llu, rowPitch=%llu)",
          attribs->offset[0], attribs->stride[0], (unsigned long long)layout.offset, (unsigned long long)layout.rowPitch
      );
      fx_vk_image_destroy(out);
      return false;
    }
  }

  if (disjoint) {
    static const VkImageAspectFlagBits plane_aspects[4] = {
        VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT,
        VK_IMAGE_ASPECT_MEMORY_PLANE_1_BIT_EXT,
        VK_IMAGE_ASPECT_MEMORY_PLANE_2_BIT_EXT,
        VK_IMAGE_ASPECT_MEMORY_PLANE_3_BIT_EXT,
    };
    VkBindImagePlaneMemoryInfo plane_binds[4] = {0};
    VkBindImageMemoryInfo bind_infos[4] = {0};

    for (int i = 0; i < attribs->n_planes; i++) {
      int dup_fd = fcntl(attribs->fd[i], F_DUPFD_CLOEXEC, 0);
      if (dup_fd < 0) {
        fx_vk_image_destroy(out);
        return false;
      }

      VkMemoryFdPropertiesKHR fd_props = {
          .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
      };
      if (vk->procs.get_memory_fd_properties(vk->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dup_fd, &fd_props)
          != VK_SUCCESS) {
        close(dup_fd);
        fx_vk_image_destroy(out);
        return false;
      }

      VkImagePlaneMemoryRequirementsInfo plane_req = {
          .sType = VK_STRUCTURE_TYPE_IMAGE_PLANE_MEMORY_REQUIREMENTS_INFO,
          .planeAspect = plane_aspects[i],
      };
      VkImageMemoryRequirementsInfo2 req_info = {
          .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
          .pNext = &plane_req,
          .image = out->image,
      };
      VkMemoryRequirements2 req2 = {
          .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
      };
      vkGetImageMemoryRequirements2(vk->dev, &req_info, &req2);

      uint32_t mem_type =
          fx_vk_find_memory_type(vk, req2.memoryRequirements.memoryTypeBits & fd_props.memoryTypeBits, 0);
      if (mem_type == UINT32_MAX) {
        close(dup_fd);
        fx_vk_image_destroy(out);
        return false;
      }

      VkImportMemoryFdInfoKHR import_info = {
          .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
          .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
          .fd = dup_fd,
      };
      VkMemoryAllocateInfo alloc_info = {
          .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
          .pNext = &import_info,
          .allocationSize = req2.memoryRequirements.size,
          .memoryTypeIndex = mem_type,
      };
      if (vkAllocateMemory(vk->dev, &alloc_info, NULL, &out->plane_mems[i]) != VK_SUCCESS) {
        close(dup_fd);
        fx_vk_image_destroy(out);
        return false;
      }

      plane_binds[i] = (VkBindImagePlaneMemoryInfo){
          .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_PLANE_MEMORY_INFO,
          .planeAspect = plane_aspects[i],
      };
      bind_infos[i] = (VkBindImageMemoryInfo){
          .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
          .pNext = &plane_binds[i],
          .image = out->image,
          .memory = out->plane_mems[i],
          .memoryOffset = 0,
      };
    }

    if (vkBindImageMemory2(vk->dev, (uint32_t)attribs->n_planes, bind_infos) != VK_SUCCESS) {
      fx_vk_image_destroy(out);
      return false;
    }
  } else {
    int dup_fd = fcntl(attribs->fd[0], F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) {
      fx_vk_image_destroy(out);
      return false;
    }

    VkMemoryFdPropertiesKHR fd_props = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
    };
    if (vk->procs.get_memory_fd_properties(vk->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dup_fd, &fd_props)
        != VK_SUCCESS) {
      close(dup_fd);
      fx_vk_image_destroy(out);
      return false;
    }

    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(vk->dev, out->image, &req);
    uint32_t mem_type = fx_vk_find_memory_type(vk, req.memoryTypeBits & fd_props.memoryTypeBits, 0);
    if (mem_type == UINT32_MAX) {
      close(dup_fd);
      fx_vk_image_destroy(out);
      return false;
    }

    VkMemoryDedicatedAllocateInfo ded_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = out->image,
    };
    VkImportMemoryFdInfoKHR import_info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .pNext = &ded_info,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .fd = dup_fd,
    };
    VkMemoryAllocateInfo alloc_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import_info,
        .allocationSize = req.size,
        .memoryTypeIndex = mem_type,
    };
    if (vkAllocateMemory(vk->dev, &alloc_info, NULL, &out->mem) != VK_SUCCESS) {
      close(dup_fd);
      fx_vk_image_destroy(out);
      return false;
    }
    // Ownership of dup_fd transferred to Vulkan on vkAllocateMemory success.

    if (vkBindImageMemory(vk->dev, out->image, out->mem, 0) != VK_SUCCESS) {
      fx_vk_image_destroy(out);
      return false;
    }
  }

  if (!create_color_views(out, fmt, usage)) {
    fx_vk_image_destroy(out);
    return false;
  }

  out->format = fmt->vk_format;
  out->external_format_features = format_features;
  out->drm_format = attribs->format;
  out->width = attribs->width;
  out->height = attribs->height;
  out->depth = 1;
  out->layout = VK_IMAGE_LAYOUT_GENERAL;
  out->owned = false;
  out->is_external = true;
  out->foreign_owned = true;
  out->has_alpha = fmt->has_alpha;
  out->has_storage = (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
  return true;
}

struct fx_vk_staging {
  VkBuffer buf;
  VkDeviceMemory mem;
  void* mapped;
  VkDeviceSize offset;
  VkDeviceSize size;
  int pool_idx; // >= 0: pooled upload slot, -2: dedicated readback buffer, -1: transient
};

static VkDeviceSize align_up_size(VkDeviceSize val, VkDeviceSize align) { return ((val + align - 1) / align) * align; }

static bool create_staging_buffer(
    struct fx_vk_device* vk, VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer* out_buf, VkDeviceMemory* out_mem,
    void** out_mapped
) {
  if (fx_vk_create_buffer(
          vk, size, usage,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
              | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
              | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
          out_buf, out_mem, out_mapped
      )) {
    return true;
  }
  return fx_vk_create_buffer(
      vk, size, usage, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, out_buf, out_mem,
      out_mapped
  );
}

#define FX_VK_STAGING_TRANSIENT (-1)
#define FX_VK_STAGING_READBACK (-2)

static size_t staging_size_class(VkDeviceSize size) {
  if (size <= FX_VK_STAGING_BUFFER_MIN_SIZE) {
    return FX_VK_STAGING_BUFFER_MIN_SIZE;
  }
  if (size <= 32u * 1024u * 1024u) {
    return 32u * 1024u * 1024u;
  }
  return FX_VK_STAGING_POOL_MAX_SINGLE;
}

static void staging_pool_evict(struct fx_vk_device* vk, uint32_t idx) {
  struct fx_vk_staging_slot* slot = &vk->staging_pool[idx];
  if (slot->mapped && slot->mem) {
    vkUnmapMemory(vk->dev, slot->mem);
  }
  if (slot->buf) {
    vkDestroyBuffer(vk->dev, slot->buf, NULL);
  }
  if (slot->mem) {
    vkFreeMemory(vk->dev, slot->mem, NULL);
  }
  vk->staging_pool_bytes -= slot->size;
  uint32_t last = vk->staging_pool_count - 1;
  if (idx < last) {
    vk->staging_pool[idx] = vk->staging_pool[last];
  }
  memset(&vk->staging_pool[last], 0, sizeof(vk->staging_pool[last]));
  vk->staging_pool_count--;
}

static bool staging_pool_alloc_slot(
    struct fx_vk_device* vk, size_t alloc_size, VkDeviceSize size, struct fx_vk_staging* out
) {
  if (vk->staging_pool_count >= FX_VK_STAGING_POOL_MAX_BUFFERS
      || vk->staging_pool_bytes + alloc_size > FX_VK_STAGING_POOL_MAX_BYTES) {
    return false;
  }
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  void* mapped = NULL;
  if (!create_staging_buffer(vk, alloc_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &buf, &mem, &mapped)) {
    return false;
  }
  uint32_t idx = vk->staging_pool_count++;
  vk->staging_pool[idx] = (struct fx_vk_staging_slot){
      .buf = buf,
      .mem = mem,
      .mapped = mapped,
      .size = alloc_size,
      .offset = 0,
      .retire_timeline = 0,
      .in_use = true,
  };
  vk->staging_pool_bytes += alloc_size;
  out->buf = buf;
  out->mem = mem;
  out->mapped = mapped;
  out->offset = 0;
  out->size = size;
  out->pool_idx = (int)idx;
  return true;
}

static bool staging_acquire_async(
    struct fx_vk_device* vk, VkDeviceSize size, VkDeviceSize align, VkBufferUsageFlags usage, struct fx_vk_staging* out
) {
  memset(out, 0, sizeof(*out));
  out->pool_idx = FX_VK_STAGING_TRANSIENT;

  if (size <= FX_VK_STAGING_POOL_MAX_SINGLE) {
    uint64_t completed = 0;
    if (vk->timeline_sem != VK_NULL_HANDLE) {
      if (vkGetSemaphoreCounterValue(vk->dev, vk->timeline_sem, &completed) != VK_SUCCESS) {
        completed = 0;
      }
    }

    for (uint32_t i = 0; i < vk->staging_pool_count; i++) {
      struct fx_vk_staging_slot* slot = &vk->staging_pool[i];
      if (!slot->in_use && slot->retire_timeline != 0 && completed >= slot->retire_timeline) {
        slot->retire_timeline = 0;
        slot->offset = 0;
      }
    }

    // Prefer an already-retired pooled buffer with smallest fitting size.
    int best_retired = -1;
    for (uint32_t i = 0; i < vk->staging_pool_count; i++) {
      struct fx_vk_staging_slot* slot = &vk->staging_pool[i];
      if (!slot->in_use && slot->retire_timeline == 0 && slot->size >= size) {
        if (best_retired < 0 || slot->size < vk->staging_pool[best_retired].size) {
          best_retired = (int)i;
        }
      }
    }
    if (best_retired >= 0) {
      struct fx_vk_staging_slot* slot = &vk->staging_pool[best_retired];
      slot->in_use = true;
      out->buf = slot->buf;
      out->mem = slot->mem;
      out->mapped = slot->mapped;
      out->offset = 0;
      out->size = size;
      out->pool_idx = best_retired;
      return true;
    }

    // Reuse remaining space in an in-flight pooled buffer without waiting.
    int best_bump = -1;
    VkDeviceSize best_bump_off = 0;
    for (uint32_t i = 0; i < vk->staging_pool_count; i++) {
      struct fx_vk_staging_slot* slot = &vk->staging_pool[i];
      if (slot->in_use) {
        continue;
      }
      VkDeviceSize off = align_up_size(slot->offset, align);
      if (off + size <= slot->size) {
        if (best_bump < 0 || slot->size < vk->staging_pool[best_bump].size) {
          best_bump = (int)i;
          best_bump_off = off;
        }
      }
    }
    if (best_bump >= 0) {
      struct fx_vk_staging_slot* slot = &vk->staging_pool[best_bump];
      slot->in_use = true;
      out->buf = slot->buf;
      out->mem = slot->mem;
      out->mapped = (uint8_t*)slot->mapped + best_bump_off;
      out->offset = best_bump_off;
      out->size = size;
      out->pool_idx = best_bump;
      return true;
    }

    size_t alloc_size = staging_size_class(size);

    // Allocate a new pooled buffer if within count and byte caps.
    if (staging_pool_alloc_slot(vk, alloc_size, size, out)) {
      return true;
    }

    // Pool is full: wait on the oldest in-flight buffer whose size >= requested.
    int oldest_fit = -1;
    for (uint32_t i = 0; i < vk->staging_pool_count; i++) {
      struct fx_vk_staging_slot* slot = &vk->staging_pool[i];
      if (!slot->in_use && slot->size >= size) {
        if (oldest_fit < 0 || slot->retire_timeline < vk->staging_pool[oldest_fit].retire_timeline) {
          oldest_fit = (int)i;
        }
      }
    }
    if (oldest_fit >= 0) {
      struct fx_vk_staging_slot* slot = &vk->staging_pool[oldest_fit];
      if (slot->retire_timeline != 0 && fx_vk_wait_timeline(vk, slot->retire_timeline) != VK_SUCCESS) {
        return false;
      }
      slot->retire_timeline = 0;
      slot->offset = 0;
      slot->in_use = true;
      out->buf = slot->buf;
      out->mem = slot->mem;
      out->mapped = slot->mapped;
      out->offset = 0;
      out->size = size;
      out->pool_idx = oldest_fit;
      return true;
    }

    // No existing slot is large enough: evict smaller slots to make room for alloc_size.
    while (vk->staging_pool_count > 0
           && (vk->staging_pool_count >= FX_VK_STAGING_POOL_MAX_BUFFERS
               || vk->staging_pool_bytes + alloc_size > FX_VK_STAGING_POOL_MAX_BYTES)) {
      int victim = -1;
      for (uint32_t i = 0; i < vk->staging_pool_count; i++) {
        struct fx_vk_staging_slot* slot = &vk->staging_pool[i];
        if (slot->in_use) {
          continue;
        }
        if (victim < 0 || slot->retire_timeline < vk->staging_pool[victim].retire_timeline) {
          victim = (int)i;
        }
      }
      if (victim < 0) {
        break;
      }
      if (vk->staging_pool[victim].retire_timeline != 0
          && fx_vk_wait_timeline(vk, vk->staging_pool[victim].retire_timeline) != VK_SUCCESS) {
        return false;
      }
      staging_pool_evict(vk, (uint32_t)victim);
    }

    if (staging_pool_alloc_slot(vk, alloc_size, size, out)) {
      return true;
    }
  }

  if (!create_staging_buffer(vk, size, usage, &out->buf, &out->mem, &out->mapped)) {
    return false;
  }
  out->offset = 0;
  out->size = size;
  out->pool_idx = FX_VK_STAGING_TRANSIENT;
  return true;
}

static void staging_release_async(struct fx_vk_device* vk, struct fx_vk_staging* st, uint64_t signal_timeline) {
  if (st->pool_idx >= 0 && (uint32_t)st->pool_idx < vk->staging_pool_count) {
    struct fx_vk_staging_slot* slot = &vk->staging_pool[st->pool_idx];
    slot->offset = (size_t)(st->offset + st->size);
    slot->retire_timeline = signal_timeline;
    slot->in_use = false;
  }
  memset(st, 0, sizeof(*st));
  st->pool_idx = FX_VK_STAGING_TRANSIENT;
}

static bool readback_acquire(struct fx_vk_device* vk, VkDeviceSize size, struct fx_vk_staging* out) {
  memset(out, 0, sizeof(*out));
  out->pool_idx = FX_VK_STAGING_TRANSIENT;

  if (!vk->readback_in_use && size <= FX_VK_READBACK_MAX_SIZE) {
    if (vk->readback_buf == VK_NULL_HANDLE || size > vk->readback_size) {
      VkDeviceSize alloc_size = align_up_size(size, 64u * 1024u);
      if (alloc_size > FX_VK_READBACK_MAX_SIZE) {
        alloc_size = FX_VK_READBACK_MAX_SIZE;
      }
      if (vk->readback_mapped && vk->readback_mem) {
        vkUnmapMemory(vk->dev, vk->readback_mem);
        vk->readback_mapped = NULL;
      }
      if (vk->readback_buf) {
        vkDestroyBuffer(vk->dev, vk->readback_buf, NULL);
        vk->readback_buf = VK_NULL_HANDLE;
      }
      if (vk->readback_mem) {
        vkFreeMemory(vk->dev, vk->readback_mem, NULL);
        vk->readback_mem = VK_NULL_HANDLE;
      }
      vk->readback_size = 0;

      if (create_staging_buffer(
              vk, alloc_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &vk->readback_buf, &vk->readback_mem,
              &vk->readback_mapped
          )) {
        vk->readback_size = (size_t)alloc_size;
      }
    }
    if (vk->readback_buf != VK_NULL_HANDLE && vk->readback_mapped != NULL && size <= vk->readback_size) {
      vk->readback_in_use = true;
      out->buf = vk->readback_buf;
      out->mem = vk->readback_mem;
      out->mapped = vk->readback_mapped;
      out->offset = 0;
      out->size = size;
      out->pool_idx = FX_VK_STAGING_READBACK;
      return true;
    }
  }

  if (!create_staging_buffer(vk, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &out->buf, &out->mem, &out->mapped)) {
    return false;
  }
  out->offset = 0;
  out->size = size;
  out->pool_idx = FX_VK_STAGING_TRANSIENT;
  return true;
}

static void staging_release(struct fx_vk_device* vk, struct fx_vk_staging* st) {
  if (st->pool_idx >= 0 && (uint32_t)st->pool_idx < vk->staging_pool_count) {
    vk->staging_pool[st->pool_idx].in_use = false;
  } else if (st->pool_idx == FX_VK_STAGING_READBACK) {
    vk->readback_in_use = false;
  } else {
    if (st->mem != VK_NULL_HANDLE) {
      vkUnmapMemory(vk->dev, st->mem);
      vkFreeMemory(vk->dev, st->mem, NULL);
    }
    if (st->buf != VK_NULL_HANDLE) {
      vkDestroyBuffer(vk->dev, st->buf, NULL);
    }
  }
  memset(st, 0, sizeof(*st));
  st->pool_idx = FX_VK_STAGING_TRANSIENT;
}

#ifdef VK_VERSION_1_4
static bool host_wait_image_idle(struct fx_vk_image* img) {
  uint64_t wait_val = img->last_write_timeline;
  if (img->last_read_timeline > wait_val) {
    wait_val = img->last_read_timeline;
  }
  if (wait_val != 0 && fx_vk_wait_timeline(img->vk, wait_val) != VK_SUCCESS) {
    return false;
  }
  return true;
}

static bool host_ensure_shader_read_layout(struct fx_vk_image* img) {
  if (img->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
    return true;
  }
  if (img->layout != VK_IMAGE_LAYOUT_UNDEFINED) {
    return false;
  }
  VkHostImageLayoutTransitionInfo trans = {
      .sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
      .image = img->image,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      .subresourceRange =
          {
              .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
              .baseMipLevel = 0,
              .levelCount = 1,
              .baseArrayLayer = 0,
              .layerCount = 1,
          },
  };
  if (img->vk->procs.transition_image_layout(img->vk->dev, 1, &trans) != VK_SUCCESS) {
    return false;
  }
  img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  img->last_stage = VK_PIPELINE_STAGE_2_HOST_BIT;
  img->last_access = VK_ACCESS_2_HOST_WRITE_BIT;
  return true;
}
#endif

bool fx_vk_image_upload_shm(
    struct fx_vk_image* img, const void* data, uint32_t stride, int dst_x, int dst_y, int width, int height
) {
  const struct fx_vk_format* fmt = fx_vk_format_from_drm(img->drm_format);
  if (!fmt || width <= 0 || height <= 0) {
    return false;
  }

#ifdef VK_VERSION_1_4
  bool host_coherent = (img->layout == VK_IMAGE_LAYOUT_UNDEFINED)
      || (img->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
          && (img->last_access == VK_ACCESS_2_HOST_WRITE_BIT
              || img->last_access == VK_ACCESS_2_SHADER_SAMPLED_READ_BIT));
  if (img->has_host_transfer && !img->foreign_owned && host_coherent && (stride % fmt->bytes_per_pixel) == 0
      && (height == 1 || stride >= (uint32_t)width * fmt->bytes_per_pixel)
      && host_wait_image_idle(img) && host_ensure_shader_read_layout(img)) {
    VkMemoryToImageCopy region = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY,
        .pHostPointer = data,
        .memoryRowLength = (height == 1) ? 0 : (stride / fmt->bytes_per_pixel),
        .memoryImageHeight = 0,
        .imageSubresource =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .imageOffset = {dst_x, dst_y, 0},
        .imageExtent = {(uint32_t)width, (uint32_t)height, 1},
    };
    VkCopyMemoryToImageInfo copy_info = {
        .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,
        .dstImage = img->image,
        .dstImageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .regionCount = 1,
        .pRegions = &region,
    };
    if (img->vk->procs.copy_memory_to_image(img->vk->dev, &copy_info) == VK_SUCCESS) {
      img->last_stage = VK_PIPELINE_STAGE_2_HOST_BIT;
      img->last_access = VK_ACCESS_2_HOST_WRITE_BIT;
      return true;
    }
  }
#endif

  uint32_t row_bytes = (uint32_t)width * fmt->bytes_per_pixel;
  VkDeviceSize buf_size = (VkDeviceSize)row_bytes * (VkDeviceSize)height;
  VkDeviceSize copy_align = (fmt->bytes_per_pixel == 3) ? 48 : 16;

  struct fx_vk_staging staging;
  if (!staging_acquire_async(img->vk, buf_size, copy_align, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &staging)) {
    return false;
  }

  const uint8_t* src_bytes = data;
  uint8_t* dst_bytes = staging.mapped;
  if (stride == row_bytes) {
    memcpy(dst_bytes, src_bytes, (size_t)buf_size);
  } else {
    for (int y = 0; y < height; y++) {
      memcpy(dst_bytes + (size_t)y * row_bytes, src_bytes + (size_t)y * stride, row_bytes);
    }
  }

  uint32_t async_slot = 0;
  bool use_async = (staging.pool_idx >= 0) && img->vk->timeline_sem != VK_NULL_HANDLE;
  VkCommandBuffer cmd = use_async ? fx_vk_begin_oneshot_async(img->vk, &async_slot) : fx_vk_begin_oneshot(img->vk);
  if (cmd == VK_NULL_HANDLE) {
    staging_release(img->vk, &staging);
    return false;
  }

  VkImageLayout prev_layout = img->layout;
  VkPipelineStageFlags2 prev_stage = img->last_stage;
  VkAccessFlags2 prev_access = img->last_access;
  bool prev_foreign = img->foreign_owned;

  VkPipelineStageFlags2 src_stage =
      (img->layout == VK_IMAGE_LAYOUT_UNDEFINED) ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : img->last_stage;
  VkAccessFlags2 src_access = (img->layout == VK_IMAGE_LAYOUT_UNDEFINED) ? 0 : img->last_access;
  fx_vk_image_transition(
      img, cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, src_stage, src_access, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
      VK_ACCESS_2_TRANSFER_WRITE_BIT
  );

  VkBufferImageCopy region = {
      .bufferOffset = staging.offset,
      .bufferRowLength = 0,
      .bufferImageHeight = 0,
      .imageSubresource =
          {
              .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
              .mipLevel = 0,
              .baseArrayLayer = 0,
              .layerCount = 1,
          },
      .imageOffset = {dst_x, dst_y, 0},
      .imageExtent = {(uint32_t)width, (uint32_t)height, 1},
  };
  vkCmdCopyBufferToImage(cmd, staging.buf, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

  fx_vk_image_transition(
      img, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
      VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
  );

  bool ok = false;
  if (use_async) {
    uint64_t timeline_val = 0;
    VkResult res = fx_vk_end_oneshot_async(img->vk, cmd, async_slot, &timeline_val);
    if (res == VK_SUCCESS) {
      ok = true;
      img->last_write_timeline = timeline_val;
      staging_release_async(img->vk, &staging, timeline_val);
    } else {
      staging_release(img->vk, &staging);
    }
  } else {
    ok = fx_vk_end_oneshot(img->vk, cmd);
    staging_release(img->vk, &staging);
  }
  if (!ok) {
    img->layout = prev_layout;
    img->last_stage = prev_stage;
    img->last_access = prev_access;
    img->foreign_owned = prev_foreign;
  }
  return ok;
}

bool fx_vk_image_upload_shm_regions(
    struct fx_vk_device* vk, struct fx_vk_image* img, const void* src, uint32_t src_stride, uint32_t bpp,
    const pixman_box32_t* rects, int rects_len
) {
  if (vk == NULL || img == NULL || src == NULL || bpp == 0) {
    return false;
  }
  if (rects == NULL || rects_len <= 0) {
    return true;
  }

#ifdef VK_VERSION_1_4
  bool host_coherent = (img->layout == VK_IMAGE_LAYOUT_UNDEFINED)
      || (img->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
          && (img->last_access == VK_ACCESS_2_HOST_WRITE_BIT
              || img->last_access == VK_ACCESS_2_SHADER_SAMPLED_READ_BIT));
  if (img->has_host_transfer && !img->foreign_owned && host_coherent && (src_stride % bpp) == 0) {
    bool stride_ok = true;
    int non_empty = 0;
    for (int i = 0; i < rects_len; i++) {
      int w = rects[i].x2 - rects[i].x1;
      int h = rects[i].y2 - rects[i].y1;
      if (w <= 0 || h <= 0) {
        continue;
      }
      non_empty++;
      if (h > 1 && src_stride < (uint32_t)w * bpp) {
        stride_ok = false;
        break;
      }
    }
    if (non_empty == 0) {
      return true;
    }
    if (stride_ok && host_wait_image_idle(img) && host_ensure_shader_read_layout(img)) {
      VkMemoryToImageCopy stack_regions[16];
      VkMemoryToImageCopy* regions =
          non_empty <= 16 ? stack_regions : calloc((size_t)non_empty, sizeof(*regions));
      if (regions) {
        uint32_t count = 0;
        for (int i = 0; i < rects_len; i++) {
          int width = rects[i].x2 - rects[i].x1;
          int height = rects[i].y2 - rects[i].y1;
          if (width <= 0 || height <= 0) {
            continue;
          }
          const uint8_t* ptr = (const uint8_t*)src + (size_t)rects[i].y1 * src_stride + (size_t)rects[i].x1 * bpp;
          regions[count++] = (VkMemoryToImageCopy){
              .sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY,
              .pHostPointer = ptr,
              .memoryRowLength = (height == 1) ? 0 : (src_stride / bpp),
              .memoryImageHeight = 0,
              .imageSubresource =
                  {
                      .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                      .mipLevel = 0,
                      .baseArrayLayer = 0,
                      .layerCount = 1,
                  },
              .imageOffset = {rects[i].x1, rects[i].y1, 0},
              .imageExtent = {(uint32_t)width, (uint32_t)height, 1},
          };
        }
        VkCopyMemoryToImageInfo copy_info = {
            .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,
            .dstImage = img->image,
            .dstImageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .regionCount = count,
            .pRegions = regions,
        };
        bool copied = (vk->procs.copy_memory_to_image(vk->dev, &copy_info) == VK_SUCCESS);
        if (regions != stack_regions) {
          free(regions);
        }
        if (copied) {
          img->last_stage = VK_PIPELINE_STAGE_2_HOST_BIT;
          img->last_access = VK_ACCESS_2_HOST_WRITE_BIT;
          return true;
        }
      }
    }
  }
#endif

  // Ensure bufferOffset satisfies both texel-block-size and 4-byte alignment (including BGR888).
  const VkDeviceSize copy_align = (bpp == 3) ? 48 : 16;
  VkDeviceSize total_size = 0;
  int valid_count = 0;
  for (int i = 0; i < rects_len; i++) {
    int width = rects[i].x2 - rects[i].x1;
    int height = rects[i].y2 - rects[i].y1;
    if (width <= 0 || height <= 0) {
      continue;
    }
    VkDeviceSize region_size = (VkDeviceSize)width * (VkDeviceSize)bpp * (VkDeviceSize)height;
    total_size = align_up_size(total_size, copy_align) + region_size;
    valid_count++;
  }
  if (valid_count == 0) {
    return true;
  }

  VkBufferImageCopy stack_regions[16];
  VkBufferImageCopy* regions = stack_regions;
  bool heap_regions = false;
  if (valid_count > 16) {
    regions = calloc((size_t)valid_count, sizeof(*regions));
    if (regions == NULL) {
      return false;
    }
    heap_regions = true;
  }

  struct fx_vk_staging staging;
  if (!staging_acquire_async(vk, total_size, copy_align, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &staging)) {
    if (heap_regions) {
      free(regions);
    }
    return false;
  }

  const uint8_t* src_base = src;
  uint8_t* dst_base = staging.mapped;
  VkDeviceSize offset = 0;
  uint32_t region_idx = 0;
  for (int i = 0; i < rects_len; i++) {
    pixman_box32_t rect = rects[i];
    int width = rect.x2 - rect.x1;
    int height = rect.y2 - rect.y1;
    if (width <= 0 || height <= 0) {
      continue;
    }
    offset = align_up_size(offset, copy_align);
    uint32_t row_bytes = (uint32_t)width * bpp;
    const uint8_t* src_rect = src_base + (size_t)rect.y1 * src_stride + (size_t)rect.x1 * bpp;
    uint8_t* dst_rect = dst_base + offset;
    for (int y = 0; y < height; y++) {
      memcpy(dst_rect + (size_t)y * row_bytes, src_rect + (size_t)y * src_stride, row_bytes);
    }
    regions[region_idx++] = (VkBufferImageCopy){
        .bufferOffset = staging.offset + offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .imageOffset = {rect.x1, rect.y1, 0},
        .imageExtent = {(uint32_t)width, (uint32_t)height, 1},
    };
    offset += (VkDeviceSize)row_bytes * (VkDeviceSize)height;
  }

  uint32_t async_slot = 0;
  bool use_async = (staging.pool_idx >= 0) && vk->timeline_sem != VK_NULL_HANDLE;
  VkCommandBuffer cmd = use_async ? fx_vk_begin_oneshot_async(vk, &async_slot) : fx_vk_begin_oneshot(vk);
  if (cmd == VK_NULL_HANDLE) {
    staging_release(vk, &staging);
    if (heap_regions) {
      free(regions);
    }
    return false;
  }

  VkImageLayout prev_layout = img->layout;
  VkPipelineStageFlags2 prev_stage = img->last_stage;
  VkAccessFlags2 prev_access = img->last_access;
  bool prev_foreign = img->foreign_owned;

  VkPipelineStageFlags2 src_stage =
      (img->layout == VK_IMAGE_LAYOUT_UNDEFINED) ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : img->last_stage;
  VkAccessFlags2 src_access = (img->layout == VK_IMAGE_LAYOUT_UNDEFINED) ? 0 : img->last_access;
  fx_vk_image_transition(
      img, cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, src_stage, src_access, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
      VK_ACCESS_2_TRANSFER_WRITE_BIT
  );

  vkCmdCopyBufferToImage(cmd, staging.buf, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region_idx, regions);

  fx_vk_image_transition(
      img, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
      VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
  );

  bool ok = false;
  if (use_async) {
    uint64_t timeline_val = 0;
    VkResult res = fx_vk_end_oneshot_async(vk, cmd, async_slot, &timeline_val);
    if (res == VK_SUCCESS) {
      ok = true;
      img->last_write_timeline = timeline_val;
      staging_release_async(vk, &staging, timeline_val);
    } else {
      staging_release(vk, &staging);
    }
  } else {
    ok = fx_vk_end_oneshot(vk, cmd);
    staging_release(vk, &staging);
  }
  if (!ok) {
    img->layout = prev_layout;
    img->last_stage = prev_stage;
    img->last_access = prev_access;
    img->foreign_owned = prev_foreign;
  }
  if (heap_regions) {
    free(regions);
  }
  return ok;
}

bool fx_vk_image_readback(
    struct fx_vk_image* img, void* dst, uint32_t dst_stride, int src_x, int src_y, int width, int height
) {
  const struct fx_vk_format* fmt = fx_vk_format_from_drm(img->drm_format);
  if (!fmt || width <= 0 || height <= 0) {
    return false;
  }
  if (img->last_write_timeline != 0 && fx_vk_wait_timeline(img->vk, img->last_write_timeline) != VK_SUCCESS) {
    return false;
  }

#ifdef VK_VERSION_1_4
  if (img->has_host_transfer && !img->foreign_owned && (dst_stride % fmt->bytes_per_pixel) == 0
      && (height == 1 || dst_stride >= (uint32_t)width * fmt->bytes_per_pixel)
      && img->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
      && img->last_stage == VK_PIPELINE_STAGE_2_HOST_BIT
      && img->last_access == VK_ACCESS_2_HOST_WRITE_BIT) {
    VkImageToMemoryCopy region = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY,
        .pHostPointer = dst,
        .memoryRowLength = (height == 1) ? 0 : (dst_stride / fmt->bytes_per_pixel),
        .memoryImageHeight = 0,
        .imageSubresource =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .imageOffset = {src_x, src_y, 0},
        .imageExtent = {(uint32_t)width, (uint32_t)height, 1},
    };
    VkCopyImageToMemoryInfo copy_info = {
        .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO,
        .srcImage = img->image,
        .srcImageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .regionCount = 1,
        .pRegions = &region,
    };
    if (img->vk->procs.copy_image_to_memory(img->vk->dev, &copy_info) == VK_SUCCESS) {
      return true;
    }
  }
#endif

  uint32_t row_bytes = (uint32_t)width * fmt->bytes_per_pixel;
  VkDeviceSize buf_size = (VkDeviceSize)row_bytes * (VkDeviceSize)height;

  struct fx_vk_staging staging;
  if (!readback_acquire(img->vk, buf_size, &staging)) {
    return false;
  }

  VkCommandBuffer cmd = fx_vk_begin_oneshot(img->vk);
  if (cmd == VK_NULL_HANDLE) {
    staging_release(img->vk, &staging);
    return false;
  }

  bool was_foreign = img->foreign_owned;
  VkImageLayout prev_layout = img->layout;
  VkPipelineStageFlags2 prev_stage = img->last_stage;
  VkAccessFlags2 prev_access = img->last_access;
  fx_vk_image_transition(
      img, cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img->last_stage, img->last_access,
      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT
  );

  VkBufferImageCopy region = {
      .bufferOffset = staging.offset,
      .imageSubresource =
          {
              .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
              .mipLevel = 0,
              .baseArrayLayer = 0,
              .layerCount = 1,
          },
      .imageOffset = {src_x, src_y, 0},
      .imageExtent = {(uint32_t)width, (uint32_t)height, 1},
  };
  vkCmdCopyImageToBuffer(cmd, img->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buf, 1, &region);

  const VkBufferMemoryBarrier2 to_host = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
      .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .buffer = staging.buf,
      .offset = staging.offset,
      .size = staging.size,
  };
  const VkDependencyInfo host_dependency = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .bufferMemoryBarrierCount = 1,
      .pBufferMemoryBarriers = &to_host,
  };
  vkCmdPipelineBarrier2(cmd, &host_dependency);

  if (was_foreign) {
    fx_vk_image_release_foreign(img, cmd);
  } else if (prev_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
    fx_vk_image_transition(
        img, cmd, prev_layout, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, prev_stage, prev_access
    );
  }

  bool ok = fx_vk_end_oneshot(img->vk, cmd);
  if (!ok) {
    img->layout = prev_layout;
    img->last_stage = prev_stage;
    img->last_access = prev_access;
    img->foreign_owned = was_foreign;
  } else {
    const uint8_t* src_bytes = staging.mapped;
    uint8_t* dst_bytes = dst;
    if (dst_stride == row_bytes) {
      memcpy(dst_bytes, src_bytes, (size_t)buf_size);
    } else {
      for (int y = 0; y < height; y++) {
        memcpy(dst_bytes + (size_t)y * dst_stride, src_bytes + (size_t)y * row_bytes, row_bytes);
      }
    }
  }
  staging_release(img->vk, &staging);
  return ok;
}

static uint16_t float_to_fp16(float value) {
  uint32_t bits = 0;
  memcpy(&bits, &value, sizeof(bits));
  uint32_t sign = (bits >> 16) & 0x8000u;
  int32_t exp = (int32_t)((bits >> 23) & 0xffu) - 127 + 15;
  uint32_t mant = bits & 0x7fffffu;

  if (exp <= 0) {
    if (exp < -10) {
      return (uint16_t)sign;
    }
    mant = (mant | 0x800000u) >> (1 - exp);
    return (uint16_t)(sign | ((mant + 0x1000u) >> 13));
  }
  if (exp >= 31) {
    if (exp == 143 && mant != 0) {
      return (uint16_t)(sign | 0x7e00u | (mant >> 13));
    }
    return (uint16_t)(sign | 0x7c00u);
  }
  return (uint16_t)(sign | (((uint32_t)exp << 10) + ((mant + 0x1000u) >> 13)));
}

static VkFormat choose_lut_format(struct fx_vk_device* vk) {
  VkFormatProperties fp = {0};
  vkGetPhysicalDeviceFormatProperties(vk->phdev, VK_FORMAT_R32G32B32A32_SFLOAT, &fp);
  if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0) {
    return VK_FORMAT_R32G32B32A32_SFLOAT;
  }
  vkGetPhysicalDeviceFormatProperties(vk->phdev, VK_FORMAT_R16G16B16A16_SFLOAT, &fp);
  if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0) {
    return VK_FORMAT_R16G16B16A16_SFLOAT;
  }
  return VK_FORMAT_UNDEFINED;
}

static void pack_lut_rgba(VkFormat fmt, void* mapped, const float* rgb_data, size_t texels) {
  if (fmt == VK_FORMAT_R16G16B16A16_SFLOAT) {
    uint16_t* dst = mapped;
    const uint16_t one = float_to_fp16(1.0f);
    for (size_t i = 0; i < texels; i++) {
      dst[i * 4 + 0] = float_to_fp16(rgb_data[i * 3 + 0]);
      dst[i * 4 + 1] = float_to_fp16(rgb_data[i * 3 + 1]);
      dst[i * 4 + 2] = float_to_fp16(rgb_data[i * 3 + 2]);
      dst[i * 4 + 3] = one;
    }
  } else {
    float* dst = mapped;
    for (size_t i = 0; i < texels; i++) {
      dst[i * 4 + 0] = rgb_data[i * 3 + 0];
      dst[i * 4 + 1] = rgb_data[i * 3 + 1];
      dst[i * 4 + 2] = rgb_data[i * 3 + 2];
      dst[i * 4 + 3] = 1.0f;
    }
  }
}

static bool create_lut_image(
    struct fx_vk_device* vk, VkImageType img_type, VkImageViewType view_type, VkExtent3D extent, const float* rgb_data,
    struct fx_vk_image* out
) {
  memset(out, 0, sizeof(*out));
  if (extent.width == 0 || extent.height == 0 || extent.depth == 0 || !rgb_data) {
    return false;
  }
  VkFormat lut_fmt = choose_lut_format(vk);
  if (lut_fmt == VK_FORMAT_UNDEFINED) {
    return false;
  }

  VkImageCreateInfo img_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = img_type,
      .format = lut_fmt,
      .extent = extent,
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  out->vk = vk;
  if (vkCreateImage(vk->dev, &img_info, NULL, &out->image) != VK_SUCCESS) {
    return false;
  }

  if (!fx_vk_alloc_image_memory(vk, out->image, &out->alloc)) {
    fx_vk_image_destroy(out);
    return false;
  }

  VkImageViewCreateInfo view_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = out->image,
      .viewType = view_type,
      .format = lut_fmt,
      .subresourceRange = {
          .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
          .baseMipLevel = 0,
          .levelCount = 1,
          .baseArrayLayer = 0,
          .layerCount = 1,
      },
  };
  if (vkCreateImageView(vk->dev, &view_info, NULL, &out->view) != VK_SUCCESS) {
    fx_vk_image_destroy(out);
    return false;
  }

  size_t texels = (size_t)extent.width * extent.height * extent.depth;
  size_t bpp = (lut_fmt == VK_FORMAT_R16G16B16A16_SFLOAT) ? (4 * sizeof(uint16_t)) : (4 * sizeof(float));
  VkDeviceSize buf_size = texels * bpp;
  VkBuffer staging = VK_NULL_HANDLE;
  VkDeviceMemory staging_mem = VK_NULL_HANDLE;
  void* mapped = NULL;
  if (!fx_vk_create_buffer(
          vk, buf_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &staging, &staging_mem, &mapped
      )) {
    fx_vk_image_destroy(out);
    return false;
  }

  pack_lut_rgba(lut_fmt, mapped, rgb_data, texels);
  vkUnmapMemory(vk->dev, staging_mem);

  VkCommandBuffer cmd = fx_vk_begin_oneshot(vk);
  if (cmd == VK_NULL_HANDLE) {
    vkFreeMemory(vk->dev, staging_mem, NULL);
    vkDestroyBuffer(vk->dev, staging, NULL);
    fx_vk_image_destroy(out);
    return false;
  }

  out->layout = VK_IMAGE_LAYOUT_UNDEFINED;
  fx_vk_image_transition(
      out, cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT
  );
  VkBufferImageCopy region = {
      .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
      .imageExtent = extent,
  };
  vkCmdCopyBufferToImage(cmd, staging, out->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  fx_vk_image_transition(
      out, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
      VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
  );

  bool ok = fx_vk_end_oneshot(vk, cmd);
  vkFreeMemory(vk->dev, staging_mem, NULL);
  vkDestroyBuffer(vk->dev, staging, NULL);
  if (!ok) {
    fx_vk_image_destroy(out);
    return false;
  }

  out->format = lut_fmt;
  out->width = (int)extent.width;
  out->height = (int)extent.height;
  out->depth = (int)extent.depth;
  out->owned = true;
  return true;
}

bool fx_vk_image_create_lut_3d(struct fx_vk_device* vk, uint32_t dim, const float* rgb_data, struct fx_vk_image* out) {
  return create_lut_image(vk, VK_IMAGE_TYPE_3D, VK_IMAGE_VIEW_TYPE_3D, (VkExtent3D){dim, dim, dim}, rgb_data, out);
}

bool fx_vk_image_create_lut_1d(struct fx_vk_device* vk, uint32_t len, const float* rgb_data, struct fx_vk_image* out) {
  return create_lut_image(vk, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, (VkExtent3D){len, 1, 1}, rgb_data, out);
}

static void record_layout_update(struct fx_vk_image* img, VkCommandBuffer cmd) {
  struct wl_list* updates = img->vk->layout_updates;
  if (img->vk->active_cmd != cmd || updates == NULL || img->layout_updates == updates) {
    return;
  }
  assert(img->layout_updates == NULL);
  img->layout_updates = updates;
  img->saved_layout = img->layout;
  img->saved_stage = img->last_stage;
  img->saved_access = img->last_access;
  img->saved_foreign_owned = img->foreign_owned;
  wl_list_insert(updates, &img->layout_link);
}

void fx_vk_image_finish_layout_updates(struct wl_list* updates, bool submitted) {
  struct fx_vk_image* img;
  struct fx_vk_image* tmp;
  wl_list_for_each_safe(img, tmp, updates, layout_link) {
    if (!submitted) {
      img->layout = img->saved_layout;
      img->last_stage = img->saved_stage;
      img->last_access = img->saved_access;
      img->foreign_owned = img->saved_foreign_owned;
    }
    wl_list_remove(&img->layout_link);
    img->layout_updates = NULL;
  }
}

void fx_vk_image_forget_layout_update(struct fx_vk_image* img) {
  if (img->layout_updates != NULL) {
    wl_list_remove(&img->layout_link);
    img->layout_updates = NULL;
  }
}

void fx_vk_image_destroy(struct fx_vk_image* img) {
  if (!img || !img->vk || img->vk->dev == VK_NULL_HANDLE) {
    return;
  }
  fx_vk_image_forget_layout_update(img);
  uint64_t wait_val = img->last_write_timeline;
  if (img->last_read_timeline > wait_val) {
    wait_val = img->last_read_timeline;
  }
  if (wait_val > 0 && img->vk->timeline_sem != VK_NULL_HANDLE) {
    (void)fx_vk_wait_timeline(img->vk, wait_val);
  }
  if (img->view) {
    vkDestroyImageView(img->vk->dev, img->view, NULL);
  }
  if (img->sample_view) {
    vkDestroyImageView(img->vk->dev, img->sample_view, NULL);
  }
  if (img->image) {
    vkDestroyImage(img->vk->dev, img->image, NULL);
  }
  fx_vk_alloc_free(img->vk, &img->alloc);
  if (img->mem) {
    vkFreeMemory(img->vk->dev, img->mem, NULL);
  }
  for (uint32_t i = 0; i < 4; i++) {
    if (img->plane_mems[i]) {
      vkFreeMemory(img->vk->dev, img->plane_mems[i], NULL);
      img->plane_mems[i] = VK_NULL_HANDLE;
    }
  }
  img->view = VK_NULL_HANDLE;
  img->sample_view = VK_NULL_HANDLE;
  img->image = VK_NULL_HANDLE;
  img->mem = VK_NULL_HANDLE;
}

void fx_vk_image_transition(
    struct fx_vk_image* img, VkCommandBuffer cmd, VkImageLayout new_layout, VkPipelineStageFlags2 src_stage,
    VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access
) {
  record_layout_update(img, cmd);
  if (img->foreign_owned) {
    fx_vk_cmd_transition_image_queue(
        cmd, img->image, img->layout, new_layout, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0, dst_stage, dst_access,
        fx_vk_foreign_queue_family(img->vk), img->vk->queue_family, VK_IMAGE_ASPECT_COLOR_BIT
    );
    img->foreign_owned = false;
    img->layout = new_layout;
    img->last_stage = dst_stage;
    img->last_access = dst_access;
    return;
  }
  fx_vk_cmd_transition_image(
      cmd, img->image, img->layout, new_layout, src_stage, src_access, dst_stage, dst_access, VK_IMAGE_ASPECT_COLOR_BIT
  );
  img->layout = new_layout;
  img->last_stage = dst_stage;
  img->last_access = dst_access;
}

void fx_vk_image_release_foreign(struct fx_vk_image* img, VkCommandBuffer cmd) {
  if (img == NULL || img->image == VK_NULL_HANDLE || img->vk == NULL) {
    return;
  }
  if (!img->is_external) {
    fx_vk_image_transition(
        img, cmd, VK_IMAGE_LAYOUT_GENERAL, img->last_stage, img->last_access, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,
        VK_ACCESS_2_NONE
    );
    return;
  }
  if (img->foreign_owned) {
    return;
  }
  record_layout_update(img, cmd);
  // Release ownership to FOREIGN_EXT in GENERAL layout so drivers like RADV
  // decompress DCC / flush metadata before KMS display scanout.
  fx_vk_cmd_transition_image_queue(
      cmd, img->image, img->layout, VK_IMAGE_LAYOUT_GENERAL, img->last_stage, img->last_access,
      VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0, img->vk->queue_family, fx_vk_foreign_queue_family(img->vk),
      VK_IMAGE_ASPECT_COLOR_BIT
  );
  img->layout = VK_IMAGE_LAYOUT_GENERAL;
  img->last_stage = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
  img->last_access = VK_ACCESS_2_NONE;
  img->foreign_owned = true;
}
