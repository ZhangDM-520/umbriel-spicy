# UmbrielFX Vulkan Performance & Benchmark Guide

This document records the controlled head-to-head benchmark baseline for `base/vulkan` against `nightly` (GLES2) and defines the reproducible methodology for future performance work on this branch.

---

## 1. Head-to-Head Baseline: Nightly GLES vs. Vulkan 1.4

- **Revisions**: `nightly` GLES (`11767432`) vs. `base/vulkan` Vulkan 1.4 (`0b1a3f49`, including `hostImageCopy` + `VK_EXT_extended_dynamic_state3`).
- **Build configuration**: Matched Clang 24 release builds (`--buildtype=release -Db_ndebug=false`, `mold` linker).
- **Reference hardware**: AMD Radeon 890M (RADV STRIX1), Mesa 27.0-devel, Vulkan 1.4.
- **Measurement scope**: Compositor-only `perf stat` (`cycles:u`, `instructions:u`, `task-clock:u`) attached to the compositor PID inside `tests/harness/check.sh`.
- **Schedule**: 1 warmup pass per arm, followed by 6 interleaved warm blocks (`AB`/`BA` alternating, 72 timed samples) and 3 alternating cold-cache blocks (6 timed samples). Deltas are medians of within-block paired ratios.

### Compositor CPU Cycles, Instructions & CPU Time

| Phase & Workload | GLES Cycles (M) | Vk 1.4 Cycles (M) | Cycles Δ | Instructions Δ | Task-Clock Δ | IPC (GLES → Vk 1.4) |
|---|---:|---:|---:|---:|---:|---:|
| `warm overview/blur_edges` | 165.48 | 105.09 | **-36.50%** | -42.52% | -21.82% | 1.84 → 1.66 |
| `warm effect/glass_frame` | 273.52 | 189.44 | **-30.81%** | -34.50% | -20.15% | 1.87 → 1.77 |
| `warm render/window_shadow_stacking` | 252.31 | 162.03 | **-35.90%** | -46.92% | -23.17% | 1.67 → 1.38 |
| `warm render/blur_composite` | 367.48 | 250.49 | **-31.83%** | -37.64% | -22.04% | 1.79 → 1.64 |
| `warm render/title_bar_blur` | 696.74 | 542.49 | **-22.19%** | -24.49% | -14.88% | 1.16 → 1.13 |
| `warm render/color_transfer` | 467.56 | 381.47 | **-18.19%** | -21.03% | -10.31% | 0.73 → 0.71 |
| `cold effect/glass_frame` | 2604.65 | 2080.32 | **-20.17%** | -13.16% | -17.53% | 3.45 → 3.75 |

### Vulkan 1.3 Fallback vs. Vulkan 1.4 (`hostImageCopy` + EDS3)

Paired A/B comparison on `0b1a3f49` (`UMBRIELFX_VK_FORCE_1_3=1` vs. default Vulkan 1.4, whole-check `perf stat -e cycles:u`, 6 warm / 3 cold blocks):

| Phase & Workload | Vk 1.3 Fallback (M) | Vk 1.4 Full (M) | Paired Δ |
|---|---:|---:|---:|
| `warm overview/blur_edges` | 1017.93 | 981.13 | **-3.61%** |
| `warm effect/glass_frame` | 2074.13 | 1983.02 | **-4.39%** |
| `warm render/window_shadow_stacking` | 2525.08 | 2408.58 | **-4.61%** |
| `warm render/blur_composite` | 2353.70 | 2253.00 | **-4.28%** |
| `warm render/title_bar_blur` | 17918.66 | 16999.99 | **-5.13%** |
| `warm render/color_transfer` | 7515.41 | 7054.13 | **-6.14%** |
| `cold effect/glass_frame` | 4047.81 | 3924.29 | **-3.05%** |

---

## 2. Reproducible Benchmark Methodology

### Build Parity
Always build both arms from clean worktrees with identical compiler, linker, and Meson options:
```bash
CC=clang CXX=clang++ meson setup build-benchmark \
  --buildtype=release -Db_ndebug=false \
  -Dc_link_args=-fuse-ld=mold -Dcpp_link_args=-fuse-ld=mold \
  -Dtests=enabled -Dharness=enabled
ninja -C build-benchmark
```

### Host Pinning & Isolation
To eliminate frequency-scaling and thermal-drift noise:
1. **CPU pinning**: Disable turbo boost (`cpufreq/boost = 0`), set `amd_pstate/status = passive`, and pin compositor cores (e.g. `0,2`) to a fixed frequency (`scaling_min_freq = scaling_max_freq = 2000000`). Run the harness and client processes on a disjoint CPU affinity mask.
2. **GPU pinning**: Lock GPU DPM to `profile_standard` (`power_dpm_force_performance_level`) for the duration of acquisition and restore to `auto` afterward.
3. **Environment hygiene**: Strip inherited `WLR_*`, `MESA_*`, `GALLIUM_*`, `VK_*`, `RADV_*`, `LIBGL_*`, `EGL_*`, and `UMBRIEL_*` variables before launching each sample. Pin `VK_DRIVER_FILES` to the target ICD.
4. **Cache isolation**:
   - **Warm runs**: Point `XDG_CACHE_HOME` and `MESA_SHADER_CACHE_DIR` to a per-`(arm, workload)` directory, pre-populated by 1 untimed warmup pass.
   - **Cold runs**: Use a fresh empty cache directory per `(block, arm)` sample.
