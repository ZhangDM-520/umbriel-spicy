#define _GNU_SOURCE
#include "render/vk/vk_device.h"

#include "render/fx_renderer/vk_shader_ubos.h"
#include "util/env.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <shaderc/shaderc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <wlr/util/log.h>
#include <xf86drm.h>

static const struct fx_vk_format vk_formats[] = {
    {DRM_FORMAT_ARGB8888, VK_FORMAT_B8G8R8A8_UNORM, true, 4, false},
    {DRM_FORMAT_XRGB8888, VK_FORMAT_B8G8R8A8_UNORM, false, 4, true},
    {DRM_FORMAT_ABGR8888, VK_FORMAT_R8G8B8A8_UNORM, true, 4, false},
    {DRM_FORMAT_XBGR8888, VK_FORMAT_R8G8B8A8_UNORM, false, 4, true},
    {DRM_FORMAT_BGR888, VK_FORMAT_R8G8B8_UNORM, false, 3, true},
    {DRM_FORMAT_RGB565, VK_FORMAT_R5G6B5_UNORM_PACK16, false, 2, true},
    {DRM_FORMAT_ABGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, true, 4, false},
    {DRM_FORMAT_XBGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, false, 4, true},
    {DRM_FORMAT_ARGB2101010, VK_FORMAT_A2R10G10B10_UNORM_PACK32, true, 4, false},
    {DRM_FORMAT_XRGB2101010, VK_FORMAT_A2R10G10B10_UNORM_PACK32, false, 4, true},
    {DRM_FORMAT_ABGR16161616F, VK_FORMAT_R16G16B16A16_SFLOAT, true, 8, false},
    {DRM_FORMAT_XBGR16161616F, VK_FORMAT_R16G16B16A16_SFLOAT, false, 8, true},
    {DRM_FORMAT_ABGR16161616, VK_FORMAT_R16G16B16A16_UNORM, true, 8, false},
    {DRM_FORMAT_XBGR16161616, VK_FORMAT_R16G16B16A16_UNORM, false, 8, true},
};

const struct fx_vk_format* fx_vk_format_from_drm(uint32_t drm_format) {
  for (size_t i = 0; i < sizeof(vk_formats) / sizeof(vk_formats[0]); i++) {
    if (vk_formats[i].drm_format == drm_format) {
      return &vk_formats[i];
    }
  }
  return NULL;
}

bool fx_vk_format_supports_storage(const struct fx_vk_device* vk, VkFormat format) {
  if (vk == NULL || !vk->has_storage_image_write_without_format) {
    return false;
  }
  VkFormatProperties3 props3 = {
      .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3,
  };
  VkFormatProperties2 props2 = {
      .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
      .pNext = &props3,
  };
  vkGetPhysicalDeviceFormatProperties2(vk->phdev, format, &props2);
  VkFormatFeatureFlags2 required_features =
      VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT;
  if ((props3.optimalTilingFeatures & required_features) != required_features) {
    return false;
  }
  VkImageFormatProperties image_props;
  return vkGetPhysicalDeviceImageFormatProperties(
             vk->phdev, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
             FX_VK_FRAMEBUFFER_USAGE | VK_IMAGE_USAGE_STORAGE_BIT, 0, &image_props
         ) == VK_SUCCESS;
}

uint32_t fx_vk_find_memory_type(const struct fx_vk_device* vk, uint32_t type_filter, VkMemoryPropertyFlags properties) {
  for (uint32_t i = 0; i < vk->mem_props.memoryTypeCount; i++) {
    if ((type_filter & (1u << i)) && (vk->mem_props.memoryTypes[i].propertyFlags & properties) == properties) {
      return i;
    }
  }
  return UINT32_MAX;
}

static bool has_device_ext(const VkExtensionProperties* exts, uint32_t count, const char* name) {
  for (uint32_t i = 0; i < count; i++) {
    if (strcmp(exts[i].extensionName, name) == 0) {
      return true;
    }
  }
  return false;
}

static bool find_graphics_queue_family(VkPhysicalDevice phdev, uint32_t* out_family) {
  uint32_t count = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(phdev, &count, NULL);
  if (count == 0) {
    return false;
  }
  VkQueueFamilyProperties* props = calloc(count, sizeof(*props));
  if (!props) {
    return false;
  }
  vkGetPhysicalDeviceQueueFamilyProperties(phdev, &count, props);
  bool found = false;
  for (uint32_t i = 0; i < count; i++) {
    if ((props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
      *out_family = i;
      found = true;
      break;
    }
  }
  free(props);
  return found;
}

static bool select_physical_device(
    VkInstance instance, int drm_fd, bool force_software, VkPhysicalDevice* out_phdev,
    uint32_t* out_queue_family, bool* out_is_software
) {
  uint32_t count = 0;
  if (vkEnumeratePhysicalDevices(instance, &count, NULL) != VK_SUCCESS || count == 0) {
    wlr_log(WLR_ERROR, "No Vulkan physical devices found");
    return false;
  }
  VkPhysicalDevice* devs = calloc(count, sizeof(*devs));
  if (!devs) {
    return false;
  }
  VkResult res = vkEnumeratePhysicalDevices(instance, &count, devs);
  if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
    free(devs);
    return false;
  }

  struct stat drm_stat;
  if (drm_fd >= 0 && (fstat(drm_fd, &drm_stat) < 0 || !S_ISCHR(drm_stat.st_mode))) {
    wlr_log(WLR_ERROR, "Cannot identify the requested Vulkan DRM device");
    free(devs);
    return false;
  }

  VkPhysicalDevice best = VK_NULL_HANDLE;
  uint32_t best_qf = 0;
  bool best_sw = false;

  for (uint32_t i = 0; i < count; i++) {
    uint32_t qf = 0;
    if (!find_graphics_queue_family(devs[i], &qf)) {
      continue;
    }

    bool has_drm_ext = false;
    uint32_t ext_count = 0;
    if (vkEnumerateDeviceExtensionProperties(devs[i], NULL, &ext_count, NULL) == VK_SUCCESS && ext_count > 0) {
      VkExtensionProperties* exts = calloc(ext_count, sizeof(*exts));
      if (exts) {
        if (vkEnumerateDeviceExtensionProperties(devs[i], NULL, &ext_count, exts) == VK_SUCCESS) {
          has_drm_ext = has_device_ext(exts, ext_count, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
        }
        free(exts);
      }
    }

    VkPhysicalDeviceDrmPropertiesEXT drm_props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
    };
    VkPhysicalDeviceProperties2 props2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = has_drm_ext ? &drm_props : NULL,
    };
    vkGetPhysicalDeviceProperties2(devs[i], &props2);

    if (props2.properties.apiVersion < VK_API_VERSION_1_3) {
      wlr_log(WLR_DEBUG, "Skipping Vulkan device %s (API < 1.3)", props2.properties.deviceName);
      continue;
    }

    bool is_sw = (props2.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU);
    if (force_software && !is_sw) {
      continue;
    }

    if (drm_fd >= 0) {
      if (!has_drm_ext || is_sw) {
        continue;
      }
      dev_t target_dev = drm_stat.st_rdev;
      bool match_primary =
          drm_props.hasPrimary && makedev(drm_props.primaryMajor, drm_props.primaryMinor) == target_dev;
      bool match_render = drm_props.hasRender && makedev(drm_props.renderMajor, drm_props.renderMinor) == target_dev;
      if (match_primary || match_render) {
        best = devs[i];
        best_qf = qf;
        best_sw = is_sw;
        wlr_log(WLR_INFO, "Selected Vulkan device by DRM FD: %s", props2.properties.deviceName);
        break;
      }
      continue;
    }

    if (best == VK_NULL_HANDLE || (best_sw && !is_sw)) {
      best = devs[i];
      best_qf = qf;
      best_sw = is_sw;
    }
  }

  free(devs);
  if (best == VK_NULL_HANDLE) {
    wlr_log(WLR_ERROR, "No suitable Vulkan 1.3 physical device found");
    return false;
  }

  *out_phdev = best;
  *out_queue_family = best_qf;
  *out_is_software = best_sw;
  return true;
}

