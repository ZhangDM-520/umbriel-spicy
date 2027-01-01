# UmbrielFX Vulkan Performance & Benchmark Guide

This document records the controlled head-to-head benchmark baseline for `base/vulkan` against `nightly` (GLES2) and defines the reproducible methodology for future performance work on this branch.

---

## Native-resolution headless comparison

| Arm | Revision | Renderer |
|---|---|---|
| Upstream nightly | `11767432b7fbccc7932164b2e009977c7faefd07` | OpenGL ES, radeonsi |
| Vulkan base | `d32253131227e47c41350942961a24289a24af42` | Vulkan 1.4, RADV |

Ryzen AI 9 HX 370 with Radeon 890M, Mesa 27.0-devel (`bad94c3968`), Linux 7.4.0 and matched Clang 24/mold 3 release builds with assertions. The Vulkan revision includes native FP16 blend allocation and pre-pass linear-blend planning. Both arms carry the same benchmark-only output commit probe. The regular desktop remained active while each isolated headless compositor owned a separate runtime and shader-cache directory.

The virtual output ran at 1920×1080 or 3840×2160, 60 Hz, output scale 1 and native rendering. Each cell used a warmup pair and eight timed pairs with alternating GLES/Vulkan and Vulkan/GLES order. Each replay ran 120 steps. The 4K full-output SHM and 1080p matrix-profile cells were warmed again before resumed or repeated samples. Both compositor arms used the same CPU affinity on two physical cores, with the replay and telemetry on two other cores. CPU and GPU retained normal frequency policy for the main sweep.

- **Focus** alternates focus between fixed opaque SHM clients, animating opacity, dim and borders.
- **Workspace swipe** drives identical alternating gestures across two workspaces.
- **Blur + focus** draws translucent focus windows over a two-color backdrop with two radius-6 blur passes.
- **Matrix-profile focus** uses the focus fixture with a gamma-2.2 SDR matrix ICC profile.
- **SHM updates** alternate fresh 200×200 subsurface or full-output SHM buffers. The next update waits for the previous callback.

Timed windows exclude setup, screenshots, and shutdown. Samples require the expected hardware renderer and mode, replay and trace counts within two commits, zero scanouts, workload checks, and at least 99% PMU running time. Replays advance the animation clock by 16 virtual milliseconds at each step. SHM uses real client callbacks. Across 288 matched screenshots, every pair was pixel-identical except blur, which differed by at most one channel value. The timing probe records successful headless buffer commits and scene-building wall time through render submission. A step acknowledgement includes IPC and the virtual-output schedule.

Table cells show **GLES / Vulkan**. Absolute values are medians across the eight timed blocks. For latency, each block supplies its own percentile. Paired deltas are medians of within-block Vulkan/GLES ratios. Raw summaries also report percentile-bootstrap intervals over paired blocks.

- **CPU** records user cycles, instructions and task-clock attached to the compositor PID over the replay window. Per-commit values include compositor event processing and submission.
- **GPU** DRM graphics job time is the AMD DRM fdinfo engine-time delta divided by the first-to-last sample interval. It measures accumulated scheduler job durations, with different semantics from per-frame GPU duration.
- **Memory** reports DRM resident VRAM/GTT summed by compositor DRM client ID. Shared buffers can appear under multiple client IDs. Peaks are sampled. Device-wide VRAM includes the active desktop and other processes.
- **Device telemetry** uses approximately 100 ms samples of device-wide graphics activity, whole-APU DRAM traffic and APU power. DRAM traffic and power include CPU, GPU and desktop activity.
- **Presentation scope** is the virtual output. Physical scanout, input-to-photon latency, display deadline misses and VRR require a separate KMS run.

### Findings

- Vulkan reduced p95 CPU scene-build wall time in every normal-policy workload. Focus and swipe still commit near the headless 60 Hz cadence on both renderers.
- Full-output SHM is an instruction-count outlier. At 4K, retired instructions rise from about 0.15M to 7.20M per composited commit. The paired point estimates are +3.3% cycles and +1.2% task-clock, with 95% bootstrap intervals of −24.9% to +15.2% and −39.0% to +10.8%, respectively. These counters establish the divergence. Pinning it to a specific upload routine would require call-stack profiling.
- The Vulkan memory footprint depends on the workload. At 4K, resident compositor VRAM moves from 13.6 to 5.9 MiB for plain focus and from 11.6 to 70.0 MiB for matrix-profile focus. Blur and full-output SHM also use more Vulkan VRAM in this sample.
- The active desktop contributes to device-wide memory, DRAM traffic and APU power. Several 4K blocks show a shared shift in background DRAM and power on both arms, including a high idle reading. Use these columns as context for this run.
- At 600/400 MHz, 4K matrix-profile focus improves from 19.08 to 17.42 ms p95 commit interval. DRM graphics job time falls from 872 to 348 ms per wall second. Plain 4K focus and swipe improve virtual commit timing while using more DRM graphics job time.