5. **Interleaving**: Alternate arm order (`AB`, `BA`, ...) across at least 6 warm blocks and 3 cold blocks, and report **medians of within-block paired ratios** rather than comparing un-interleaved runs.

### Verification Gate
Every benchmark sample must assert:
- Exit code `0` and all harness pixel assertions passing.
- Expected hardware renderer in `compositor.log` (no silent fallback to software/llvmpipe).
- For Vulkan 1.4 arms, confirm negotiated `api=1.4.` and active capabilities (`host_img_copy=1`, `eds3=1`) in `compositor.log`.
- `perf stat` counter running percentage `>= 99%`.

---

## 3. Future Performance Operations

- **A/B isolating Vulkan 1.4 / EDS3**: Run the same binary with and without `UMBRIELFX_VK_FORCE_1_3=1` to measure the exact delta of 1.4/EDS3 features without rebuilding.
- **Isolating disk-cache effects**: Set `UMBRIELFX_NO_PIPELINE_CACHE=1` to measure uncached shader/pipeline compilation cost.
- **Profiling regressions**: Capture compositor call stacks under pinned controls with `perf record -g --call-graph dwarf` on the target workload before modifying code.
- **Interpreting `wall_ms` vs. compositor `cycles`**: In the 6 E2E harness checks, `wall_ms` includes fixed client sleep/pacing intervals and presentation synchronization; compositor `cycles`, `instructions`, and `task-clock` are the primary indicators of renderer CPU efficiency.
- **Acceptance bar for new optimizations**:
  1. `meson test -C build --suite umbrielfx` passes 100% in both default (1.4) and `UMBRIELFX_VK_FORCE_1_3=1` modes.
  2. Harness pixel checks pass with zero regressions.
  3. Measurable paired improvement in target workload(s) with no regressions across the remaining 6-check matrix.

---

## 4. High-Resolution (4K) Mitigation Results

Follow-up pinned-host measurements at 3840×2160 addressed three Vulkan backend bottlenecks identified by PMU sweeps and Tracy GPU zone traces:

### SHM >16 MiB Staging Cliff & Vulkan 1.4 `hostImageCopy` Re-Upload
Crossing the legacy 16 MiB persistent staging cap (`3840×1088` = 16.71 MB vs. `3840×1096` = 16.83 MB, +0.74% payload) previously forced transient per-frame allocation and synchronous fence waits (+29.5% Vk 1.4 / +33.8% Vk 1.3). Replacing it with a bounded size-class staging pool (timeline-semaphore retirement), a dedicated reusable readback buffer, and enabling `hostImageCopy` re-uploads after `SHADER_SAMPLED_READ_BIT` eliminated the cliff:

| Workload (3840px width) | Baseline cycles/frame | Mitigated cycles/frame | Delta |
|---|---:|---:|---:|
| `shm-1088` → `shm-1096` (Vk 1.3) | +33.8% cliff | −2.5% (3.75M → 3.65M) | Cliff eliminated |
| `shm-1088` → `shm-1096` (Vk 1.4) | +29.5% cliff | +0.1% (2.84M → 2.84M) | Cliff eliminated |
| `shm-1088` (Vk 1.4) | 3.71M | 2.84M | **−23.5%** |
| `shm-1096` (Vk 1.4) | 4.79M | 2.84M | **−40.8%** |
| `shm-2160` full 4K SHM (Vk 1.4) | 9.03M | 4.96M | **−45.1%** (−27.6% vs. Vk 1.3) |

### Additional 4K Findings & Mitigations
- **Damage-bounded compute blur (`fx_offscreen_buffers.c`, `blur_compute.comp`, `fx_pass.c`)**: Allocated internal blur scratch as Vulkan-owned `VK_IMAGE_USAGE_STORAGE_BIT` images (no external DMA-BUF double allocation) and bounded compute dispatches to clamped damage rects via `dst_offset`/`dst_max` push constants.
- **4K scrolling A/B trace**: Disabling `corner_radius` (`12 → 0`) produced zero GPU reduction in `fx_render_pass_add_texture` (467.97 µs vs. 471.00 µs p50), confirming 4K scroll texture fills are memory-bandwidth bound rather than `corner_alpha()` ALU bound. Disabling box shadows removed 132.93 µs p50 of shadow GPU work and reduced compositor CPU cycles by 28.0%.