static bool dmabuf_modifier_importable(
    const struct fx_vk_device* vk, VkFormat vk_format, uint64_t modifier, VkImageUsageFlags usage
) {
  VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
      .drmFormatModifier = modifier,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
  };
  VkPhysicalDeviceExternalImageFormatInfo ext_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
      .pNext = &mod_info,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
  };
  VkPhysicalDeviceImageFormatInfo2 fmt_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
      .pNext = &ext_info,
      .format = vk_format,
      .type = VK_IMAGE_TYPE_2D,
      .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
      .usage = usage,
  };
  VkExternalImageFormatProperties ext_props = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
  };
  VkImageFormatProperties2 img_props = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
      .pNext = &ext_props,
  };
  VkResult res = vkGetPhysicalDeviceImageFormatProperties2(vk->phdev, &fmt_info, &img_props);
  if (res != VK_SUCCESS) {
    return false;
  }
  return (ext_props.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
}

static bool dmabuf_linear_importable(struct fx_vk_device* vk, VkFormat vk_format, VkImageUsageFlags usage) {
  VkPhysicalDeviceExternalImageFormatInfo ext_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
  };
  VkPhysicalDeviceImageFormatInfo2 fmt_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
      .pNext = &ext_info,
      .format = vk_format,
      .type = VK_IMAGE_TYPE_2D,
      .tiling = VK_IMAGE_TILING_LINEAR,
      .usage = usage,
  };
  VkExternalImageFormatProperties ext_props = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
  };
  VkImageFormatProperties2 img_props = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
      .pNext = &ext_props,
  };
  VkResult res = vkGetPhysicalDeviceImageFormatProperties2(vk->phdev, &fmt_info, &img_props);
  if (res != VK_SUCCESS) {
    return false;
  }
  return (ext_props.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
}

static bool optimal_framebuffer_supported(const struct fx_vk_device* vk, VkFormat format) {
  VkImageFormatProperties props;
  return vkGetPhysicalDeviceImageFormatProperties(
      vk->phdev, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
      FX_VK_FRAMEBUFFER_USAGE, 0, &props
  ) == VK_SUCCESS;
}

static bool query_supported_formats(struct fx_vk_device* vk) {
  bool linear_only = env_is_enabled("UMBRIELFX_LINEAR_ONLY");
  bool can_import_dmabuf = vk->has_external_memory_dma_buf && vk->procs.get_memory_fd_properties != NULL;
  size_t total_tex_mods = 0;
  size_t total_render_mods = 0;

  const size_t n_formats = sizeof(vk_formats) / sizeof(vk_formats[0]);
  struct probed_vk_format {
    VkFormat vk_format;
    uint32_t probe_drm_format;
    bool shm_ok;
    bool data_ptr_render_ok;
    struct wlr_drm_format_set tex_mods;
    struct wlr_drm_format_set render_mods;
  };
  struct probed_vk_format probed[sizeof(vk_formats) / sizeof(vk_formats[0])] = {0};
  size_t n_probed = 0;

  const VkFormatFeatureFlags tex_flags =
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
  const VkFormatFeatureFlags render_flags =
      VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;

  for (size_t i = 0; i < n_formats; i++) {
    const struct fx_vk_format* fmt = &vk_formats[i];

    // Reuse prior probe results when multiple DRM formats alias the same VkFormat (e.g. A*/X* pairs).
    struct probed_vk_format* cache = NULL;
    for (size_t j = 0; j < n_probed; j++) {
      if (probed[j].vk_format == fmt->vk_format) {
        cache = &probed[j];
        break;
      }
    }

    if (!cache) {
      cache = &probed[n_probed++];
      cache->vk_format = fmt->vk_format;
      cache->probe_drm_format = fmt->drm_format;

      VkDrmFormatModifierPropertiesListEXT mod_list = {
          .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
      };
      VkFormatProperties2 props2 = {
          .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
          .pNext = vk->has_drm_modifiers ? &mod_list : NULL,
      };
      vkGetPhysicalDeviceFormatProperties2(vk->phdev, fmt->vk_format, &props2);

      cache->shm_ok = (props2.formatProperties.optimalTilingFeatures & tex_flags) == tex_flags;
      cache->data_ptr_render_ok = cache->shm_ok
          && (props2.formatProperties.optimalTilingFeatures & render_flags) == render_flags
          && optimal_framebuffer_supported(vk, fmt->vk_format);

      if (can_import_dmabuf) {
        if (vk->has_drm_modifiers) {
          if (mod_list.drmFormatModifierCount > 0) {
            VkDrmFormatModifierPropertiesEXT* mods = calloc(mod_list.drmFormatModifierCount, sizeof(*mods));
            if (mods) {
              mod_list.pDrmFormatModifierProperties = mods;
              vkGetPhysicalDeviceFormatProperties2(vk->phdev, fmt->vk_format, &props2);
              for (uint32_t m = 0; m < mod_list.drmFormatModifierCount; m++) {
                uint64_t mod = mods[m].drmFormatModifier;
                if (linear_only && mod != DRM_FORMAT_MOD_LINEAR) {
                  continue;
                }
                VkFormatFeatureFlags f = mods[m].drmFormatModifierTilingFeatures;
                bool tex_ok = false;
                if ((f & tex_flags) == tex_flags
                    && dmabuf_modifier_importable(
                        vk, fmt->vk_format, mod, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                    )) {
                  wlr_drm_format_set_add(&cache->tex_mods, cache->probe_drm_format, mod);
                  tex_ok = true;
                }
                if (tex_ok
                    && (f & (render_flags | tex_flags)) == (render_flags | tex_flags)
                    && dmabuf_modifier_importable(
                        vk, fmt->vk_format, mod,
                        FX_VK_FRAMEBUFFER_USAGE
                    )) {
                  wlr_drm_format_set_add(&cache->render_mods, cache->probe_drm_format, mod);
                }
              }
              free(mods);
            }
          }
        } else {
          bool tex_ok = false;
          if ((props2.formatProperties.linearTilingFeatures & tex_flags) == tex_flags
              && dmabuf_linear_importable(
                  vk, fmt->vk_format, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
              )) {
            wlr_drm_format_set_add(&cache->tex_mods, cache->probe_drm_format, DRM_FORMAT_MOD_LINEAR);
            tex_ok = true;
          }
          if (tex_ok
              && (props2.formatProperties.linearTilingFeatures & (render_flags | tex_flags))
                  == (render_flags | tex_flags)
              && dmabuf_linear_importable(
                  vk, fmt->vk_format,
                  FX_VK_FRAMEBUFFER_USAGE
              )) {
            wlr_drm_format_set_add(&cache->render_mods, cache->probe_drm_format, DRM_FORMAT_MOD_LINEAR);
          }
        }
      }
    }

    if (cache->shm_ok) {
      wlr_drm_format_set_add(&vk->shm_formats, fmt->drm_format, DRM_FORMAT_MOD_INVALID);
    }
    if (cache->data_ptr_render_ok) {
      wlr_drm_format_set_add(&vk->data_ptr_render_formats, fmt->drm_format, DRM_FORMAT_MOD_INVALID);
    }
    const struct wlr_drm_format* tex_entry = wlr_drm_format_set_get(&cache->tex_mods, cache->probe_drm_format);
    if (tex_entry) {
      for (size_t m = 0; m < tex_entry->len; m++) {
        wlr_drm_format_set_add(&vk->dmabuf_texture_formats, fmt->drm_format, tex_entry->modifiers[m]);
        total_tex_mods++;
      }
    }
    const struct wlr_drm_format* render_entry = wlr_drm_format_set_get(&cache->render_mods, cache->probe_drm_format);
    if (render_entry) {
      for (size_t m = 0; m < render_entry->len; m++) {
        wlr_drm_format_set_add(&vk->dmabuf_render_formats, fmt->drm_format, render_entry->modifiers[m]);
        total_render_mods++;
      }
    }
  }

  for (size_t j = 0; j < n_probed; j++) {
    wlr_drm_format_set_finish(&probed[j].tex_mods);
    wlr_drm_format_set_finish(&probed[j].render_mods);
  }

  const uint32_t staging_formats[] = {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888};
  for (size_t i = 0; i < sizeof(staging_formats) / sizeof(staging_formats[0]); i++) {
    const uint32_t format = staging_formats[i];
    if (!wlr_drm_format_set_has(&vk->dmabuf_render_formats, format, DRM_FORMAT_MOD_LINEAR)
        && wlr_drm_format_set_has(&vk->dmabuf_texture_formats, format, DRM_FORMAT_MOD_LINEAR)
        && wlr_drm_format_set_has(&vk->data_ptr_render_formats, format, DRM_FORMAT_MOD_INVALID)) {
      if (!wlr_drm_format_set_add(&vk->readback_formats, format, DRM_FORMAT_MOD_LINEAR)) {
        return false;
      }
      wlr_log(WLR_INFO, "Rendering %.4s LINEAR buffers through readback", (const char*)&format);
    }
  }

  wlr_log(
      WLR_INFO, "Vulkan DMA-BUF modifiers advertised: tex=%zu render=%zu (linear_only=%d, foreign_qf=%d)",
      total_tex_mods, total_render_mods, linear_only, vk->has_queue_family_foreign
  );
  if (vk->dmabuf_render_formats.len == 0 && vk->readback_formats.len == 0) {
    return true;
  }
  return wlr_drm_format_set_union(&vk->output_formats, &vk->dmabuf_render_formats, &vk->readback_formats);
}

