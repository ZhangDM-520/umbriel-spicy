#ifndef UMBRIELFX_VK_CAPS_H
#define UMBRIELFX_VK_CAPS_H

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

struct fx_vk_caps {
  uint32_t loader_api_version;
  uint32_t instance_api_version;
  uint32_t device_api_version;
  uint32_t effective_api_version;
  bool force_1_3;

  uint32_t vendor_id;
  uint32_t device_id;
  VkPhysicalDeviceType device_type;
  VkDriverId driver_id;
  char driver_name[VK_MAX_DRIVER_NAME_SIZE];
  char driver_info[VK_MAX_DRIVER_INFO_SIZE];
  VkConformanceVersion conformance_version;

  bool has_vk_1_4;
  bool has_push_descriptor;
  bool has_host_image_copy;
  bool has_dynamic_rendering_local_read;
  bool has_maintenance5;
  bool has_maintenance6;
  bool has_extended_dynamic_state3;
  bool has_descriptor_buffer;
  bool has_graphics_pipeline_library;
  bool has_memory_priority;
  bool has_pageable_device_local_memory;
};

uint32_t fx_vk_caps_negotiate_instance_version(bool* out_force_1_3, uint32_t* out_loader_version);

void fx_vk_caps_probe(
    VkPhysicalDevice phdev, uint32_t loader_api_version, uint32_t instance_api_version, bool force_1_3,
    const VkExtensionProperties* exts, uint32_t ext_count, struct fx_vk_caps* out_caps
);

const char* fx_vk_driver_id_name(VkDriverId driver_id);
void fx_vk_caps_log_summary(const struct fx_vk_caps* caps, const char* device_name);

#endif
