# Project State

*Authoritative snapshot of what works today, active priorities, and platform traps. Keep under 150 lines; update in place rather than appending logs. Historical logs live in `notes/archive/handoff/`.*

## Platform Status (as of 2026-12-12)

### Linux
- **Daemon:** Native C daemon (`work/nr_daemon`) is the default in `nr-run` and Linux releases (`NR_DAEMON_NATIVE=0` falls back to Python daemon on systems with glibc < 2.38). Byte-identical to the Python daemon; `libnr_image` and `nr_daemon` avoid glibc 2.43 `sqrtf` symbol dependency via `-fno-math-errno`.
- **Vulkan layer:** 64-bit (`work/libnr_layer.so`) and 32-bit (`work/libnr_layer32.so` for 32-bit DXVK/Proton games).
- **GPU shared transport:** Default on (`NR_GPU_TRANSPORT=1` in `nr-run`). Uses Vulkan opaque FD buffers and binary semaphores over Unix socket `SCM_RIGHTS`; Vulkan 1.0 or non-SDR swapchains fall back cleanly to host frames (`NR_GPU_TRANSPORT=0` forces host path).
  - Verified headless A/B (`test_present`, Arc 140V, B@0.4, `performance`): 720p **−2.4 to −2.9 ms/frame (−12–14%)**, 1080p **−3.7 to −4.5 ms/frame (−10–12%)**.
  - Verified live in **Dead or Alive 5 LR** (32-bit DXVK in Steam Linux Runtime 4 + Proton Experimental → 64-bit host `nr_daemon`, 1280×720, B@0.4): **653/653 frames `gpu-shared`** (`sync=semaphore`, 0 fallback, 0 errors), layer `request` p50 **17.20 ms** (~54 FPS) vs **19.72 ms** (~41 FPS) host (**−2.5 to −4.1 ms p50**, **−5.2 ms p95**).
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
- **Cyberpunk 2077 (VKD3D-Proton, Linux):** Previously hit kernel RCS engine reset after ~100–144 frames at 1080p; check again after kernel/Mesa updates or test a lighter DX12 title.
- **Windows clean builds:** Delete only `work/cmake-msvc*` (never `work/` as a whole, which holds `work/mlx-dlss`, `work/mlxw`, `work/dxvk`, `work/python`).
- **Release tree sync on Windows:** Updating source files requires syncing into the release directory before testing installed games.

## Active Priorities / Open Work

1. **Repository restructure (in progress on branch `restructure`):** Clean modular `src/`, separated `tests/`, unified `packaging/` & `tools/`, modular CMake, refreshed docs, verified in CI (Linux + Windows).
2. **Windows C daemon validation:** Run `nr_daemon.exe` GPU/parity/game tests on Intel Windows driver (`test_image_c.py`, `test_daemon_c.py`, live Vulkan & DX12 game), then make C daemon default on Windows releases.
3. **Linux DX12 / VKD3D-Proton coverage:** Verify GPU shared transport on a DX12 game through VKD3D-Proton.
4. **Embeddable C engine / OptiScaler integration:** Keep `src/engine` cleanly decoupled from IPC/daemon so in-process execution remains straightforward.
5. **Hardware breadth:** Track Arc A-series reports via `nr_gpu_probe` (`coopmat_probe`).

## Research & History Pointers

- `notes/INDEX.md` — topic map of all engineering notes and settled measurements.
- `notes/MODEL-SPEC.txt` — recovered 71-block / 31-block model specification.
- `notes/reference/` — static PTX/PE/tensor/coopmat tables and reproduction notes.
- `notes/measurements/players.json` — player & local benchmark database (drives `docs/SETTINGS.md`).
- `notes/archive/` — historical `handoff/`, `phases/` (`phase0`–`phase76`), `improve/`, and `topics/`.