#define FX_VK_PIPELINE_CACHE_MAX_SIZE (32u * 1024u * 1024u)

static char* resolve_pipeline_cache_path(uint32_t vendor_id, uint32_t device_id) {
  if (env_is_enabled("UMBRIELFX_NO_PIPELINE_CACHE")) {
    return NULL;
  }
  const char* dir = NULL;
  const char* base = getenv("XDG_CACHE_HOME");
  if (base && base[0] != '\0') {
    dir = "/umbriel";
  } else {
    base = getenv("HOME");
    if (!base || base[0] == '\0') {
      return NULL;
    }
    dir = "/.cache/umbriel";
  }
  char filename[64];
  snprintf(filename, sizeof(filename), "/vk_pipeline_cache_%04x_%04x.bin", vendor_id, device_id);
  size_t len = strlen(base) + strlen(dir) + strlen(filename) + 1;
  char* path = malloc(len);
  if (!path) {
    return NULL;
  }
  snprintf(path, len, "%s%s%s", base, dir, filename);
  return path;
}

bool fx_vk_ensure_parent_dirs(const char* path) {
  const char* last_slash = strrchr(path, '/');
  if (!last_slash || last_slash == path) {
    return false;
  }
  size_t dir_len = (size_t)(last_slash - path);
  char* dir = malloc(dir_len + 1);
  if (!dir) {
    return false;
  }
  memcpy(dir, path, dir_len);
  dir[dir_len] = '\0';

  for (char* p = dir + 1; *p != '\0'; p++) {
    if (*p == '/') {
      *p = '\0';
      if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        free(dir);
        return false;
      }
      *p = '/';
    }
  }
  bool ok = (mkdir(dir, 0755) == 0 || errno == EEXIST);
  free(dir);
  return ok;
}

static void load_pipeline_cache(struct fx_vk_device* vk, uint32_t vendor_id, uint32_t device_id) {
  vk->pipeline_cache_path = vk->is_software ? NULL : resolve_pipeline_cache_path(vendor_id, device_id);

  void* initial_data = NULL;
  size_t initial_size = 0;

  if (vk->pipeline_cache_path) {
    int fd = open(vk->pipeline_cache_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) {
      struct stat st;
      if (fstat(fd, &st) == 0
          && S_ISREG(st.st_mode)
          && st.st_size > 0
          && (uint64_t)st.st_size <= FX_VK_PIPELINE_CACHE_MAX_SIZE) {
        size_t sz = (size_t)st.st_size;
        uint8_t* buf = malloc(sz);
        if (buf) {
          size_t off = 0;
          while (off < sz) {
            ssize_t n = read(fd, buf + off, sz - off);
            if (n < 0) {
              if (errno == EINTR) {
                continue;
              }
              break;
            }
            if (n == 0) {
              break;
            }
            off += (size_t)n;
          }
          if (off == sz) {
            initial_data = buf;
            initial_size = sz;
          } else {
            free(buf);
          }
        }
      }
      close(fd);
    }
  }

  VkPipelineCacheCreateInfo cache_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
      .initialDataSize = initial_size,
      .pInitialData = initial_data,
  };
  VkResult res = vkCreatePipelineCache(vk->dev, &cache_info, NULL, &vk->pipeline_cache);
  if (res != VK_SUCCESS && initial_data != NULL) {
    wlr_log(WLR_DEBUG, "vkCreatePipelineCache failed with cached data (%d); retrying empty", res);
    cache_info.initialDataSize = 0;
    cache_info.pInitialData = NULL;
    initial_size = 0;
    res = vkCreatePipelineCache(vk->dev, &cache_info, NULL, &vk->pipeline_cache);
  }
  free(initial_data);

  if (res == VK_SUCCESS) {
    vk->pipeline_cache_initial_size = initial_size;
  } else {
    wlr_log(WLR_ERROR, "vkCreatePipelineCache failed: %d (continuing without cache)", res);
    vk->pipeline_cache = VK_NULL_HANDLE;
  }
}

