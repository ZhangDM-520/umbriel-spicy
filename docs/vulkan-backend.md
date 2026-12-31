# UmbrielFX Vulkan Backend Technical Reference

This document describes the architecture, capability negotiation, memory/synchronization model, shader pipeline, and debugging entry points of the `umbrielfx` Vulkan renderer on `base/vulkan`.

## 1. Architecture & Module Map

The Vulkan backend replaces the legacy GLES2 renderer while preserving the `wlr_renderer` / `wlr_render_pass` / `wlr_texture` ABI. Core Vulkan primitives live under `umbrielfx/render/vk/` (with internal headers in `umbrielfx/internal/render/vk/`); wlroots integration lives under `umbrielfx/render/fx_renderer/`.

### Core Vulkan Layer (`umbrielfx/render/vk/`)
| File | Responsibility |
|---|---|
| `vk_caps.{h,c}` | Vulkan 1.3/1.4 instance version negotiation, physical device driver/feature probing, and startup summary logging (`fx_vk_caps_log_summary`). |
| `vk_device.{h,c}` | `struct fx_vk_device` lifecycle, strict DRM FD physical-device matching, extension/feature enablement, descriptor/pipeline layouts, samplers, persistent `VkPipelineCache`, DRM↔`VkFormat` + modifier probing, buffer creation, sync/async oneshot command buffers, timeline waits, and Synchronization2 barrier helpers. |
| `vk_alloc.{h,c}` | 32 MiB slab suballocator (`FX_VK_ALLOC_SLAB_SIZE`) for device-local `VkImage` allocations with dedicated fallback above 16 MiB (`FX_VK_ALLOC_DEDICATED_THRESHOLD`). |
| `vk_image.{h,c}` | `struct fx_vk_image` lifecycle, 2D/stencil/1D-LUT/3D-LUT creation, multi-plane/modifier DMA-BUF import, SHM uploads (`hostImageCopy` fast path + 4-slot 96 MiB staging pool fallback), 64 MiB reusable readback buffer, foreign-queue release, and pass-scoped layout rollback tracking. |
| `vk_pipeline.{h,c}` | Shader module creation, lazy `shaderc` GLSL→SPIR-V compilation + on-disk SPIR-V cache, dynamic-rendering graphics pipeline creation, EDS3 dynamic blend state emission (`fx_vk_cmd_set_blend_state`), and per-frame host-visible UBO/SSBO ring (`struct fx_vk_ubo_ring`). |
| `vk_shaders.{h,c}` | Build-time SPIR-V shader loading (`fx_vk_shaders_init`), compute blur pipeline creation (`blur_comp_pipeline`), and lazily cached graphics pipelines (`fx_vk_shaders_get_pipeline*`). |

### Renderer Integration (`umbrielfx/render/fx_renderer/`)
| File | Responsibility |
|---|---|
| `fx_renderer.c` | `struct fx_renderer` lifecycle, `FX_VK_MAX_FRAMES_IN_FLIGHT` (3) frame-slot ring (`fx_renderer_frame_slot_wait_and_reset`), and DRM format queries. |
| `fx_pass.c` | `wlr_render_pass` recording via Vulkan 1.3 dynamic rendering (`vkCmdBeginRendering`), instanced quad batching (`quad_batch[FX_VK_QUAD_BATCH_CAP]`), compute blur dispatch (`vk_dispatch_blur_compute`), EDS3 dynamic blend emission, and `vkQueueSubmit2` timeline submission. |
| `fx_framebuffer.c` | `struct fx_framebuffer` wrapper around `fx_vk_image` for render targets (DMA-BUF imported or internal), stencil attachments, and readback-backed linear targets. |
| `fx_offscreen_buffers.c` | Per-output offscreen, blur, and SDR-composition buffer pools. |
| `fx_texture.c` | `wlr_texture` implementation backed by `fx_vk_image` (SHM uploads, partial damage-region updates, DMA-BUF import, readback). |
| `effect_shader.c` | User/runtime effect shader preprocessing (`shaderc` Vulkan 1.3), uniform/array reflection, graphics pipeline caching, and per-effect descriptor binding. |
| `shaders/` | Built-in GLSL sources (`common.vert`, `quad_inst.{vert,frag}`, `blur_compute.comp`, `blur{1,2}.frag`, `tex.frag`, `quad*.frag`, `border.frag`, `box_shadow.*`, `output.frag`, `effect_light.frag`, `icc_lut.frag`, `corner_*.glsl/frag`, `gradient.frag`). |

