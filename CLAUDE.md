# DLSS 5 Neural Rendering on Intel Arc (Xe2) — Agent Guide

NVIDIA DLSS 5 Neural Rendering (`nvngx_dlssnr.dll`) reimplemented for Intel Arc XMX via Vulkan compute (Linux & Windows).
Current status, metrics, traps, and open work live in `STATE.md`. User docs live in `README.md` and `docs/`.

@STATE.md

## Hard Rules (Never Violate)

1. **No NVIDIA binaries or derived assets in git:** Never commit or redistribute `nvngx_dlssnr.dll`, extracted weights (`*.safetensors`, `*.bin`, `*.npy`, `*.npz`, `*.ptx`, `*.cubin`), binaries, or game screenshots. Never modify `/ref/` (immutable, gitignored).
2. **Privacy & publish hygiene:** Never commit personal home paths, mount paths, emails, tokens, or hostnames. `publish_check.py` enforces this on every build.
3. **Git discipline:**
   - Never push to `master`, `alchemist`, or `newnr` without explicit user permission. Pushing to `ci` for GitHub Actions verification (`git push origin HEAD:ci`) is allowed.
   - Always push a single named branch (`git push origin <branch>`); never `git push --all`.
   - Do not mention AI assistants in public GitHub issues, PRs, or release notes.
4. **No silent regressions or churn:**
   - Never drop features, revert working capabilities to opt-in flags, or create ceremony-only commits without explicit user approval.
   - Distinguish *measured/verified* from *reported/inferred*. Keep `STATE.md` concise (<150 lines) — update it in place instead of appending chronological logs.
   - Put deep investigations in `notes/archive/topics/` and cite them from `notes/INDEX.md`.
   - Contributor PR agents must not edit `STATE.md`; keep PR journals in `notes/contrib/<github-login>.md`.

## Settled Engineering Invariants (Do Not Re-Derive)

- **Hardware floor:** Intel Arc Xe2 iGPU (15 GiB unified memory, subgroup 32, compute-only cooperative matrix `M=8 N=16 K=16`, `fp16 × fp16 → fp32`). No FP8 hardware; Windows driver has no BF16.
- **Weights & numerics:** 145,755,123 parameters (Preset A: 71 blocks; Preset B: 31 blocks at depth 2). FP8 E4M3 weights are decoded to FP16 at extraction/load; compute runs in FP16 with FP32 accumulate. Never convert to BF16.
- **Memory model:** No tiling — the disjoint-lifetime scratch arena fits 720p in ~0.7 GiB and 1080p in ~1.2 GiB including weights.
- **Performance & verification:** The fused graph is arithmetic-bound, not memory-bound. Because the graph is chaotic (~100 E4M3 publishes), judge numeric changes on composed images and controls, not elementwise diffs.
- **Critical build flags:**
  - `nr_image.c` requires `-ffp-contract=off -fno-fast-math -fno-trapping-math -fno-math-errno` (gcc) and `/fp:precise` + `NR_F16C` + OpenMP (MSVC); CPU floor must stay fixed (`-march=x86-64-v3`, never `-march=native`).
  - `menu.comp` (`menu.spv`, `menu_rgb10a2.spv`) MUST compile at `--target-env vulkan1.0` so Vulkan 1.0–1.2 games stay valid.
  - Never delete `work/mlx-dlss` or `work/mlxw` during clean builds — clean only `work/cmake*`.

## Repository Layout

- `src/engine/` — Vulkan XMX compute runtime (`libxmx.c`, `nr_*_c.{c,h}`, Python bindings) & `shaders/` (`*.comp`, `*.glsl`)
- `src/ipc/` — Wire protocol, Unix socket / Win32 pipe, and cross-process GPU shared transport
- `src/daemon/` — Native C daemon (`nr_daemon.c`, `nr_daemon_core.c`) + Python fallback (`nr_daemon.py`), knobs & paths
- `src/layer/` — Vulkan implicit layer (`nr_layer.c`), `vulkan-1.dll` proxy, and manifest generator
- `src/overlay/` — In-game Dear ImGui settings panel (Windows Vulkan + D3D12)
- `src/dx12/` — DirectX 12 XeSS (`nr_xess.c`) and FSR 3.1 / OptiScaler (`nr_ffx.c`) proxies
- `src/ref/` — CPU reference model, deterministic math (`nr_detmath.h`), and C host passes (`nr_image.c`)
- `src/cli/` — User controls (`nr-ctl`, `nr-toggle`, `nr-panel`, `nr-photo`) and probes (`coopmat_probe.c`, `speed_test.py`)
- `tests/` — Test runner (`run_tests.py`), repo checkers (`checks/`), and domain test suites mirroring `src/`
- `packaging/` — Platform launchers & installers (`linux/`, `windows/`) and release assembly (`release/`)
- `tools/` — Developer microbenchmarks (`bench/`), hardware probes (`probe/`), and RE tools (`re/`)
- `cmake/` — CMake helpers (`helpers.cmake`, `shaders.cmake`, `msvc_exports.cmake`)
- `docs/` — User & developer guides (`archive/` holds historical bring-up logs)
- `notes/` — Research index (`INDEX.md`), `MODEL-SPEC.txt`, `measurements/`, `reference/`, `archive/`

## Commands (Before Pushing Any Code Change)

- **Linux build:** `make` (configures `work/cmake`, builds 64/32-bit layers, `libxmx`, `nr_daemon`, shaders, fixtures into `work/`, 0 warnings).
- **Windows build:** `packaging\windows\build_win.bat` and `packaging\windows\build_xess.bat`.
- **Full local test suite:** `make test` (`tests/run_tests.py` — CPU + GPU + integration).
- **Discrete-VRAM / staging memory test:** `XMX_STAGING=1 make test-gpu`.
- **CTest:** `ctest --test-dir work/cmake --output-on-failure`.
- **CI check (Linux gcc + Windows MSVC x64/x86 + XeSS/FSR proxies, 0 warnings):** `git push origin HEAD:ci`.