static void save_pipeline_cache(struct fx_vk_device* vk) {
  if (vk->pipeline_cache == VK_NULL_HANDLE || !vk->pipeline_cache_path) {
    return;
  }

  size_t data_size = 0;
  VkResult res = vkGetPipelineCacheData(vk->dev, vk->pipeline_cache, &data_size, NULL);
  if (res != VK_SUCCESS
      || data_size == 0
      || data_size == vk->pipeline_cache_initial_size
      || data_size > FX_VK_PIPELINE_CACHE_MAX_SIZE) {
    return;
  }

  uint8_t* data = malloc(data_size);
  if (!data) {
    return;
  }
  res = vkGetPipelineCacheData(vk->dev, vk->pipeline_cache, &data_size, data);
  if (res != VK_SUCCESS || data_size == 0) {
    free(data);
    return;
  }

  if (!fx_vk_ensure_parent_dirs(vk->pipeline_cache_path)) {
    free(data);
    return;
  }

  size_t tmp_len = strlen(vk->pipeline_cache_path) + sizeof(".tmp.XXXXXX");
  char* tmp_path = malloc(tmp_len);
  if (!tmp_path) {
    free(data);
    return;
  }
  snprintf(tmp_path, tmp_len, "%s.tmp.XXXXXX", vk->pipeline_cache_path);

  int fd = mkostemp(tmp_path, O_CLOEXEC);
  if (fd < 0) {
    free(tmp_path);
    free(data);
    return;
  }

  size_t off = 0;
  bool write_ok = true;
  while (off < data_size) {
    ssize_t n = write(fd, data + off, data_size - off);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) {
        continue;
      }
      write_ok = false;
      break;
    }
    off += (size_t)n;
  }
  if (close(fd) != 0) {
    write_ok = false;
  }

  if (!write_ok || rename(tmp_path, vk->pipeline_cache_path) != 0) {
    unlink(tmp_path);
  }
  free(tmp_path);
  free(data);
}

struct fx_vk_device* fx_vk_device_create(int drm_fd, bool force_software) {
  struct fx_vk_device* vk = calloc(1, sizeof(*vk));
  if (!vk) {
    return NULL;
  }
  vk->drm_fd = -1;
  if (force_software) {
    drm_fd = -1;
  }

  bool force_1_3 = false;
  uint32_t loader_api_version = VK_API_VERSION_1_3;
  uint32_t instance_api_version = fx_vk_caps_negotiate_instance_version(&force_1_3, &loader_api_version);