---

## 2. Capability Negotiation & Fallback Model

The backend is **capability-first, never vendor-gated**. Vulkan 1.3 is the mandatory baseline; Vulkan 1.4 and optional extensions are negotiated at startup in `vk_caps.c` and exposed as boolean flags on `vk->caps` / `vk->has_*`.

### Mandatory Baseline (Vulkan 1.3)
- **Device selection (`select_physical_device`)**: Requires a graphics queue family and `apiVersion >= VK_API_VERSION_1_3`. When a DRM FD is provided, matches via `VK_EXT_physical_device_drm` (`primaryMajor/Minor` or `renderMajor/Minor`) and rejects software/CPU devices (strict match, no silent fallback).
- **Required features**: `timelineSemaphore`, `synchronization2`, `dynamicRendering`.
- **DMA-BUF & explicit sync extensions**: `VK_KHR_external_memory_fd`, `VK_EXT_external_memory_dma_buf`, `VK_EXT_image_drm_format_modifier`, `VK_KHR_external_semaphore_fd`, `VK_EXT_physical_device_drm`, `VK_EXT_queue_family_foreign`.

### Negotiated Enhancements
| Capability | Requirement | Fallback when absent |
|---|---|---|
| **Vulkan 1.4** (`has_vk_1_4`) | Compiled with `VK_VERSION_1_4`, loader ≥ 1.4, device ≥ 1.4, and `UMBRIELFX_VK_FORCE_1_3` unset. | Clamped to `VK_API_VERSION_1_3`. |
| **Push descriptors** (`has_push_descriptor`) | Core 1.4 (`vk14_features.pushDescriptor`) or `VK_KHR_push_descriptor` (`vkCmdPushDescriptorSetKHR` with core `vkCmdPushDescriptorSet` fallback). | Descriptor pool (`vk->desc_pool`) with dynamic UBO/SSBO offsets. |
| **Host image copy** (`has_host_image_copy`) | `has_vk_1_4`, `vk14_features.hostImageCopy == VK_TRUE`, `SHADER_READ_ONLY_OPTIMAL` in both `pCopySrcLayouts` and `pCopyDstLayouts`, and non-null `vkCopyMemoryToImage` / `vkCopyImageToMemory` / `vkTransitionImageLayout`. | 4-slot 96 MiB staging pool (`FX_VK_STAGING_POOL_MAX_BYTES`) + async oneshot `vkCmdCopyBufferToImage`. |
| **EDS3 dynamic blend** (`has_eds3`) | `VK_EXT_extended_dynamic_state3` with `ColorBlendEnable`, `ColorBlendEquation`, `ColorWriteMask` features and procs (disabled under `UMBRIELFX_VK_FORCE_1_3=1`). | Static blend/color-mask baked into pipeline cache key and graphics PSOs. |
| **Compute blur** (`has_storage_image_write_without_format`) | Compute queue support, `shaderStorageImageWriteWithoutFormat`, `maxComputeWorkGroupInvocations >= 256`, `maxComputeWorkGroupSize[0..1] >= 16`, and format storage support. | Fragment-shader graphics passes (`FX_VK_SHADER_BLUR1` / `BLUR2`). |

Additional capabilities (`dynamicRenderingLocalRead`, `maintenance5`, `maintenance6`, `VK_EXT_descriptor_buffer`, `VK_EXT_graphics_pipeline_library`, `VK_EXT_memory_priority`, `VK_EXT_pageable_device_local_memory`) are probed and logged at startup for diagnostics but are not currently wired into rendering paths.

---

## 3. Memory, Images, DMA-BUF & `hostImageCopy`

### Suballocation (`vk_alloc.c`)
- Internal 2D/LUT/stencil images query `vkGetImageMemoryRequirements2` + `VkMemoryDedicatedRequirements`.
- Images requiring dedicated memory or exceeding `16 MiB` allocate a dedicated `VkDeviceMemory` block.
- Smaller images are first-fit suballocated from `32 MiB` device-local slabs aligned to `max(req.alignment, vk->buffer_image_granularity)`. Freed ranges coalesce; empty slabs are released when more than one slab of the same memory type exists.

