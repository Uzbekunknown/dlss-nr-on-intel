# Project State

*Authoritative snapshot of what works today, active priorities, and platform traps. Keep under 150 lines; update in place rather than appending logs. Historical logs live in `notes/archive/handoff/`.*

## Platform Status (as of 2026-12-14)

### Linux
- **Daemon:** Native C daemon (`work/nr_daemon`) is the default in `nr-run` and Linux releases (`NR_DAEMON_NATIVE=0` falls back to Python daemon on systems with glibc < 2.38). Byte-identical to the Python daemon; `libnr_image` and `nr_daemon` avoid glibc 2.43 `sqrtf` symbol dependency via `-fno-math-errno`.
- **Vulkan layer:** 64-bit (`work/libnr_layer.so`) and 32-bit (`work/libnr_layer32.so` for 32-bit DXVK/Proton games).
- **GPU shared transport:** Default on (`NR_GPU_TRANSPORT=1` in `nr-run`). Uses Vulkan opaque FD buffers and binary semaphores over Unix socket `SCM_RIGHTS`; Vulkan 1.0 or non-SDR swapchains fall back cleanly to host frames (`NR_GPU_TRANSPORT=0` forces host path).
  - Verified headless A/B (`test_present`, Arc 140V, B@0.4, `performance`): 720p **−2.4 to −2.9 ms/frame (−12–14%)**, 1080p **−3.7 to −4.5 ms/frame (−10–12%)**.
  - Verified live in **Dead or Alive 5 LR** (32-bit DXVK, 1280×720) and **Cyberpunk 2077** (64-bit DX12 via VKD3D-Proton, 1920×1080, `VKD3D_CONFIG=nodxr`): `nr_gpu_bridge.h` handles Mesa ANV's `00-anv-defaults.conf` overrides (`force_vk_vendor=-1` via `VK_DRIVER_ID_INTEL_*`, and `anv_fake_image_compression_control_xe2_plus=false` for `vkd3d|DXVK` by preferring uncompressed `DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT` export memory on Linux).
- **Decoupled async GPU presentation (opt-in `--async` / `NR_LAYER_GPU_ASYNC=1`):** Implemented in `nr_layer` (`nr_layer_async.{h,c}` + `layer_async.comp`, tested via `tests/layer/test_gpu_async.py` 10/10, Khronos Validation + Sync Validation 0 issues). Non-blocking `vkQueuePresentKHR` paired with completed-frame non-graphics copy-queue (`bcs`, including VKD3D-safe `copy_q=2(shared)`) launch (`NR_LAYER_GPU_ASYNC_COPY_QUEUE=1` default) and global camera-pan (`±144×±80 px` global + `±176×±112 px` local flow with static-HUD lock; 96×24 px pan test: **`+10.6 dB`**, `edit_corr=+0.956`, HUD `+0.986`, disoccluded border `0.09/255`). Best suited for games with spare GPU headroom / FPS cap: live in **DOA5 LR** (32-bit DXVK, 1280×720, 10,836 presents, `request p50 = 0.102 ms`, `net p50 = 9.0 ms`, `~50 NR/s`). In 100%-GPU-bound AAA titles on an 8-core iGPU (**Cyberpunk 2077** 1080p, 2,559 async frames at `rs=0.3`), copy-queue cut `prep` `65.0 → 14.6 ms` (`4.5×`), but `rcs`/`ccs` Xe-core contention stretched `net` to `73.0 ms` (`~10.9 NR/s`), making **synchronous `--opencl` preferable** for 100%-GPU-bound iGPU play (`notes/archive/topics/linux-gpu-async-nr-20261213.md`).
- **OpenCL Xe2 backend (opt-in `--opencl` / `XMX_OPENCL=1`, recommended on Xe2 Linux):** Implemented inside `libxmx` (`src/engine/nr_opencl_xe2.{h,c}` + `src/engine/opencl/xe2_kernels.cl`) via `dlopen("libOpenCL.so.1")` with ISA binary disk cache, zero-copy Vulkan `OPAQUE_FD` DMA-BUF import, 2-pass graph-liveness kernel fusion (C=32/64/128 mega-blocks, `ffn_mix_c64/c128`, `64x32` E4M3 GEMMs, hardware 2D-block border zero-padding, 0 spills across all 37 kernels). Verified **100% bit-exact** (`test_opencl_xe2`, `test_net_c` 8/8, `test_image_c` 26 frames, `test_daemon_c` 18 frames, Preset B & Preset A, `max_err=0.000000`, `RGB PSNR=inf dB`). Locked-1950 MHz Arc 140V end-to-end sync (`nr_daemon` + `nr_layer` GPU-shared): **720p B@0.4 `14.20 → 7.99 ms` (`70.2 → 125.0 FPS`, `1.78×`)**, **1080p B@0.4 `27.58 → 14.07 ms` (`36.2 → 70.9 FPS`, `1.96×`, `11.39 ms` OpenCL span)**, **1080p B@0.3 `20.32 → 10.78 ms` (`92.8 FPS`, `1.88×`)**, **720p B@1.0 `72.56 → 34.59 ms` (`28.8 FPS`, `2.10×`)**, **1080p B@1.0 `147.96 → 75.11 ms` (`13.3 FPS`, `1.97×`)**, **720p A@0.4 `27.07 → 14.20 ms` (`70.3 FPS`, `1.91×`)**, **1080p A@0.4 `49.42 → 23.57 ms` (`42.5 FPS`, `2.10×`)**. Live sync in **Cyberpunk 2077** (`1920×1080`, 16,219 frames, zero lag): `rs=0.3` **`net=8.0 ms`** (`35.7 FPS`), `rs=0.4` **`net=12.0 ms`** (`30.3 FPS`, vs `16–17 ms` pre-opt / `26 ms` Vulkan), `rs=1.0` `net=85.0 ms` (`9.0 FPS`) (`notes/archive/topics/opencl-xe2-2d-block-dpas-20261213.md`).
- **Release packaging & Linux UX:** `nr-setup` (`--backend vulkan|opencl|opencl-fast`, `--async`/`--sync`) + `nr-run` (`--opencl`, `--opencl-fast`, `--vulkan`, `--async` with automatic `XMX_QUEUE_FAMILY=compute`, `--sync`) + `nr-toggle` / `nr-panel` (shows active OpenCL badge) / `nr-ctl` (`report` includes `libxmx:` backend line) (`docs/LINUX-QUICKSTART.md`).