  VkApplicationInfo app_info = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "umbrielfx",
      .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
      .pEngineName = "umbrielfx-vk",
      .engineVersion = VK_MAKE_VERSION(1, 0, 0),
      .apiVersion = instance_api_version,
  };
  VkInstanceCreateInfo inst_info = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app_info,
  };
  VkResult res = vkCreateInstance(&inst_info, NULL, &vk->instance);
  if (res != VK_SUCCESS) {
    wlr_log(WLR_ERROR, "vkCreateInstance failed: %d", res);
    fx_vk_device_destroy(vk);
    return NULL;
  }

  if (!select_physical_device(vk->instance, drm_fd, force_software, &vk->phdev, &vk->queue_family,
                              &vk->is_software)) {
    fx_vk_device_destroy(vk);
    return NULL;
  }

  // Selection verified this FD against the actual Vulkan physical device.
  if (drm_fd >= 0) {
    vk->drm_fd = fcntl(drm_fd, F_DUPFD_CLOEXEC, 0);
    if (vk->drm_fd < 0) {
      wlr_log_errno(WLR_ERROR, "Failed to duplicate DRM FD");
      fx_vk_device_destroy(vk);
      return NULL;
    }
  }

  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(vk->phdev, &props);
  vk->min_ubo_align = props.limits.minUniformBufferOffsetAlignment;
  vk->min_ssbo_align = props.limits.minStorageBufferOffsetAlignment;
  vk->buffer_image_granularity = props.limits.bufferImageGranularity;
  fx_vk_allocator_init(&vk->allocator);
  vk->timestamp_period = props.limits.timestampPeriod;
  strncpy(vk->device_name, props.deviceName, sizeof(vk->device_name) - 1);
  vk->device_name[sizeof(vk->device_name) - 1] = '\0';
  vkGetPhysicalDeviceMemoryProperties(vk->phdev, &vk->mem_props);

  bool queue_supports_compute = false;
  uint32_t qf_count = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(vk->phdev, &qf_count, NULL);
  if (qf_count > vk->queue_family) {
    VkQueueFamilyProperties* qf_props = calloc(qf_count, sizeof(*qf_props));
    if (qf_props) {
      vkGetPhysicalDeviceQueueFamilyProperties(vk->phdev, &qf_count, qf_props);
      if (qf_count > vk->queue_family) {
        const VkQueueFamilyProperties* queue_props = &qf_props[vk->queue_family];
        vk->timestamp_valid_bits = queue_props->timestampValidBits;
        queue_supports_compute = (queue_props->queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
      }
      free(qf_props);
    }
  }

  uint32_t ext_count = 0;
  vkEnumerateDeviceExtensionProperties(vk->phdev, NULL, &ext_count, NULL);
  VkExtensionProperties* exts = calloc(ext_count, sizeof(*exts));
  if (exts) {
    vkEnumerateDeviceExtensionProperties(vk->phdev, NULL, &ext_count, exts);
  }

  fx_vk_caps_probe(
      vk->phdev, loader_api_version, instance_api_version, force_1_3, exts, ext_count, &vk->caps);

  const char* enabled_exts[16];
  uint32_t enabled_ext_count = 0;

  if (exts && has_device_ext(exts, ext_count, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) {
    enabled_exts[enabled_ext_count++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
  }
  if (exts && has_device_ext(exts, ext_count, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
    enabled_exts[enabled_ext_count++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
    vk->has_external_memory_dma_buf = true;
  }
  if (exts && has_device_ext(exts, ext_count, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME)) {
    enabled_exts[enabled_ext_count++] = VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME;
    vk->has_drm_modifiers = true;
  }
  if (exts && has_device_ext(exts, ext_count, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
    enabled_exts[enabled_ext_count++] = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
    vk->has_external_semaphore_fd = true;
  }
  if (exts && has_device_ext(exts, ext_count, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
    vk->has_physical_device_drm = true;
  }
  if (exts && has_device_ext(exts, ext_count, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
    enabled_exts[enabled_ext_count++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
    vk->has_queue_family_foreign = true;
  }
  if (exts && has_device_ext(exts, ext_count, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
    enabled_exts[enabled_ext_count++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    vk->has_push_descriptor = true;
  }
#ifdef VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME
  bool enable_eds3 = vk->caps.has_extended_dynamic_state3;
  VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
      .extendedDynamicState3ColorBlendEnable = VK_TRUE,
      .extendedDynamicState3ColorBlendEquation = VK_TRUE,
      .extendedDynamicState3ColorWriteMask = VK_TRUE,
  };
  if (enable_eds3) {
    enabled_exts[enabled_ext_count++] = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
  }
#endif
  free(exts);

  VkPhysicalDeviceVulkan12Features supported12 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
  };
  VkPhysicalDeviceFeatures2 features2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = &supported12,
  };
  vkGetPhysicalDeviceFeatures2(vk->phdev, &features2);
  vk->has_host_query_reset = (supported12.hostQueryReset == VK_TRUE);
  vk->has_storage_image_write_without_format =
      (queue_supports_compute && features2.features.shaderStorageImageWriteWithoutFormat == VK_TRUE
       && props.limits.maxComputeWorkGroupInvocations >= 256
       && props.limits.maxComputeWorkGroupSize[0] >= 16
       && props.limits.maxComputeWorkGroupSize[1] >= 16);

  VkPhysicalDeviceVulkan13Features vk13_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
      .synchronization2 = VK_TRUE,
      .dynamicRendering = VK_TRUE,
  };
#ifdef VK_VERSION_1_4
  bool enable_host_image_copy = vk->caps.has_vk_1_4 && vk->caps.has_host_image_copy;
  VkPhysicalDeviceVulkan14Features vk14_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES,
      .pushDescriptor = VK_TRUE,
      .hostImageCopy = enable_host_image_copy ? VK_TRUE : VK_FALSE,
  };
  if (vk->caps.has_vk_1_4) {
    vk13_features.pNext = &vk14_features;
  }
#endif
#ifdef VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME
  if (enable_eds3) {
    eds3_features.pNext = vk13_features.pNext;
    vk13_features.pNext = &eds3_features;
  }
#endif
  VkPhysicalDeviceVulkan12Features vk12_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
      .pNext = &vk13_features,
      .timelineSemaphore = VK_TRUE,
      .hostQueryReset = vk->has_host_query_reset ? VK_TRUE : VK_FALSE,
  };
  VkPhysicalDeviceFeatures2 enabled_features2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = &vk12_features,
      .features = {
          .shaderStorageImageWriteWithoutFormat = vk->has_storage_image_write_without_format ? VK_TRUE : VK_FALSE,
      },
  };

  float queue_prio = 1.0f;
  VkDeviceQueueCreateInfo queue_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = vk->queue_family,
      .queueCount = 1,
      .pQueuePriorities = &queue_prio,
  };
  VkDeviceCreateInfo dev_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &enabled_features2,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = enabled_ext_count,
      .ppEnabledExtensionNames = enabled_exts,
  };
  res = vkCreateDevice(vk->phdev, &dev_info, NULL, &vk->dev);
  if (res != VK_SUCCESS) {
    wlr_log(WLR_ERROR, "vkCreateDevice failed: %d", res);
    fx_vk_device_destroy(vk);
    return NULL;
  }

  vkGetDeviceQueue(vk->dev, vk->queue_family, 0, &vk->queue);

  vk->procs.get_memory_fd_properties =
      (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(vk->dev, "vkGetMemoryFdPropertiesKHR");
  vk->procs.import_semaphore_fd = (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(vk->dev, "vkImportSemaphoreFdKHR");
  vk->procs.get_semaphore_fd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(vk->dev, "vkGetSemaphoreFdKHR");
  vk->procs.get_image_drm_format_modifier_properties = (PFN_vkGetImageDrmFormatModifierPropertiesEXT)
      vkGetDeviceProcAddr(vk->dev, "vkGetImageDrmFormatModifierPropertiesEXT");
  if (vk->has_push_descriptor || vk->caps.has_vk_1_4) {
    vk->procs.cmd_push_descriptor_set =
        (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(vk->dev, "vkCmdPushDescriptorSetKHR");
#ifdef VK_VERSION_1_4
    if (vk->procs.cmd_push_descriptor_set == NULL && vk->caps.has_vk_1_4) {
      vk->procs.cmd_push_descriptor_set =
          (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(vk->dev, "vkCmdPushDescriptorSet");
    }
#endif
    vk->has_push_descriptor = (vk->procs.cmd_push_descriptor_set != NULL);
  }
#ifdef VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME
  if (enable_eds3) {
    vk->procs.cmd_set_color_blend_enable =
        (PFN_vkCmdSetColorBlendEnableEXT)vkGetDeviceProcAddr(vk->dev, "vkCmdSetColorBlendEnableEXT");
    vk->procs.cmd_set_color_blend_equation =
        (PFN_vkCmdSetColorBlendEquationEXT)vkGetDeviceProcAddr(vk->dev, "vkCmdSetColorBlendEquationEXT");
    vk->procs.cmd_set_color_write_mask =
        (PFN_vkCmdSetColorWriteMaskEXT)vkGetDeviceProcAddr(vk->dev, "vkCmdSetColorWriteMaskEXT");
    if (vk->procs.cmd_set_color_blend_enable && vk->procs.cmd_set_color_blend_equation
        && vk->procs.cmd_set_color_write_mask) {
      vk->has_eds3 = true;
    }
  }
#endif
#ifdef VK_VERSION_1_4
  if (enable_host_image_copy) {
    vk->procs.copy_memory_to_image =
        (PFN_vkCopyMemoryToImage)vkGetDeviceProcAddr(vk->dev, "vkCopyMemoryToImage");
    vk->procs.copy_image_to_memory =
        (PFN_vkCopyImageToMemory)vkGetDeviceProcAddr(vk->dev, "vkCopyImageToMemory");
    vk->procs.transition_image_layout =
        (PFN_vkTransitionImageLayout)vkGetDeviceProcAddr(vk->dev, "vkTransitionImageLayout");
    if (vk->procs.copy_memory_to_image && vk->procs.copy_image_to_memory && vk->procs.transition_image_layout) {
      vk->has_host_image_copy = true;
    }
  }
#endif
  vk->caps.has_push_descriptor = vk->has_push_descriptor;
  vk->caps.has_extended_dynamic_state3 = vk->has_eds3;
  vk->caps.has_host_image_copy = vk->has_host_image_copy;
  fx_vk_caps_log_summary(&vk->caps, vk->device_name);

  VkCommandPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      .queueFamilyIndex = vk->queue_family,
  };
  if (vkCreateCommandPool(vk->dev, &pool_info, NULL, &vk->cmd_pool) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }

  VkCommandBufferAllocateInfo oneshot_alloc = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = vk->cmd_pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
  };
  if (vkAllocateCommandBuffers(vk->dev, &oneshot_alloc, &vk->oneshot_cmd) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }
  VkCommandBuffer async_cmds[FX_VK_ASYNC_ONESHOT_SLOTS] = {0};
  VkCommandBufferAllocateInfo async_alloc = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = vk->cmd_pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = FX_VK_ASYNC_ONESHOT_SLOTS,
  };
  if (vkAllocateCommandBuffers(vk->dev, &async_alloc, async_cmds) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }
  for (uint32_t i = 0; i < FX_VK_ASYNC_ONESHOT_SLOTS; i++) {
    vk->async_oneshots[i].cmd = async_cmds[i];
    vk->async_oneshots[i].timeline_val = 0;
  }
  vk->async_oneshot_next = 0;

  VkFenceCreateInfo oneshot_fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (vkCreateFence(vk->dev, &oneshot_fence_info, NULL, &vk->oneshot_fence) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }

  VkSemaphoreTypeCreateInfo timeline_type_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
      .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
      .initialValue = 0,
  };
  VkSemaphoreCreateInfo timeline_sem_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
      .pNext = &timeline_type_info,
  };
  if (vkCreateSemaphore(vk->dev, &timeline_sem_info, NULL, &vk->timeline_sem) != VK_SUCCESS) {
    wlr_log(WLR_ERROR, "vkCreateSemaphore (timeline) failed");
    fx_vk_device_destroy(vk);
    return NULL;
  }
  vk->timeline_value = 0;

  if (!vk->has_push_descriptor) {
    VkDescriptorPoolSize pool_sizes[] = {
        {.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .descriptorCount = 1024},
        {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 4096},
        {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .descriptorCount = 1024},
        {.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 512},
    };
    VkDescriptorPoolCreateInfo dpool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = 512,
        .poolSizeCount = 4,
        .pPoolSizes = pool_sizes,
    };
    if (vkCreateDescriptorPool(vk->dev, &dpool_info, NULL, &vk->desc_pool) != VK_SUCCESS) {
      fx_vk_device_destroy(vk);
      return NULL;
    }
  }

  VkDescriptorType ubo_type =
      vk->has_push_descriptor ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
  VkDescriptorSetLayoutBinding bindings[2 + FX_VK_MAX_SAMPLERS] = {
      {
          .binding = 0,
          .descriptorType = ubo_type,
          .descriptorCount = 1,
          .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
      },
      {
          .binding = 1,
          .descriptorType = ubo_type,
          .descriptorCount = 1,
          .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      },
  };
  for (uint32_t i = 0; i < FX_VK_MAX_SAMPLERS; i++) {
    bindings[2 + i] = (VkDescriptorSetLayoutBinding){
        .binding = 2 + i,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
  }
  VkDescriptorSetLayoutCreateInfo dsl_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = vk->has_push_descriptor ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
      .bindingCount = 2 + FX_VK_MAX_SAMPLERS,
      .pBindings = bindings,
  };
  if (vkCreateDescriptorSetLayout(vk->dev, &dsl_info, NULL, &vk->desc_layout) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }

  VkPipelineLayoutCreateInfo pl_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &vk->desc_layout,
  };
  if (vkCreatePipelineLayout(vk->dev, &pl_info, NULL, &vk->pipe_layout) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }

  VkDescriptorSetLayoutBinding quad_inst_binding = {
      .binding = 0,
      .descriptorType =
          vk->has_push_descriptor ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
  };
  VkDescriptorSetLayoutCreateInfo qidsl_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = vk->has_push_descriptor ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
      .bindingCount = 1,
      .pBindings = &quad_inst_binding,
  };
  if (vkCreateDescriptorSetLayout(vk->dev, &qidsl_info, NULL, &vk->quad_inst_desc_layout) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }

  VkPipelineLayoutCreateInfo qipl_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &vk->quad_inst_desc_layout,
  };
  if (vkCreatePipelineLayout(vk->dev, &qipl_info, NULL, &vk->quad_inst_pipe_layout) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }

  VkDescriptorSetLayoutBinding blur_comp_bindings[2] = {
      {
          .binding = 0,
          .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          .descriptorCount = 1,
          .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      },
      {
          .binding = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
          .descriptorCount = 1,
          .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      },
  };
  VkDescriptorSetLayoutCreateInfo bcdsl_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = vk->has_push_descriptor ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
      .bindingCount = 2,
      .pBindings = blur_comp_bindings,
  };
  if (vkCreateDescriptorSetLayout(vk->dev, &bcdsl_info, NULL, &vk->blur_comp_desc_layout) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }

  VkPushConstantRange blur_comp_pc = {
      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      .offset = 0,
      .size = sizeof(struct vk_blur_comp_push),
  };
  VkPipelineLayoutCreateInfo bcpl_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &vk->blur_comp_desc_layout,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &blur_comp_pc,
  };
  if (vkCreatePipelineLayout(vk->dev, &bcpl_info, NULL, &vk->blur_comp_pipe_layout) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }

  VkSamplerCreateInfo sampler_info = {
      .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_LINEAR,
      .minFilter = VK_FILTER_LINEAR,
      .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  };
  if (vkCreateSampler(vk->dev, &sampler_info, NULL, &vk->sampler_linear) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }
  sampler_info.magFilter = VK_FILTER_NEAREST;
  sampler_info.minFilter = VK_FILTER_NEAREST;
  if (vkCreateSampler(vk->dev, &sampler_info, NULL, &vk->sampler_nearest) != VK_SUCCESS) {
    fx_vk_device_destroy(vk);
    return NULL;
  }

  load_pipeline_cache(vk, props.vendorID, props.deviceID);
  if (!query_supported_formats(vk)) {
    wlr_log(WLR_ERROR, "Failed to build Vulkan output format set");
    fx_vk_device_destroy(vk);
    return NULL;
  }

  wlr_log(
      WLR_INFO,
      "Initialized Vulkan %u.%u device: %s (software=%d, drm_mods=%d, push_desc=%d, host_img_copy=%d, eds3=%d, pipe_cache=%d)",
      VK_API_VERSION_MAJOR(vk->caps.effective_api_version), VK_API_VERSION_MINOR(vk->caps.effective_api_version),
      props.deviceName, vk->is_software, vk->has_drm_modifiers, vk->has_push_descriptor, vk->has_host_image_copy,
      vk->has_eds3, vk->pipeline_cache != VK_NULL_HANDLE
  );
  return vk;
}