### SHM Uploads & Readbacks (`vk_image.c`)
- **Vulkan 1.4 `hostImageCopy` fast path**:
  - Used in `fx_vk_image_upload_shm()`, `fx_vk_image_upload_shm_regions()`, and `fx_vk_image_readback()` when `img->has_host_transfer && !img->foreign_owned`, the image is `UNDEFINED` or already `SHADER_READ_ONLY_OPTIMAL` (including `SHADER_SAMPLED_READ_BIT` re-uploads after waiting on timeline idle), and `stride % bpp == 0`.
  - Waits on `max(last_read_timeline, last_write_timeline)` (or `last_write_timeline` for readback), transitions `UNDEFINED → SHADER_READ_ONLY_OPTIMAL` via `vkTransitionImageLayout`, and copies directly with `vkCopyMemoryToImage` / `vkCopyImageToMemory` — avoiding staging buffers, command buffer recording, and queue round-trips.
  - **DCC/CCS compression preservation**: `fx_vk_image_create_2d()` only attaches `VK_IMAGE_USAGE_HOST_TRANSFER_BIT` when `vk->has_host_image_copy` is true, the format advertises `VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT`, **and** `(usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT)) == 0`. Render targets and compute-blur storage images never receive `HOST_TRANSFER_BIT`.
- **Vulkan 1.3 staging fallback**:
  - Manages a 4-slot size-class staging pool capped at `96 MiB` (`FX_VK_STAGING_POOL_MAX_BYTES`, `64 MiB` max single slot, `16 MiB` min slot) for uploads and a dedicated reusable `64 MiB` readback buffer (`FX_VK_READBACK_MAX_SIZE`).
  - Uploads acquire a pooled slice via `staging_acquire_async()`, record onto one of `FX_VK_ASYNC_ONESHOT_SLOTS` (4) command buffers, and submit asynchronously signaling `vk->timeline_sem`.

### DMA-BUF Import & Foreign Queue Ownership (`fx_vk_image_import_dmabuf`)
- Supports both `VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT` (multi-plane disjoint via `fstat` inode comparison + `VK_IMAGE_CREATE_DISJOINT_BIT` + `vkBindImageMemory2`, or non-disjoint dedicated allocation) and `VK_IMAGE_TILING_LINEAR`.
- Imported images start in `VK_IMAGE_LAYOUT_GENERAL` with `is_external = true, foreign_owned = true`.
- First access acquires from `VK_QUEUE_FAMILY_FOREIGN_EXT` (or `VK_QUEUE_FAMILY_EXTERNAL`); `fx_vk_image_release_foreign()` releases back to the foreign queue in `GENERAL` layout before KMS scanout so drivers flush/decompress color metadata (e.g. RADV DCC).

---

## 4. Command Recording, Synchronization & Batching

- **Frame slots (`fx_renderer.c`, `fx_pass.c`)**: `FX_VK_MAX_FRAMES_IN_FLIGHT = 3` ring of `struct fx_vk_frame_slot`. Top-level render passes acquire the next slot and wait/reset via `fx_renderer_frame_slot_wait_and_reset()`; nested passes (`vk->active_cmd != VK_NULL_HANDLE`) allocate a temporary command buffer from `vk->cmd_pool`.
- **Timeline semaphore (`vk_device.c`, `fx_pass.c`)**: A single device-wide `VK_SEMAPHORE_TYPE_TIMELINE` (`vk->timeline_sem`, monotonic `vk->timeline_value`) orders async SHM uploads and render pass submits via `vkQueueSubmit2`. Every touched `fx_vk_image` stamps `last_read_timeline` / `last_write_timeline`; `fx_vk_image_destroy()` waits on `max(last_read_timeline, last_write_timeline)` before destroying Vulkan handles.
- **Layout rollback**: Pass-scoped layout transitions are tracked in `state->layout_updates` and rolled back via `fx_vk_image_finish_layout_updates(..., false)` if submission fails.
- **Instanced quad batching**: Solid/clipped quads accumulate in `pass_state->quad_batch[FX_VK_QUAD_BATCH_CAP]` (`struct vk_quad_instance`), upload to the per-frame UBO/SSBO ring (`fx_vk_ubo_ring_push_ssbo`), and flush in a single instanced draw (`FX_VK_SHADER_QUAD_INST`).
- **Dynamic rendering**: All graphics passes use Vulkan 1.3 `vkCmdBeginRendering` / `vkCmdEndRendering`; no `VkRenderPass` or `VkFramebuffer` objects are created.

