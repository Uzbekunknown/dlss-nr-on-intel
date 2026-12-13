# Project State

*Authoritative snapshot of what works today, active priorities, and platform traps. Keep under 150 lines; update in place rather than appending logs. Historical logs live in `notes/archive/handoff/`.*

## Platform Status (as of 2026-12-13)

### Linux
- **Daemon:** Native C daemon (`work/nr_daemon`) is the default in `nr-run` and Linux releases (`NR_DAEMON_NATIVE=0` falls back to Python daemon on systems with glibc < 2.38). Byte-identical to the Python daemon; `libnr_image` and `nr_daemon` avoid glibc 2.43 `sqrtf` symbol dependency via `-fno-math-errno`.
- **Vulkan layer:** 64-bit (`work/libnr_layer.so`) and 32-bit (`work/libnr_layer32.so` for 32-bit DXVK/Proton games).
- **GPU shared transport:** Default on (`NR_GPU_TRANSPORT=1` in `nr-run`). Uses Vulkan opaque FD buffers and binary semaphores over Unix socket `SCM_RIGHTS`; Vulkan 1.0 or non-SDR swapchains fall back cleanly to host frames (`NR_GPU_TRANSPORT=0` forces host path).
  - Verified headless A/B (`test_present`, Arc 140V, B@0.4, `performance`): 720p **−2.4 to −2.9 ms/frame (−12–14%)**, 1080p **−3.7 to −4.5 ms/frame (−10–12%)**.
  - Verified live in **Dead or Alive 5 LR** (32-bit DXVK, 1280×720) and **Cyberpunk 2077** (64-bit DX12 via VKD3D-Proton, 1920×1080, `VKD3D_CONFIG=nodxr`): `nr_gpu_bridge.h` handles Mesa ANV's `00-anv-defaults.conf` overrides (`force_vk_vendor=-1` via `VK_DRIVER_ID_INTEL_*`, and `anv_fake_image_compression_control_xe2_plus=false` for `vkd3d|DXVK` by preferring uncompressed `DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT` export memory on Linux).
- **Decoupled async GPU presentation (opt-in `NR_LAYER_GPU_ASYNC=1`):** Implemented in `nr_layer` (`nr_layer_async.{h,c}` + `layer_async.comp`, tested via `tests/layer/test_gpu_async.py` 10/10, Khronos Validation + Sync Validation 0 issues). Non-blocking `vkQueuePresentKHR` paired with completed-frame non-graphics copy-queue (`bcs`, including VKD3D-safe `copy_q=2(shared)`) launch (`NR_LAYER_GPU_ASYNC_COPY_QUEUE=1` default) and global camera-pan (`±144×±80 px` global + `±176×±112 px` local flow with static-HUD lock; 96×24 px pan test: **`+10.6 dB`**, `edit_corr=+0.956`, HUD `+0.986`, disoccluded border `0.09/255`). Verified on Arc 140V (B@0.4): headless 720p **54.6 → 179.5 FPS (3.29×)** / 1080p **29.4 → 89.6 FPS (3.05×)**; 1080p 100%-GPU load copy-queue gain on `rcs`: `prep 29.6 → 3.8 ms` (`7.8×`), harvests `+36%` (`rs=0.4`, `11.6 NR/s`) / `+102%` (`rs=0.3`, `16.6 NR/s`), and OpenCL `ccs` `rs=0.3` fits in a single GuC quantum (`57.6 FPS`, `net=11.8 ms`, `10.4 NR/s`). Live via Steam in **DOA5 LR** (32-bit DXVK, 1280×720, 10,836/10,836 presents, `request p50 = 0.102 ms`) and **Cyberpunk 2077** (64-bit DX12/VKD3D-Proton, 1920×1080, 9,116/9,116 presents, `request p50 = 0.057 ms` vs `24.7–42.1 ms` sync, 0 fallbacks) (`notes/archive/topics/linux-gpu-async-nr-20261213.md`).
- **OpenCL Xe2 backend (`XMX_OPENCL=1`, Linux opt-in):** Implemented inside `libxmx` (`src/engine/nr_opencl_xe2.{h,c}` + `src/engine/opencl/xe2_kernels.cl`) via `dlopen("libOpenCL.so.1")` with ISA binary disk cache and zero-copy Vulkan `OPAQUE_FD` DMA-BUF import. Verified **100% bit-exact** (`test_net_c` 8/8, `test_image_c` 26 frames, `test_daemon_c` 18 frames, Preset B & Preset A, `max_err=0.000000`, `RGB PSNR=inf dB`). Arc 140V speedups: neural net **`1.50–1.90×`** (`8.09 ms` B@720p, `16.08 ms` B@1080p, `15.15 ms` A@720p); end-to-end sync **720p `67.5 → 93.8 FPS` (`1.39×`)**, **1080p `35.3 → 52.2 FPS` (`1.48×`)**, **`rs=1.0` 720p B `13.6 → 19.8 FPS` (`72 → 50 ms`)**, **`rs=1.0` 1080p B `6.6 → 9.1 FPS` (`150 → 108.5 ms`)**; live via Steam in **DOA5 LR** (`net p50 = 9.0 ms` vs `14 ms` Vulkan, `1.56×`, 7,992 async frames) and **Cyberpunk 2077** (`1920×1080`, `net p50 = 16–17 ms` vs `26 ms` Vulkan in sync, `1.53×`, 14,876+ frames; 9,116 async `gpu-shared` frames) (`notes/archive/topics/opencl-xe2-2d-block-dpas-20261213.md`).
- **Release packaging:** `nr-setup` + `nr-run` + `nr-toggle` / `nr-panel` / `nr-ctl` (`docs/LINUX-QUICKSTART.md`).