void fx_vk_device_destroy(struct fx_vk_device* vk) {
  if (!vk) {
    return;
  }
  if (vk->shaderc_opts) {
    shaderc_compile_options_release((shaderc_compile_options_t)vk->shaderc_opts);
    vk->shaderc_opts = NULL;
  }
  if (vk->shaderc_compiler) {
    shaderc_compiler_release((shaderc_compiler_t)vk->shaderc_compiler);
    vk->shaderc_compiler = NULL;
  }
  if (vk->dev != VK_NULL_HANDLE) {
    uint64_t pending_timeline = 0;
    for (uint32_t i = 0; i < vk->staging_pool_count; i++) {
      if (vk->staging_pool[i].retire_timeline > pending_timeline) {
        pending_timeline = vk->staging_pool[i].retire_timeline;
      }
    }
    for (uint32_t i = 0; i < FX_VK_ASYNC_ONESHOT_SLOTS; i++) {
      if (vk->async_oneshots[i].timeline_val > pending_timeline) {
        pending_timeline = vk->async_oneshots[i].timeline_val;
      }
    }
    if (pending_timeline != 0 && vk->timeline_sem != VK_NULL_HANDLE) {
      fx_vk_wait_timeline(vk, pending_timeline);
    }
    vkDeviceWaitIdle(vk->dev);
    save_pipeline_cache(vk);
    if (vk->pipeline_cache) {
      vkDestroyPipelineCache(vk->dev, vk->pipeline_cache, NULL);
    }
    if (vk->sampler_linear) {
      vkDestroySampler(vk->dev, vk->sampler_linear, NULL);
    }
    if (vk->sampler_nearest) {
      vkDestroySampler(vk->dev, vk->sampler_nearest, NULL);
    }
    if (vk->blur_comp_pipe_layout) {
      vkDestroyPipelineLayout(vk->dev, vk->blur_comp_pipe_layout, NULL);
    }
    if (vk->blur_comp_desc_layout) {
      vkDestroyDescriptorSetLayout(vk->dev, vk->blur_comp_desc_layout, NULL);
    }
    if (vk->quad_inst_pipe_layout) {
      vkDestroyPipelineLayout(vk->dev, vk->quad_inst_pipe_layout, NULL);
    }
    if (vk->quad_inst_desc_layout) {
      vkDestroyDescriptorSetLayout(vk->dev, vk->quad_inst_desc_layout, NULL);
    }
    if (vk->pipe_layout) {
      vkDestroyPipelineLayout(vk->dev, vk->pipe_layout, NULL);
    }
    if (vk->desc_layout) {
      vkDestroyDescriptorSetLayout(vk->dev, vk->desc_layout, NULL);
    }
    if (vk->desc_pool) {
      vkDestroyDescriptorPool(vk->dev, vk->desc_pool, NULL);
    }
    for (uint32_t i = 0; i < vk->staging_pool_count; i++) {
      struct fx_vk_staging_slot* slot = &vk->staging_pool[i];
      if (slot->mapped && slot->mem) {
        vkUnmapMemory(vk->dev, slot->mem);
        slot->mapped = NULL;
      }
      if (slot->buf) {
        vkDestroyBuffer(vk->dev, slot->buf, NULL);
        slot->buf = VK_NULL_HANDLE;
      }
      if (slot->mem) {
        vkFreeMemory(vk->dev, slot->mem, NULL);
        slot->mem = VK_NULL_HANDLE;
      }
      slot->size = 0;
      slot->offset = 0;
      slot->retire_timeline = 0;
      slot->in_use = false;
    }
    vk->staging_pool_count = 0;
    vk->staging_pool_bytes = 0;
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
    vk->readback_in_use = false;
    for (uint32_t i = 0; i < FX_VK_ASYNC_ONESHOT_SLOTS; i++) {
      vk->async_oneshots[i].cmd = VK_NULL_HANDLE;
      vk->async_oneshots[i].timeline_val = 0;
    }
    if (vk->timeline_sem) {
      vkDestroySemaphore(vk->dev, vk->timeline_sem, NULL);
    }
    fx_vk_allocator_destroy(vk);
    if (vk->oneshot_fence) {
      vkDestroyFence(vk->dev, vk->oneshot_fence, NULL);
    }
    if (vk->cmd_pool) {
      vkDestroyCommandPool(vk->dev, vk->cmd_pool, NULL);
    }
    vkDestroyDevice(vk->dev, NULL);
  }
  free(vk->pipeline_cache_path);
  vk->pipeline_cache_path = NULL;
  if (vk->instance != VK_NULL_HANDLE) {
    vkDestroyInstance(vk->instance, NULL);
  }
  if (vk->drm_fd >= 0) {
    close(vk->drm_fd);
  }
  wlr_drm_format_set_finish(&vk->shm_formats);
  wlr_drm_format_set_finish(&vk->dmabuf_texture_formats);
  wlr_drm_format_set_finish(&vk->dmabuf_render_formats);
  wlr_drm_format_set_finish(&vk->data_ptr_render_formats);
  wlr_drm_format_set_finish(&vk->readback_formats);
  wlr_drm_format_set_finish(&vk->output_formats);
  free(vk);
}