---

## 5. Shaders, Caching, Compute Blur & EDS3 Dynamic Blend

- **Build-time SPIR-V (`umbrielfx/meson.build`, `vk_shaders.c`)**: All built-in shaders (2 vertex, 27 fragment including 8 `tex.frag` variants, 1 compute) are compiled at build time via `glslangValidator -V` into C arrays (`vk_*_spv.h`) and loaded once in `fx_vk_shaders_init()`.
- **Runtime `shaderc` & disk caches (`vk_pipeline.c`, `effect_shader.c`, `vk_device.c`)**:
  - `fx_vk_compile_glsl_to_spirv()` lazily creates a device-scoped `shaderc` compiler targeting Vulkan 1.3 at `shaderc_optimization_level_zero` (delegating optimization to the driver).
  - Compiled SPIR-V is cached atomically (`mkostemp` + `rename`) under `$XDG_CACHE_HOME/umbriel/spirv/<fnv1a64>.spv` (max 4 MiB).
  - Driver pipeline binaries persist under `$XDG_CACHE_HOME/umbriel/vk_pipeline_cache_<vendor>_<device>.bin` (max 32 MiB; skipped for software renderers).
- **Compute blur (`blur_compute.comp`, `fx_pass.c`)**: Uses `blur_comp_pipe_layout` (binding 0 `COMBINED_IMAGE_SAMPLER`, binding 1 `STORAGE_IMAGE`, 64-byte damage-bounded push constants `sizeof(struct vk_blur_comp_push)`) to dispatch downsample (`mode=0`) and effect-free upsample (`mode=1`) blur passes via `vkCmdDispatch`.
- **EDS3 dynamic blend (`vk_pipeline.{h,c}`, `vk_shaders.c`, `fx_pass.c`)**: When `vk->has_eds3` is enabled, `fx_vk_pipeline_key_blend()` collapses blend modes (`NONE`, `PREMULTIPLIED`, `SCREEN`) to `FX_VK_BLEND_NONE` and `fx_vk_pipeline_key_no_color_write()` collapses stencil color-mask variants to `false` in the pipeline cache key. Actual blend and color-write state is emitted per draw via `fx_vk_cmd_set_blend_state()`.

---

## 6. Testing & Debugging Entry Points

### Test Suites
```bash
# Full umbrielfx unit & integration suite (default Vulkan 1.4 negotiated path)
meson test -C build --suite umbrielfx --num-processes 8

# Verify Vulkan 1.3 fallback path (disables Vulkan 1.4 + EDS3)
UMBRIELFX_VK_FORCE_1_3=1 meson test -C build --suite umbrielfx --num-processes 8

# Core Vulkan unit tests only (DRM matching, SHM/hostImageCopy, 3D LUT, shaderc, caps)
meson test -C build --suite umbrielfx vk-core -v

# Real-GPU DRM render-node test
just gpu-test
```

### Environment Variables
| Variable | Effect |
|---|---|
| `UMBRIELFX_VK_FORCE_1_3=1` | Clamps API negotiation to Vulkan 1.3 and disables Vulkan 1.4 (`hostImageCopy`, core push descriptors) and `VK_EXT_extended_dynamic_state3`. Use to isolate 1.4/EDS3 regressions or A/B benchmark against the 1.3 baseline. |
| `UMBRIELFX_NO_PIPELINE_CACHE=1` | Disables on-disk `VkPipelineCache` and SPIR-V cache reads/writes (useful for cold-start testing). |
| `UMBRIELFX_LINEAR_ONLY=1` | Restricts advertised DMA-BUF modifiers to `DRM_FORMAT_MOD_LINEAR`. |

### Startup Diagnostics
On startup, `fx_vk_caps_log_summary()` and `fx_vk_device_create()` emit `WLR_INFO` lines summarizing the selected GPU, driver ID/name, negotiated API version (`1.3.x` or `1.4.x`), and active capability flags (`host_img_copy`, `eds3`, `push_desc`, `drm_mods`, `pipe_cache`). If `vkCreateDevice` fails with Vulkan 1.4 or EDS3 enabled, the error log includes the negotiated state and hints to retry with `UMBRIELFX_VK_FORCE_1_3=1`.