### Normal-policy replay

#### Headless frame timing

| Resolution | Workload | Commits | Commit interval p50 / p95 / p99 (ms) | Scene build p50 / p95 (ms) | Step acknowledgement p95 (ms) |
|---|---|---:|---:|---:|---:|
| 1080p | Focus | 121 / 121 | p50 16.61 / 16.42<br>p95 17.00 / 16.87<br>p99 17.30 / 17.13 | p50 0.39 / 0.20<br>p95 0.51 / 0.32 | 17.13 / 16.99 |
| 1080p | Workspace swipe | 121 / 121 | p50 16.52 / 16.40<br>p95 17.00 / 16.80<br>p99 17.32 / 17.03 | p50 0.36 / 0.22<br>p95 0.60 / 0.34 | 17.11 / 16.85 |
| 1080p | Blur + focus | 121 / 121 | p50 16.76 / 16.51<br>p95 17.09 / 16.93<br>p99 17.30 / 17.15 | p50 0.52 / 0.27<br>p95 0.63 / 0.41 | 17.24 / 17.06 |
| 1080p | Matrix-profile focus | 121 / 121 | p50 16.63 / 16.43<br>p95 17.01 / 16.85<br>p99 17.23 / 17.14 | p50 0.40 / 0.21<br>p95 0.54 / 0.34 | 17.11 / 17.08 |
| 1080p | SHM 200×200 | 120 / 120 | p50 16.49 / 16.28<br>p95 16.89 / 16.71<br>p99 17.25 / 16.95 | p50 0.35 / 0.17<br>p95 0.56 / 0.31 | 16.97 / 16.74 |
| 1080p | SHM full output | 120 / 120 | p50 16.38 / 16.20<br>p95 16.96 / 16.68<br>p99 17.25 / 17.03 | p50 0.32 / 0.14<br>p95 0.63 / 0.29 | 16.95 / 16.78 |
| 4K | Focus | 121 / 121 | p50 16.59 / 16.55<br>p95 16.99 / 16.84<br>p99 17.22 / 17.01 | p50 0.37 / 0.30<br>p95 0.54 / 0.33 | 17.11 / 16.93 |
| 4K | Workspace swipe | 121 / 121 | p50 16.56 / 16.43<br>p95 16.68 / 16.54<br>p99 16.99 / 16.56 | p50 0.39 / 0.28<br>p95 0.48 / 0.35 | 17.00 / 16.91 |
| 4K | Blur + focus | 121 / 121 | p50 16.89 / 16.70<br>p95 17.19 / 17.00<br>p99 17.43 / 17.12 | p50 0.61 / 0.40<br>p95 0.66 / 0.44 | 17.24 / 17.02 |
| 4K | Matrix-profile focus | 121 / 121 | p50 16.65 / 16.53<br>p95 16.70 / 16.56<br>p99 16.75 / 16.57 | p50 0.44 / 0.31<br>p95 0.48 / 0.33 | 17.35 / 16.74 |
| 4K | SHM 200×200 | 120 / 120 | p50 16.50 / 16.39<br>p95 16.58 / 16.43<br>p99 16.71 / 16.44 | p50 0.40 / 0.28<br>p95 0.47 / 0.31 | 16.64 / 16.50 |
| 4K | SHM full output | 120 / 120 | p50 16.86 / 17.25<br>p95 19.16 / 18.86<br>p99 20.05 / 19.72 | p50 0.31 / 0.15<br>p95 0.81 / 0.20 | 19.16 / 18.79 |

#### Compositor CPU