### Windows
- **Vulkan layer & proxies:** `nr_layer.dll` / `nr_layer32.dll` + `nr_vulkan_proxy.dll` / `nr_vulkan_proxy32.dll` (MSVC x64 & x86, 0 warnings).
- **DX12 proxies:** XeSS proxy (`nr_xess.dll`) and FSR 3.1 / OptiScaler custom upscaler proxy (`nr_ffx.dll`) + DXGI present probe (`nr_present_probe.exe`).
- **In-game overlay:** Dear ImGui 1.93.0 (vendored pristine in `third_party/imgui/`) rendered via Vulkan (`menu.spv` / `menu_rgb10a2.spv`) or D3D12 (`nr_menu_ui_d3d12.hlsl`), 4 languages (EN/ZH/RU/ES).
- **GPU shared transport:** Win32 opaque handles + semaphores, enabled by default.
- **Daemon & setup:** Shipped Windows releases still launch the Python daemon (`NR-Setup.exe` + `windows-wizard.ps1` + bundled embeddable Python + DXVK). Native `nr_daemon.exe` compiles cleanly under MSVC and passes CPU tests; awaiting live Windows GPU/game validation before switching Windows default.

### CI (`.github/workflows/checks.yml`)
- Runs on pushes to `newnr`, `ci`, and PRs:
  - **Linux (gcc):** `make` (0 warnings) + `run_tests.py --only cpu --here`.
  - **Windows (MSVC):** x64 + x86 build + XeSS/FSR proxies (0 warnings) + `run_tests.py --only cpu --here`.

## Known Traps & Platform Quirks

- **Dead or Alive 5 LR on Proton:** Requires `PROTON_NO_ESYNC=1 PROTON_NO_FSYNC=1` with the Vulkan layer enabled, otherwise swapchain creation stalls on a white window (`futex_wait_multiple`).
- **DOOM (2016):** Requests Vulkan 1.0, so GPU shared transport (requires Vulkan 1.1+) automatically falls back to host frames; use a Vulkan 1.1+ title (e.g., DOA5 LR via DXVK or a VKD3D-Proton title) to test GPU transport live.
- **Cyberpunk 2077 (VKD3D-Proton, Linux):** RT Ultra triggers a kernel RCS reset even without NR; pass `VKD3D_CONFIG=nodxr` (or disable RT in-game). Mesa ANV's `00-anv-defaults.conf` overrides (`force_vk_vendor=-1` and `anv_fake_image_compression_control_xe2_plus=false` for `vkd3d|DXVK`) are handled automatically by `nr_gpu_bridge.h`.
- **Windows clean builds:** Delete only `work/cmake-msvc*` (never `work/` as a whole, which holds `work/mlx-dlss`, `work/mlxw`, `work/dxvk`, `work/python`).
- **Release tree sync on Windows:** Updating source files requires syncing into the release directory before testing installed games.

## Active Priorities / Open Work

1. **OpenCL Xe2 further optimization & DMA-BUF prep/post fusion:** Profile and accelerate `xe2_kernels.cl` + `nr_opencl_xe2.c` (aiming for `B@1080p rs=0.4` to fit inside a single GuC `ccs` quantum under 100% GPU load and faster `rs=1.0`), move/fuse resize+RGBA↔FP16 `prep`/`post` into OpenCL where beneficial, benchmark on discrete Arc B580/B570, and port DMA-BUF interop to Win32 NT handles for Windows OpenCL.
2. **Windows C daemon & async layer validation:** Run `nr_daemon.exe` GPU/parity/game tests and `NR_LAYER_GPU_ASYNC=1` on Intel Windows driver (`test_image_c.py`, `test_daemon_c.py`, live Vulkan & DX12 game), then make C daemon default on Windows releases.
3. **Auto-enable evaluation & UX:** Evaluate enabling `XMX_OPENCL=1` automatically on Linux Intel Xe2 GPUs and exposing async/OpenCL toggles in `nr-panel`/`nr-setup`.
4. **Embeddable C engine / OptiScaler integration:** Keep `src/engine` cleanly decoupled from IPC/daemon so in-process execution remains straightforward.
5. **Hardware breadth:** Track Arc A-series reports via `nr_gpu_probe` (`coopmat_probe`).

## Research & History Pointers

- `notes/INDEX.md` — topic map of all engineering notes and settled measurements.
- `notes/MODEL-SPEC.txt` — recovered 71-block / 31-block model specification.
- `notes/reference/` — static PTX/PE/tensor/coopmat tables and reproduction notes.
- `notes/measurements/players.json` — player & local benchmark database (drives `docs/SETTINGS.md`).
- `notes/archive/` — historical `handoff/`, `phases/` (`phase0`–`phase76`), `improve/`, and `topics/`.