bool fx_vk_create_buffer(
    struct fx_vk_device* vk, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
    VkBuffer* out_buf, VkDeviceMemory* out_mem, void** out_mapped
) {
  VkBufferCreateInfo buf_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = size,
      .usage = usage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
  };
  if (vkCreateBuffer(vk->dev, &buf_info, NULL, out_buf) != VK_SUCCESS) {
    return false;
  }
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(vk->dev, *out_buf, &req);
  uint32_t mem_type = fx_vk_find_memory_type(vk, req.memoryTypeBits, properties);
  if (mem_type == UINT32_MAX) {
    vkDestroyBuffer(vk->dev, *out_buf, NULL);
    *out_buf = VK_NULL_HANDLE;
    return false;
  }
  VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = mem_type,
  };
  if (vkAllocateMemory(vk->dev, &alloc_info, NULL, out_mem) != VK_SUCCESS) {
    vkDestroyBuffer(vk->dev, *out_buf, NULL);
    *out_buf = VK_NULL_HANDLE;
    return false;
  }
  if (vkBindBufferMemory(vk->dev, *out_buf, *out_mem, 0) != VK_SUCCESS) {
    vkFreeMemory(vk->dev, *out_mem, NULL);
    vkDestroyBuffer(vk->dev, *out_buf, NULL);
    *out_mem = VK_NULL_HANDLE;
    *out_buf = VK_NULL_HANDLE;
    return false;
  }
  if (out_mapped) {
    if (vkMapMemory(vk->dev, *out_mem, 0, size, 0, out_mapped) != VK_SUCCESS) {
      vkFreeMemory(vk->dev, *out_mem, NULL);
      vkDestroyBuffer(vk->dev, *out_buf, NULL);
      *out_mem = VK_NULL_HANDLE;
      *out_buf = VK_NULL_HANDLE;
      return false;
    }
  }
  return true;
}

VkCommandBuffer fx_vk_begin_oneshot(struct fx_vk_device* vk) {
  VkCommandBufferBeginInfo begin_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
  };
  if (!vk->oneshot_in_use && vk->oneshot_cmd != VK_NULL_HANDLE && vk->oneshot_fence != VK_NULL_HANDLE) {
    if (vkResetCommandBuffer(vk->oneshot_cmd, 0) != VK_SUCCESS) {
      return VK_NULL_HANDLE;
    }
    if (vkBeginCommandBuffer(vk->oneshot_cmd, &begin_info) != VK_SUCCESS) {
      return VK_NULL_HANDLE;
    }
    vk->oneshot_in_use = true;
    return vk->oneshot_cmd;
  }
  VkCommandBufferAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = vk->cmd_pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
  };
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  if (vkAllocateCommandBuffers(vk->dev, &alloc_info, &cmd) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  if (vkBeginCommandBuffer(cmd, &begin_info) != VK_SUCCESS) {
    vkFreeCommandBuffers(vk->dev, vk->cmd_pool, 1, &cmd);
    return VK_NULL_HANDLE;
  }
  return cmd;
}

