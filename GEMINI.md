# GEMINI.md — umbriel-spicy

Downstream experimental fork of [noctalia-dev/umbriel](https://github.com/noctalia-dev/umbriel) (Wayland compositor, C++23 on `wlroots-0.20`, single-threaded, with in-tree `umbrielfx` Vulkan 1.3/1.4 renderer).

## Fork Hierarchy & Branch Layout

- **Root upstream**: `noctalia-dev/umbriel`
- **Midstream (`upstream` remote)**: `ZhangDM-520/umbriel-nightly` (branches intended for upstream contribution)
- **This repo (`origin` remote)**: `ZhangDM-520/umbriel-spicy` (Vulkan base + experimental/rejected/non-upstream branches)

### Single-Base Layout (`upstream/nightly` → `base/vulkan` → topic branches → `main`)

- **`upstream/nightly`** is fetched directly as the upstream base (there is **no** standalone `base/nightly` branch).
- **`base/vulkan`** (`origin/base/vulkan`) is the **sole base branch**, stacked directly on `upstream/nightly` (carries the Vulkan 1.3/1.4 `umbrielfx` renderer stack and docs).
- **Topic branches** (`feat/<topic>`, `rejected/<topic>`, etc.) all sit on `base/vulkan`, with selective stacking only where genuinely dependent (e.g., `rejected/titlebar-adaptive-color` stacked on `feat/title-bar-overlay`).
- **`main`** is the rebuilt integration branch: reset to `base/vulkan` and `--no-ff` merge all active topic branches (with `git config rerere.enabled true` to replay known conflict resolutions across rebuilds).
- When `upstream/nightly` or `base/vulkan` advances: rebase `base/vulkan` onto `upstream/nightly` (if needed), rebase all topic branches onto `base/vulkan`, rebuild `main` via `--no-ff` merges, and verify before pushing.

## Architecture & Conventions Digest (`CONTRIBUTING.md` / `SCOPE.md`)

- **Thin layer over `wlroots-0.20` + `umbrielfx`**: lean on the libraries; do not reimplement them. Keep the compositor event loop single-threaded.
- **Two libraries**: `umbriel_pure` (compositor-free logic, fast unit tests) vs. `umbriel_core_dep` (compositor state). Put testable decisions in `umbriel_pure` whenever possible.
- **`umbrielfx` owns every scene node**: `umbrielfx` extends wlroots scene structs; never allocate or destroy scene nodes via raw `libwlroots` helpers. All visual effects (blur, shadows, rounded corners, shaders) belong in `umbrielfx`.
- **Mechanism vs. policy**: keep mechanism and policy separate; prefer exposing policy via window rules, keybinds, or `umbriel msg` over hardcoding shell behavior (`SCOPE.md`).
- **Clean config cutover**: no aliases, migration readers, or silent fallbacks; `config::Section` flags unclaimed keys.
- **Public repo hygiene**: never commit host-private paths, credentials, or local scratch artifacts; stage explicit paths (never `git add -A`).
- **Commits**: concise messages focused on *why* and *how*; always include a `Signed-off-by:` trailer.

## Verification Commands

- **Build**: `ninja -C build-debug umbriel` (or `just configure <mode>`)
- **Renderer & unit tests**:
  - `meson test -C build-debug --suite umbrielfx`
  - `meson test -C build-debug <unit-test-name>` (or `just test` when all host targets link cleanly)
- **Headless compositor harness**: `just check <fragment>` and `just check-stress <name>` (see `CONTRIBUTING.md` for harness rules: no wall-clock `sleep`, use `umbriel settle` / `$UMBRIEL_PIXEL_PROBE`, falsify new checks before trusting them).
- **Formatting & linting**: `just format-docs-check`, `just lint`.