| Resolution | Workload | M cycles/commit | Paired Δ | M instructions/commit | Paired Δ | Task ms/commit | Paired Δ | IPC |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| 1080p | Focus | 0.96 / 0.77 | -16.9% | 0.42 / 0.37 | -11.7% | 0.64 / 0.51 | -19.6% | 0.43 / 0.48 |
| 1080p | Workspace swipe | 0.89 / 0.78 | -15.9% | 0.37 / 0.35 | -5.0% | 0.60 / 0.53 | -16.0% | 0.41 / 0.45 |
| 1080p | Blur + focus | 1.31 / 0.99 | -24.8% | 0.92 / 0.67 | -27.8% | 0.81 / 0.62 | -23.1% | 0.71 / 0.68 |
| 1080p | Matrix-profile focus | 0.99 / 0.80 | -15.9% | 0.45 / 0.39 | -14.3% | 0.66 / 0.52 | -20.2% | 0.46 / 0.49 |
| 1080p | SHM 200×200 | 0.82 / 0.59 | -27.3% | 0.16 / 0.35 | +115.2% | 0.62 / 0.47 | -24.3% | 0.20 / 0.60 |
| 1080p | SHM full output | 2.36 / 2.19 | -7.2% | 0.15 / 2.03 | +1294.6% | 2.20 / 2.04 | -7.0% | 0.06 / 0.93 |
| 4K | Focus | 0.88 / 0.83 | -5.2% | 0.42 / 0.37 | -11.9% | 0.61 / 0.57 | -6.6% | 0.48 / 0.45 |
| 4K | Workspace swipe | 1.87 / 1.48 | -13.5% | 0.37 / 0.36 | -4.3% | 0.78 / 0.65 | -11.8% | 0.20 / 0.24 |
| 4K | Blur + focus | 1.53 / 1.20 | -21.7% | 0.95 / 0.71 | -25.7% | 0.93 / 0.78 | -18.2% | 0.62 / 0.59 |
| 4K | Matrix-profile focus | 2.27 / 1.69 | -27.5% | 0.45 / 0.39 | -14.1% | 0.96 / 0.75 | -23.8% | 0.20 / 0.23 |
| 4K | SHM 200×200 | 1.54 / 1.25 | -18.1% | 0.17 / 0.36 | +114.3% | 0.73 / 0.64 | -16.4% | 0.11 / 0.29 |
| 4K | SHM full output | 7.63 / 8.28 | +3.3% | 0.15 / 7.20 | +4708.0% | 5.40 / 5.72 | +1.2% | 0.02 / 0.87 |

#### GPU clocks, DRM job time and APU telemetry

| Resolution | Workload | SCLK MHz | MCLK MHz | DRM gfx job ms/s | GFX busy % | DRAM read GB/s | DRAM write GB/s | APU W |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| 1080p | Focus | 1254 / 1257 | 820 / 821 | 26.5 / 29.2 | 15 / 15 | 2.78 / 3.04 | 0.85 / 0.91 | 8.26 / 8.30 |
| 1080p | Workspace swipe | 1212 / 1220 | 840 / 822 | 8.3 / 10.9 | 14 / 14 | 2.67 / 2.67 | 0.74 / 0.72 | 8.25 / 8.22 |
| 1080p | Blur + focus | 1304 / 1326 | 833 / 837 | 78.8 / 87.9 | 18 / 19 | 3.95 / 4.51 | 1.45 / 1.57 | 9.19 / 9.51 |
| 1080p | Matrix-profile focus | 1265 / 1270 | 824 / 824 | 39.3 / 41.9 | 16 / 16 | 3.22 / 3.38 | 1.17 / 1.20 | 8.27 / 8.40 |
| 1080p | SHM 200×200 | 1221 / 1219 | 822 / 820 | 5.5 / 6.6 | 13 / 13 | 2.57 / 2.53 | 0.69 / 0.71 | 7.90 / 7.93 |
| 1080p | SHM full output | 1245 / 1258 | 866 / 874 | 16.6 / 23.6 | 15 / 15 | 3.68 / 3.88 | 1.61 / 1.68 | 9.16 / 9.30 |
| 4K | Focus | 1004 / 906 | 828 / 820 | 83.6 / 101.4 | 11 / 8 | 3.16 / 3.02 | 1.25 / 1.09 | 7.72 / 5.68 |
| 4K | Workspace swipe | 778 / 748 | 937 / 916 | 19.7 / 27.8 | 6 / 6 | 18.33 / 13.63 | 4.79 / 3.96 | 27.99 / 23.81 |
| 4K | Blur + focus | 1180 / 1248 | 834 / 832 | 184.0 / 224.1 | 17 / 20 | 6.33 / 8.47 | 2.93 / 3.22 | 9.68 / 10.17 |
| 4K | Matrix-profile focus | 600 / 600 | 937 / 937 | 300.5 / 161.8 | 22 / 12 | 22.44 / 19.20 | 10.18 / 6.01 | 28.00 / 28.00 |
| 4K | SHM 200×200 | 654 / 600 | 937 / 937 | 7.6 / 8.7 | 2 / 2 | 16.47 / 16.24 | 4.24 / 4.25 | 28.00 / 27.99 |
| 4K | SHM full output | 1004 / 1044 | 927 / 924 | 49.3 / 70.7 | 17 / 12 | 8.82 / 9.03 | 4.37 / 4.66 | 13.47 / 13.03 |

#### Memory residency