### Windows
- **Vulkan layer & proxies:** `nr_layer.dll` / `nr_layer32.dll` + `nr_vulkan_proxy.dll` / `nr_vulkan_proxy32.dll` (MSVC x64 & x86, 0 warnings).
- **DX12 proxies:** XeSS proxy (`nr_xess.dll`) and FSR 3.1 / OptiScaler custom upscaler proxy (`nr_ffx.dll`) + DXGI present probe (`nr_present_probe.exe`).
- **In-game overlay:** Dear ImGui 1.93.0 (vendored pristine in `third_party/imgui/`) rendered via Vulkan (`menu.spv` / `menu_rgb10a2.spv`) or D3D12 (`nr_menu_ui_d3d12.hlsl`), 4 languages (EN/ZH/RU/ES).
- **GPU shared transport:** Win32 opaque handles + semaphores, enabled by default.
- **OpenCL Xe2 backend (opt-in `XMX_OPENCL=1` / Setup checkbox):** Ported into `libxmx.dll` (`src/engine/nr_opencl_xe2.{h,c}`, `src/engine/libxmx.c`, MSVC x64/x86 0 warnings) via dynamic `LoadLibraryA("OpenCL.dll")` (zero build-time OpenCL SDK dependency), 16-byte-wrapped embedded OpenCL source (`cmake/embed_text.cmake`), `%TEMP%` ISA binary cache, and a two-tier Vulkan↔OpenCL bridge: zero-copy `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32` (`win32-nt` on `XMX_BUF_DEVICE` `kind==3`, avoiding an Intel `igvk64` `vkBindBufferMemory` crash on `HOST_VISIBLE` exported memory) with automatic shadow sync for host-mapped buffers (`kind==1/2`) or drivers without external memory import. Exposed as an opt-in checkbox (`opencl_xe2` → `XMX_OPENCL=1`) in `windows-wizard.ps1` / `windows_wizard_core.py` (EN/RU/ES/ZH, tested in `test_windows_wizard.py`). Verified **100% bit-exact** on live Windows Intel Arc 140V (`32.0.101.9150`): `test_opencl_xe2.py` 6/6 (`win32-nt` + `host-shadow`, `max_err=0.000000`), `test_image_c.py` 26/26 frames exact (`win32-nt`), `test_daemon_c.py` CPU/GPU/C byte-identical (18 frames). Measured `speed_test.py --preset B --path gpu` (Arc 140V, `32.0.101.9150`): **720p B@0.4 `11.6 → 8.9 ms` (`86 → 112 FPS`, `fast: 8.3 ms / 121 FPS`)**, **1080p B@0.4 `22.1 → 15.1 ms` (`45 → 66 FPS`, `1.46×`; net `19.9 → 12.8 ms`, `1.55×`; `fast: 13.9 ms / 72 FPS`)**, **720p B@1.0 `56.2 → 37.7 ms` (`17.8 → 26.5 FPS`, `1.49×`; `fast: 32.8 ms / 30.5 FPS`)**. Verified live with zero refusals/fallbacks (`interop=win32-nt, cache=hit`):
  - **Mortal Kombat 11** (`DXVK`, 1280×720, Preset B, `gpu-shared`): Vulkan baseline (Python) `50.5 FPS` (`19 ms` frame, `11 ms` net) vs `XMX_OPENCL=1` + `nr_daemon.exe` **`57.0 FPS`** (`16 ms` frame, `9 ms` net, 1,711 frames / 30 s).
  - **Hogwarts Legacy** (DX12 FSR 3.1 proxy `nr_ffx.dll`, 1680×1050 → 688×430 shrink, Preset B, `render_scale 0.4`, `nr_daemon.exe`, `history=moved`). Nine 5 s intervals per mode on the same save yielded **29.93 FPS** on Vulkan (1,347 frames), **35.44 FPS** with `XMX_OPENCL=1` (1,595 frames, +18.4%) and **36.78 FPS** with `XMX_OPENCL=fast` (1,655 frames, +22.9%). Median copy-to-answer times across those intervals were 32, 32 and 26 ms, respectively. Across the full runs, median network times were 19, 13 and 12 ms over 3,466, 3,991 and 4,198 frames, with zero declines.
