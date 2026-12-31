#include "render/vk/vk_caps.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/util/log.h>

static bool env_flag_enabled(const char* name) {
  const char* val = getenv(name);
  return val != NULL && val[0] != '\0' && strcmp(val, "0") != 0;
}

static bool has_ext(const VkExtensionProperties* exts, uint32_t count, const char* name) {
  if (!exts) {
    return false;
  }
  for (uint32_t i = 0; i < count; i++) {
    if (strcmp(exts[i].extensionName, name) == 0) {
      return true;
    }
  }
  return false;
}

uint32_t fx_vk_caps_negotiate_instance_version(bool* out_force_1_3, uint32_t* out_loader_version) {
  bool force_1_3 = env_flag_enabled("UMBRIELFX_VK_FORCE_1_3");
  uint32_t loader_version = VK_API_VERSION_1_0;
  if (vkEnumerateInstanceVersion(&loader_version) != VK_SUCCESS) {
    loader_version = VK_API_VERSION_1_3;
  }

  uint32_t target = VK_API_VERSION_1_3;
#ifdef VK_VERSION_1_4
  if (!force_1_3 && loader_version >= VK_API_VERSION_1_4) {
    target = VK_API_VERSION_1_4;
  }
#endif

  if (out_force_1_3) {
    *out_force_1_3 = force_1_3;
  }
  if (out_loader_version) {
    *out_loader_version = loader_version;
  }
  return target;
}

void fx_vk_caps_probe(
    VkPhysicalDevice phdev, uint32_t loader_api_version, uint32_t instance_api_version, bool force_1_3,
    const VkExtensionProperties* exts, uint32_t ext_count, struct fx_vk_caps* out_caps
) {
  memset(out_caps, 0, sizeof(*out_caps));
  out_caps->loader_api_version = loader_api_version;
  out_caps->instance_api_version = instance_api_version;
  out_caps->force_1_3 = force_1_3;

  VkPhysicalDeviceDriverProperties driver_props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
  };
  VkPhysicalDeviceProperties2 props2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
      .pNext = &driver_props,
  };
  vkGetPhysicalDeviceProperties2(phdev, &props2);

  out_caps->device_api_version = props2.properties.apiVersion;
  out_caps->vendor_id = props2.properties.vendorID;
  out_caps->device_id = props2.properties.deviceID;
  out_caps->device_type = props2.properties.deviceType;
  out_caps->driver_id = driver_props.driverID;
  snprintf(out_caps->driver_name, sizeof(out_caps->driver_name), "%s", driver_props.driverName);
  snprintf(out_caps->driver_info, sizeof(out_caps->driver_info), "%s", driver_props.driverInfo);
  out_caps->conformance_version = driver_props.conformanceVersion;

  uint32_t effective = instance_api_version < out_caps->device_api_version
      ? instance_api_version
      : out_caps->device_api_version;
  if (force_1_3 && effective > VK_API_VERSION_1_3) {
    effective = VK_API_VERSION_1_3;
  }
  out_caps->effective_api_version = effective;

#ifdef VK_VERSION_1_4
  out_caps->has_vk_1_4 = (!force_1_3 && effective >= VK_API_VERSION_1_4);
#else
  out_caps->has_vk_1_4 = false;
#endif

  out_caps->has_push_descriptor =
      out_caps->has_vk_1_4 || has_ext(exts, ext_count, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);

  if (force_1_3) {
    return;
  }

#ifdef VK_VERSION_1_4
  if (out_caps->has_vk_1_4) {
    VkPhysicalDeviceVulkan14Features vk14_feats = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES,
    };
    VkPhysicalDeviceFeatures2 feats2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &vk14_feats,
    };
    vkGetPhysicalDeviceFeatures2(phdev, &feats2);
    out_caps->has_dynamic_rendering_local_read = (vk14_feats.dynamicRenderingLocalRead == VK_TRUE);
    out_caps->has_maintenance5 = (vk14_feats.maintenance5 == VK_TRUE);
    out_caps->has_maintenance6 = (vk14_feats.maintenance6 == VK_TRUE);
    if (vk14_feats.hostImageCopy == VK_TRUE) {
      VkPhysicalDeviceVulkan14Properties vk14_props = {
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES,
      };
      VkPhysicalDeviceProperties2 props2_14 = {
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
          .pNext = &vk14_props,
      };
      vkGetPhysicalDeviceProperties2(phdev, &props2_14);
      VkImageLayout* src_layouts =
          vk14_props.copySrcLayoutCount ? calloc(vk14_props.copySrcLayoutCount, sizeof(*src_layouts)) : NULL;
      VkImageLayout* dst_layouts =
          vk14_props.copyDstLayoutCount ? calloc(vk14_props.copyDstLayoutCount, sizeof(*dst_layouts)) : NULL;
      if (src_layouts && dst_layouts) {
        vk14_props.pCopySrcLayouts = src_layouts;
        vk14_props.pCopyDstLayouts = dst_layouts;
        vkGetPhysicalDeviceProperties2(phdev, &props2_14);
        bool src_ok = false;
        bool dst_ok = false;
        for (uint32_t i = 0; i < vk14_props.copySrcLayoutCount; i++) {
          if (src_layouts[i] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            src_ok = true;
            break;
          }
        }
        for (uint32_t i = 0; i < vk14_props.copyDstLayoutCount; i++) {
          if (dst_layouts[i] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            dst_ok = true;
            break;
          }
        }
        out_caps->has_host_image_copy = src_ok && dst_ok;
      }
      free(src_layouts);
      free(dst_layouts);
    }
  }
