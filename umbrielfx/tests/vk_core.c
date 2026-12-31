#include "render/vk/vk_device.h"
#include "render/vk/vk_image.h"
#include "render/vk/vk_pipeline.h"
#include "umbrielfx/render/fx_renderer/fx_renderer.h"

#include <drm_fourcc.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char* test_vert_glsl =
    "#version 450\n"
    "layout(set = 0, binding = 0, std140) uniform VertUBO { mat4 proj; mat4 tex_proj; };\n"
    "layout(location = 0) out vec2 v_texcoord;\n"
    "void main() {\n"
    "  const vec2 verts[4] = vec2[](vec2(1,0), vec2(0,0), vec2(1,1), vec2(0,1));\n"
    "  vec2 p = verts[gl_VertexIndex];\n"
    "  v_texcoord = p;\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char* test_frag_glsl =
    "#version 450\n"
    "layout(location = 0) in vec2 v_texcoord;\n"
    "layout(location = 0) out vec4 out_color;\n"
    "layout(set = 0, binding = 1, std140) uniform FragUBO { vec4 color; };\n"
    "void main() {\n"
    "  out_color = color;\n"
    "}\n";

int main(void) {
  int unrelated_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
  if (unrelated_fd < 0) {
    perror("open /dev/null");
    return 1;
  }
  struct wlr_renderer* strict_renderer = fx_renderer_create_with_drm_fd_gbm(unrelated_fd);
  close(unrelated_fd);
  if (strict_renderer != NULL) {
    fprintf(stderr, "FAIL: strict renderer falls back when the requested DRM device does not match\n");
    wlr_renderer_destroy(strict_renderer);
    return 1;
  }

  struct fx_vk_device* vk = fx_vk_device_create(-1, false);
  if (!vk) {
    fprintf(stderr, "FAIL: fx_vk_device_create(-1, false)\n");
    return 1;
  }

  // 1. Test 2D image creation, SHM upload, and readback
  struct fx_vk_image img = {0};
  if (!fx_vk_image_create_2d(
          vk, 4, 4, DRM_FORMAT_ABGR8888,
          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
          &img)) {
    fprintf(stderr, "FAIL: fx_vk_image_create_2d\n");
    fx_vk_device_destroy(vk);
    return 1;
  }

  uint32_t src_pixels[16];
  for (int i = 0; i < 16; i++) {
    src_pixels[i] = 0xFF112233u + (uint32_t)i;
  }
  if (!fx_vk_image_upload_shm(&img, src_pixels, 16, 0, 0, 4, 4)) {
    fprintf(stderr, "FAIL: fx_vk_image_upload_shm\n");
    fx_vk_image_destroy(&img);
    fx_vk_device_destroy(vk);
    return 1;
  }

  uint32_t dst_pixels[16] = {0};
  if (!fx_vk_image_readback(&img, dst_pixels, 16, 0, 0, 4, 4)) {
    fprintf(stderr, "FAIL: fx_vk_image_readback\n");
    fx_vk_image_destroy(&img);
    fx_vk_device_destroy(vk);
    return 1;
  }
  if (memcmp(src_pixels, dst_pixels, sizeof(src_pixels)) != 0) {
    fprintf(stderr, "FAIL: pixel mismatch after upload+readback (got 0x%08x, expected 0x%08x)\n",
            dst_pixels[0], src_pixels[0]);
    fx_vk_image_destroy(&img);
    fx_vk_device_destroy(vk);
    return 1;
  }
  fx_vk_image_destroy(&img);

  // 2. Test 3D LUT creation (HDR/ICC parity)
  float lut_data[2 * 2 * 2 * 3];
  for (int i = 0; i < 24; i++) lut_data[i] = (float)i / 24.0f;
  struct fx_vk_image lut3d = {0};
  if (!fx_vk_image_create_lut_3d(vk, 2, lut_data, &lut3d)) {
    fprintf(stderr, "FAIL: fx_vk_image_create_lut_3d\n");
    fx_vk_device_destroy(vk);
    return 1;
  }
  fx_vk_image_destroy(&lut3d);

  // 3. Test shaderc runtime GLSL -> SPIR-V -> Vulkan 1.3 dynamic rendering pipeline
  VkShaderModule vert = fx_vk_compile_glsl_to_module(vk, test_vert_glsl, true, "test.vert");
  VkShaderModule frag = fx_vk_compile_glsl_to_module(vk, test_frag_glsl, false, "test.frag");
  if (vert == VK_NULL_HANDLE || frag == VK_NULL_HANDLE) {
    fprintf(stderr, "FAIL: fx_vk_compile_glsl_to_module\n");
    if (vert) vkDestroyShaderModule(vk->dev, vert, NULL);
    if (frag) vkDestroyShaderModule(vk->dev, frag, NULL);
    fx_vk_device_destroy(vk);
    return 1;
  }
  VkPipeline pipe = fx_vk_create_graphics_pipeline(
      vk, vert, frag, VK_FORMAT_R8G8B8A8_UNORM, FX_VK_BLEND_PREMULTIPLIED
  );
  vkDestroyShaderModule(vk->dev, vert, NULL);
  vkDestroyShaderModule(vk->dev, frag, NULL);
  if (pipe == VK_NULL_HANDLE) {
    fprintf(stderr, "FAIL: fx_vk_create_graphics_pipeline\n");
    fx_vk_device_destroy(vk);
    return 1;
  }
  vkDestroyPipeline(vk->dev, pipe, NULL);

  // 4. Test UBO ring buffer
  struct fx_vk_ubo_ring ring = {0};
  if (!fx_vk_ubo_ring_init(&ring, vk, 65536)) {
    fprintf(stderr, "FAIL: fx_vk_ubo_ring_init\n");
    fx_vk_device_destroy(vk);
    return 1;
  }
  float dummy[4] = {1, 0, 0, 1};
  uint32_t off1 = fx_vk_ubo_ring_push(&ring, dummy, sizeof(dummy));
  uint32_t off2 = fx_vk_ubo_ring_push(&ring, dummy, sizeof(dummy));
  if (off1 != 0 || off2 == UINT32_MAX || off2 < sizeof(dummy)) {
    fprintf(stderr, "FAIL: fx_vk_ubo_ring_push (%u, %u)\n", off1, off2);
    fx_vk_ubo_ring_destroy(&ring);
    fx_vk_device_destroy(vk);
    return 1;
  }
  fx_vk_ubo_ring_destroy(&ring);

  // 5. Test hardware & capability detector (1.3/1.4 + UMBRIELFX_VK_FORCE_1_3 fallback)
  if (vk->caps.loader_api_version < VK_API_VERSION_1_3 || vk->caps.effective_api_version < VK_API_VERSION_1_3
      || vk->caps.vendor_id == 0 || vk->caps.driver_name[0] == '\0') {
    fprintf(
        stderr,
        "FAIL: caps probe invalid (loader=0x%x effective=0x%x vendor=0x%x driver=%s)\n",
        vk->caps.loader_api_version,
        vk->caps.effective_api_version,
        vk->caps.vendor_id,
        vk->caps.driver_name
    );
    fx_vk_device_destroy(vk);
    return 1;
  }
  fx_vk_device_destroy(vk);

  const char* prev_force = getenv("UMBRIELFX_VK_FORCE_1_3");
  char* saved_force = prev_force ? strdup(prev_force) : NULL;
  setenv("UMBRIELFX_VK_FORCE_1_3", "1", 1);
  struct fx_vk_device* vk13 = fx_vk_device_create(-1, false);
  if (saved_force) {
    setenv("UMBRIELFX_VK_FORCE_1_3", saved_force, 1);
    free(saved_force);
  } else {
    unsetenv("UMBRIELFX_VK_FORCE_1_3");
  }
  if (!vk13) {
    fprintf(stderr, "FAIL: fx_vk_device_create with UMBRIELFX_VK_FORCE_1_3=1\n");
    return 1;
  }
  if (!vk13->caps.force_1_3 || vk13->caps.effective_api_version != VK_API_VERSION_1_3 || vk13->caps.has_vk_1_4
      || vk13->caps.has_host_image_copy || vk13->caps.has_extended_dynamic_state3 || vk13->caps.has_descriptor_buffer) {
    fprintf(
        stderr,
        "FAIL: UMBRIELFX_VK_FORCE_1_3=1 did not clamp to 1.3 (force=%d eff=0x%x vk14=%d)\n",
        vk13->caps.force_1_3,
        vk13->caps.effective_api_version,
        vk13->caps.has_vk_1_4
    );
    fx_vk_device_destroy(vk13);
    return 1;
  }
  fx_vk_device_destroy(vk13);

  printf("PASS: vk_core (device, 2D upload/readback, 3D LUT, shaderc+pipeline, UBO ring, caps)\n");
  return 0;
}