| Resolution | Workload | Compositor VRAM median MiB | Compositor VRAM peak MiB | Compositor GTT median MiB | Compositor GTT peak MiB | Device VRAM median MiB |
|---|---|---:|---:|---:|---:|---:|
| 1080p | Focus | 9.6 / 18.1 | 9.6 / 18.1 | 67.9 / 90.6 | 67.9 / 90.6 | 839.7 / 839.7 |
| 1080p | Workspace swipe | 9.6 / 18.1 | 9.6 / 18.1 | 66.9 / 90.6 | 66.9 / 90.6 | 839.7 / 839.7 |
| 1080p | Blur + focus | 24.1 / 22.8 | 24.1 / 22.8 | 110.9 / 134.9 | 110.9 / 134.9 | 838.7 / 838.2 |
| 1080p | Matrix-profile focus | 22.6 / 38.9 | 22.6 / 38.9 | 89.0 / 85.9 | 89.0 / 85.9 | 837.9 / 854.3 |
| 1080p | SHM 200×200 | 22.6 / 22.8 | 22.6 / 22.8 | 61.4 / 77.9 | 61.4 / 77.9 | 837.9 / 838.2 |
| 1080p | SHM full output | 22.6 / 22.8 | 22.6 / 22.8 | 63.3 / 77.9 | 63.3 / 77.9 | 837.9 / 838.2 |
| 4K | Focus | 13.6 / 5.9 | 13.6 / 5.9 | 202.7 / 221.4 | 202.7 / 221.4 | 837.5 / 829.7 |
| 4K | Workspace swipe | 13.6 / 5.9 | 13.6 / 5.9 | 199.0 / 221.4 | 199.0 / 221.4 | 837.5 / 829.7 |
| 4K | Blur + focus | 15.6 / 69.9 | 15.6 / 69.9 | 403.5 / 349.8 | 405.5 / 349.8 | 839.5 / 893.8 |
| 4K | Matrix-profile focus | 11.6 / 70.0 | 11.6 / 70.0 | 334.2 / 221.4 | 334.2 / 221.4 | 839.0 / 896.4 |
| 4K | SHM 200×200 | 17.6 / 37.8 | 17.6 / 37.8 | 208.5 / 189.7 | 208.5 / 189.7 | 834.2 / 854.4 |
| 4K | SHM full output | 9.6 / 37.9 | 9.6 / 37.9 | 242.1 / 189.7 | 242.1 / 189.7 | 899.8 / 932.9 |

#### Staged idle baseline

One 2-second idle window per arm before the focus warmup.

| Resolution | Workload | Compositor VRAM MiB | DRAM read GB/s | DRAM write GB/s | APU W |
|---|---|---:|---:|---:|---:|
| 1080p | Focus staged | 9.6 / 18.1 | 2.98 / 3.29 | 0.86 / 0.96 | 9.25 / 12.14 |
| 4K | Focus staged | 13.6 / 5.9 | 3.02 / 3.10 | 0.92 / 0.95 | 9.47 / 9.24 |

### Constrained-clock replay

Focus, workspace swipe and matrix-profile focus repeated at sampled 600 MHz SCLK and 400 MHz MCLK. Each cell used the same warmup and eight-pair schedule.

| Resolution | Workload | Commit p95 / p99 (ms) | Scene build p95 (ms) | M instructions/commit | DRM gfx job ms/s | DRAM read / write GB/s |
|---|---|---:|---:|---:|---:|---:|
| 1080p | Focus | p95 18.51 / 17.42<br>p99 18.78 / 17.52 | 1.85 / 0.51 | 0.42 / 0.37 | 40.2 / 55.5 | R 1.22 / 1.26<br>W 0.40 / 0.39 |
| 1080p | Workspace swipe | p95 18.55 / 17.30<br>p99 18.78 / 17.41 | 1.86 / 0.54 | 0.37 / 0.35 | 15.6 / 24.8 | R 1.03 / 1.00<br>W 0.25 / 0.25 |
| 1080p | Matrix-profile focus | p95 18.50 / 17.39<br>p99 18.84 / 17.46 | 1.78 / 0.52 | 0.45 / 0.39 | 82.8 / 100.8 | R 1.56 / 1.70<br>W 0.69 / 0.68 |
| 4K | Focus | p95 18.55 / 17.41<br>p99 18.89 / 17.52 | 1.83 / 0.52 | 0.42 / 0.37 | 119.0 / 195.5 | R 1.59 / 2.48<br>W 0.77 / 1.02 |
| 4K | Workspace swipe | p95 18.69 / 17.33<br>p99 19.04 / 17.45 | 2.05 / 0.56 | 0.38 / 0.36 | 36.9 / 54.2 | R 1.27 / 1.49<br>W 0.41 / 0.41 |
| 4K | Matrix-profile focus | p95 19.08 / 17.42<br>p99 20.17 / 17.55 | 2.16 / 0.54 | 0.46 / 0.39 | 872.1 / 348.0 | R 7.43 / 4.28<br>W 6.42 / 2.36 |

---

## 1. Historical Head-to-Head Baseline: Nightly GLES vs. Vulkan 1.4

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