bool fx_vk_end_oneshot(struct fx_vk_device* vk, VkCommandBuffer cmd) {
  bool pooled = (cmd == vk->oneshot_cmd && vk->oneshot_in_use);
  VkResult res = vkEndCommandBuffer(cmd);
  if (res != VK_SUCCESS) {
    wlr_log(WLR_ERROR, "fx_vk_end_oneshot: vkEndCommandBuffer failed: %d", res);
    if (pooled) {
      vk->oneshot_in_use = false;
    } else {
      vkFreeCommandBuffers(vk->dev, vk->cmd_pool, 1, &cmd);
    }
    return false;
  }
  VkCommandBufferSubmitInfo cmd_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
      .commandBuffer = cmd,
  };
  VkSubmitInfo2 submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
      .commandBufferInfoCount = 1,
      .pCommandBufferInfos = &cmd_info,
  };
  bool ok = false;
  if (pooled) {
    res = vkResetFences(vk->dev, 1, &vk->oneshot_fence);
    if (res == VK_SUCCESS) {
      res = vkQueueSubmit2(vk->queue, 1, &submit, vk->oneshot_fence);
      if (res == VK_SUCCESS) {
        res = vkWaitForFences(vk->dev, 1, &vk->oneshot_fence, VK_TRUE, UINT64_MAX);
        if (res == VK_SUCCESS) {
          ok = true;
        } else {
          wlr_log(WLR_ERROR, "fx_vk_end_oneshot: vkWaitForFences failed: %d", res);
        }
      } else {
        wlr_log(WLR_ERROR, "fx_vk_end_oneshot: vkQueueSubmit2 failed: %d", res);
      }
    } else {
      wlr_log(WLR_ERROR, "fx_vk_end_oneshot: vkResetFences failed: %d", res);
    }
    vk->oneshot_in_use = false;
    return ok;
  }
  VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence = VK_NULL_HANDLE;
  res = vkCreateFence(vk->dev, &fence_info, NULL, &fence);
  if (res == VK_SUCCESS) {
    res = vkQueueSubmit2(vk->queue, 1, &submit, fence);
    if (res == VK_SUCCESS) {
      res = vkWaitForFences(vk->dev, 1, &fence, VK_TRUE, UINT64_MAX);
      if (res == VK_SUCCESS) {
        ok = true;
      } else {
        wlr_log(WLR_ERROR, "fx_vk_end_oneshot: vkWaitForFences failed: %d", res);
      }
    } else {
      wlr_log(WLR_ERROR, "fx_vk_end_oneshot: vkQueueSubmit2 failed: %d", res);
    }
    vkDestroyFence(vk->dev, fence, NULL);
  } else {
    wlr_log(WLR_ERROR, "fx_vk_end_oneshot: vkCreateFence failed: %d", res);
  }
  vkFreeCommandBuffers(vk->dev, vk->cmd_pool, 1, &cmd);
  return ok;
}

VkCommandBuffer fx_vk_begin_oneshot_async(struct fx_vk_device* vk, uint32_t* out_slot) {
  if (vk == NULL || out_slot == NULL || vk->timeline_sem == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  uint32_t idx = vk->async_oneshot_next;
  struct fx_vk_async_oneshot* slot = &vk->async_oneshots[idx];
  if (slot->cmd == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  if (slot->timeline_val != 0) {
    if (fx_vk_wait_timeline(vk, slot->timeline_val) != VK_SUCCESS) {
      return VK_NULL_HANDLE;
    }
    slot->timeline_val = 0;
  }
  if (vkResetCommandBuffer(slot->cmd, 0) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  VkCommandBufferBeginInfo begin_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
  };
  if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  vk->async_oneshot_next = (idx + 1) % FX_VK_ASYNC_ONESHOT_SLOTS;
  *out_slot = idx;
  return slot->cmd;
}

VkResult
fx_vk_end_oneshot_async(struct fx_vk_device* vk, VkCommandBuffer cmd, uint32_t slot_idx, uint64_t* out_timeline) {
  if (vk == NULL
      || cmd == VK_NULL_HANDLE
      || slot_idx >= FX_VK_ASYNC_ONESHOT_SLOTS
      || vk->timeline_sem == VK_NULL_HANDLE) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkResult res = vkEndCommandBuffer(cmd);
  if (res != VK_SUCCESS) {
    wlr_log(WLR_ERROR, "fx_vk_end_oneshot_async: vkEndCommandBuffer failed: %d", res);
    return res;
  }
  uint64_t val = ++vk->timeline_value;
  VkSemaphoreSubmitInfo signal_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
      .semaphore = vk->timeline_sem,
      .value = val,
      .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
  };
  VkCommandBufferSubmitInfo cmd_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
      .commandBuffer = cmd,
  };
  VkSubmitInfo2 submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
      .commandBufferInfoCount = 1,
      .pCommandBufferInfos = &cmd_info,
      .signalSemaphoreInfoCount = 1,
      .pSignalSemaphoreInfos = &signal_info,
  };
  res = vkQueueSubmit2(vk->queue, 1, &submit, VK_NULL_HANDLE);
  if (res != VK_SUCCESS) {
    vk->timeline_value--;
    wlr_log(WLR_ERROR, "fx_vk_end_oneshot_async: vkQueueSubmit2 failed: %d", res);
    return res;
  }
  vk->async_oneshots[slot_idx].timeline_val = val;
  if (out_timeline != NULL) {
    *out_timeline = val;
  }
  return VK_SUCCESS;
}

VkResult fx_vk_wait_timeline(struct fx_vk_device* vk, uint64_t value) {
  if (value == 0) {
    return VK_SUCCESS;
  }
  if (vk == NULL || vk->dev == VK_NULL_HANDLE || vk->timeline_sem == VK_NULL_HANDLE) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint64_t completed = 0;
  VkResult res = vkGetSemaphoreCounterValue(vk->dev, vk->timeline_sem, &completed);
  if (res == VK_SUCCESS && completed >= value) {
    return VK_SUCCESS;
  }
  if (res == VK_ERROR_DEVICE_LOST) {
    wlr_log(WLR_ERROR, "fx_vk_wait_timeline: device lost querying counter value");
    return res;
  }
  VkSemaphoreWaitInfo wait_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
      .semaphoreCount = 1,
      .pSemaphores = &vk->timeline_sem,
      .pValues = &value,
  };
  res = vkWaitSemaphores(vk->dev, &wait_info, UINT64_MAX);
  if (res != VK_SUCCESS) {
    wlr_log(WLR_ERROR, "fx_vk_wait_timeline: vkWaitSemaphores(%llu) failed: %d", (unsigned long long)value, res);
    return res;
  }
  return VK_SUCCESS;
}

void fx_vk_cmd_transition_image_queue(
    VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
    VkAccessFlags2 dst_access, uint32_t src_queue_family, uint32_t dst_queue_family, VkImageAspectFlags aspect
) {
  bool qf_transfer = (src_queue_family != dst_queue_family);
  if (old_layout == new_layout && !qf_transfer && src_access == 0 && dst_access == 0) {
    return;
  }
  VkImageMemoryBarrier2 barrier = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .srcStageMask = src_stage,
      .srcAccessMask = src_access,
      .dstStageMask = dst_stage,
      .dstAccessMask = dst_access,
      .oldLayout = old_layout,
      .newLayout = new_layout,
      .srcQueueFamilyIndex = src_queue_family,
      .dstQueueFamilyIndex = dst_queue_family,
      .image = image,
      .subresourceRange = {
          .aspectMask = aspect,
          .baseMipLevel = 0,
          .levelCount = 1,
          .baseArrayLayer = 0,
          .layerCount = 1,
      },
  };
  VkDependencyInfo dep = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .imageMemoryBarrierCount = 1,
      .pImageMemoryBarriers = &barrier,
  };
  vkCmdPipelineBarrier2(cmd, &dep);
}

void fx_vk_cmd_transition_image(
    VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
    VkAccessFlags2 dst_access, VkImageAspectFlags aspect
) {
  fx_vk_cmd_transition_image_queue(
      cmd, image, old_layout, new_layout, src_stage, src_access, dst_stage, dst_access, VK_QUEUE_FAMILY_IGNORED,
      VK_QUEUE_FAMILY_IGNORED, aspect
  );
}