- **Daemon & setup:** Shipped Windows releases still launch the Python daemon (`NR-Setup.exe` + `windows-wizard.ps1` + bundled embeddable Python + DXVK). Native `nr_daemon.exe` compiles cleanly under MSVC (0 warnings), passes full CPU/GPU/C byte-parity on Windows (`test_daemon_c.py`), and has been verified live with `XMX_OPENCL=1` in both **Mortal Kombat 11** (DXVK) and **Hogwarts Legacy** (DX12 FSR 3.1). Hogwarts Legacy also passed with `XMX_OPENCL=fast`.

### CI (`.github/workflows/checks.yml`)
- Runs on pushes to `newnr`, `ci`, and PRs:
  - **Linux (gcc):** `make` (0 warnings) + `run_tests.py --only cpu --here`.
  - **Windows (MSVC):** x64 + x86 build + XeSS/FSR proxies (0 warnings) + `run_tests.py --only cpu --here`.

## Known Traps & Platform Quirks

- **Dead or Alive 5 LR on Proton:** Requires `PROTON_NO_ESYNC=1 PROTON_NO_FSYNC=1` with the Vulkan layer enabled, otherwise swapchain creation stalls on a white window (`futex_wait_multiple`).
- **DOOM (2016):** Requests Vulkan 1.0, so GPU shared transport (requires Vulkan 1.1+) automatically falls back to host frames; use a Vulkan 1.1+ title (e.g., DOA5 LR via DXVK or a VKD3D-Proton title) to test GPU transport live.
- **Cyberpunk 2077 (VKD3D-Proton, Linux):** RT Ultra triggers a kernel RCS reset even without NR; pass `VKD3D_CONFIG=nodxr` (or disable RT in-game). Mesa ANV's `00-anv-defaults.conf` overrides (`force_vk_vendor=-1` and `anv_fake_image_compression_control_xe2_plus=false` for `vkd3d|DXVK`) are handled automatically by `nr_gpu_bridge.h`.
- **Windows Intel Vulkan `OPAQUE_WIN32` export:** Intel's Windows Vulkan driver (`igvk64` `32.0.101.9150`) crashes in `vkBindBufferMemory` (`0xC0000005`) if `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT` is attached to `HOST_VISIBLE` memory types (`kind==1/2`); `libxmx.c` exports only `XMX_BUF_DEVICE` (`kind==3`, non-host-visible `DEVICE_LOCAL`) on Windows and uses shadow sync for `kind==1/2`.
- **Windows clean builds:** Delete only `work/cmake-msvc*` (never `work/` as a whole, which holds `work/mlx-dlss`, `work/mlxw`, `work/dxvk`, `work/python`).
- **Release tree sync on Windows:** Updating source files requires syncing into the release directory before testing installed games.

## Active Priorities / Open Work

1. **Windows C daemon rollout:** Ship `nr_daemon.exe` as the default in Windows releases and keep the Python daemon as a fallback.
2. **Discrete GPU & pipeline profiling:** Benchmark `XMX_OPENCL=1` on discrete Arc B580/B570 (`456+ GB/s` GDDR6) and explore moving/fusing resize+RGBA↔FP16 `prep`/`post` into OpenCL if beneficial.
3. **Windows async layer validation:** Test `NR_LAYER_GPU_ASYNC=1` on Intel Windows driver (`test_gpu_async.py` / live Vulkan games) and expose optional toggle if beneficial.
4. **Embeddable C engine / OptiScaler integration:** Keep `src/engine` cleanly decoupled from IPC/daemon so in-process execution remains straightforward.
5. **Hardware breadth:** Track Arc A-series reports via `nr_gpu_probe` (`coopmat_probe`).

## Research & History Pointers

- `notes/INDEX.md` — topic map of all engineering notes and settled measurements.
- `notes/MODEL-SPEC.txt` — recovered 71-block / 31-block model specification.
- `notes/reference/` — static PTX/PE/tensor/coopmat tables and reproduction notes.
- `notes/measurements/players.json` — player & local benchmark database (drives `docs/SETTINGS.md`).
- `notes/archive/` — historical `handoff/`, `phases/` (`phase0`–`phase76`), `improve/`, and `topics/`.