#endif

#ifdef VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME
  if (has_ext(exts, ext_count, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME)) {
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT supported_eds3 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
    };
    VkPhysicalDeviceFeatures2 eds3_query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &supported_eds3,
    };
    vkGetPhysicalDeviceFeatures2(phdev, &eds3_query);
    out_caps->has_extended_dynamic_state3 =
        (supported_eds3.extendedDynamicState3ColorBlendEnable == VK_TRUE
         && supported_eds3.extendedDynamicState3ColorBlendEquation == VK_TRUE
         && supported_eds3.extendedDynamicState3ColorWriteMask == VK_TRUE);
  }
#endif
#ifdef VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME
  out_caps->has_descriptor_buffer = has_ext(exts, ext_count, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME);
#endif
#ifdef VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME
  out_caps->has_graphics_pipeline_library = has_ext(exts, ext_count, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
#endif
#ifdef VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME
  out_caps->has_memory_priority = has_ext(exts, ext_count, VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
#endif
#ifdef VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME
  out_caps->has_pageable_device_local_memory =
      has_ext(exts, ext_count, VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME);
#endif
}

const char* fx_vk_driver_id_name(VkDriverId driver_id) {
  switch (driver_id) {
  case VK_DRIVER_ID_MESA_RADV:
    return "radv";
  case VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA:
    return "anv";
  case VK_DRIVER_ID_NVIDIA_PROPRIETARY:
    return "nvidia";
#if defined(VK_HEADER_VERSION) && VK_HEADER_VERSION >= 268
  case VK_DRIVER_ID_MESA_NVK:
    return "nvk";
#endif
  case VK_DRIVER_ID_MESA_LLVMPIPE:
    return "lavapipe";
  case VK_DRIVER_ID_MESA_TURNIP:
    return "turnip";
  case VK_DRIVER_ID_AMD_PROPRIETARY:
    return "amdvlk-pro";
  case VK_DRIVER_ID_AMD_OPEN_SOURCE:
    return "amdvlk";
  default:
    return "unknown";
  }
}

void fx_vk_caps_log_summary(const struct fx_vk_caps* caps, const char* device_name) {
  char cap_list[256] = "";
  size_t pos = 0;

  const struct {
    const char* name;
    bool present;
  } items[] = {
      {"vk1.4", caps->has_vk_1_4},
      {"push_desc", caps->has_push_descriptor},
      {"host_img_copy", caps->has_host_image_copy},
      {"dyn_local_read", caps->has_dynamic_rendering_local_read},
      {"maint5", caps->has_maintenance5},
      {"maint6", caps->has_maintenance6},
      {"eds3", caps->has_extended_dynamic_state3},
      {"desc_buf", caps->has_descriptor_buffer},
      {"gpl", caps->has_graphics_pipeline_library},
      {"mem_prio", caps->has_memory_priority},
      {"pageable_mem", caps->has_pageable_device_local_memory},
  };

  for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
    if (!items[i].present) {
      continue;
    }
    int n = snprintf(cap_list + pos, sizeof(cap_list) - pos, "%s%s", pos > 0 ? "," : "", items[i].name);
    if (n > 0 && (size_t)n < sizeof(cap_list) - pos) {
      pos += (size_t)n;
    }
  }

  wlr_log(
      WLR_INFO,
      "Vulkan device: %s (vendor=0x%04x device=0x%04x driver=%s [%s] api=%u.%u.%u%s caps=[%s])",
      device_name ? device_name : "unknown",
      caps->vendor_id,
      caps->device_id,
      fx_vk_driver_id_name(caps->driver_id),
      caps->driver_info[0] ? caps->driver_info : caps->driver_name,
      VK_API_VERSION_MAJOR(caps->effective_api_version),
      VK_API_VERSION_MINOR(caps->effective_api_version),
      VK_API_VERSION_PATCH(caps->effective_api_version),
      caps->force_1_3 ? " force_1_3" : "",
      pos > 0 ? cap_list : "none"
  );
}
