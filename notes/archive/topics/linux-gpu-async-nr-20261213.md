# Linux GPU-Shared Decoupled Async NR (`NR_LAYER_GPU_ASYNC=1`)

2026-12-13. Implements and verifies non-blocking decoupled neural-rendering presentation inside the Linux Vulkan layer (`nr_layer`), eliminating the synchronous present stall that previously capped game FPS at `1000 / (T_game + T_nr)`.

---

## 1. Motivation

On synchronous GPU-shared transport (`NR_GPU_TRANSPORT=1`, `NR_LAYER_GPU_ASYNC=0`), every `vkQueuePresentKHR` waits for the daemon to finish the full neural-network pass before presenting the swapchain image. On an Intel Arc 140V running Preset B at `rs=0.4`:

- 720p (`512x288` field): `T_nr ~ 13.5–17 ms` -> game capped at ~38–55 FPS even when the game itself renders in 2–6 ms.
- 1080p (`768x432` field): `T_nr ~ 25–26 ms` -> game capped at ~20–29 FPS even when the game renders at 60–90+ FPS.

With decoupled async presentation (`NR_LAYER_GPU_ASYNC=1`), the game submits frames to `nr_daemon` whenever the async worker slot is free, never blocks `vkQueuePresentKHR` waiting for inference, and composites the latest completed NR output via a fast compute delta-application shader (`layer_async.comp`, ~0.2 ms) onto the current swapchain image.

---

## 2. Implementation Summary

- **Compute shader:** `src/engine/shaders/layer_async.comp` (compiled via `cmake/shaders.cmake` into SPIR-V embedded in `nr_layer` / `nr_layer32`).
  - Applies the cached NR residual `delta = nr_out - nr_in` (clamped and blended onto the live game swapchain image) on the GPU in a single dispatch, preserving HUD/motion responsiveness between NR updates while keeping the neural look continuous.
- **Layer async module:** `src/layer/nr_layer_async.h`, `src/layer/nr_layer_async.c`, integrated into `src/layer/nr_layer_state.h` and `src/layer/nr_layer.c`.
  - Background worker thread handles IPC round-trips to `nr_daemon` (`nr_gpu_bridge.h`, `nr_gpu_rpc.h`) using double-buffered shared GPU slots (`OPAQUE_FD` + binary semaphores).
  - Strictly preserves Vulkan queue/semaphore ownership rules: game's present wait semaphores are consumed cleanly once on the layer's compute submit, no `vkQueueWaitIdle` stalls, full resource teardown on swapchain recreation / device destroy.
  - Combines cleanly with `XMX_QUEUE_FAMILY=compute` on `nr_daemon`, placing NR inference on Intel Xe2's dedicated Compute Command Streamer (`ccs`) while the game + async composite execute on the 3D Render Command Streamer (`rcs`).
- **Automated test suite:** `tests/layer/test_gpu_async.py` (registered as `layer_gpu_async` in `tests/run_tests.py` and `tests/CMakeLists.txt`).

---

## 3. Verified Results (Arc 140V, Preset B, `rs=0.4`, `XMX_QUEUE_FAMILY=compute`)

Measured via `tests/layer/test_gpu_async.py` (headless swapchain with realistic synthetic light/heavy render loads, real `nr_daemon`, real `libnr_layer.so`):

| Workload (Preset B, `rs=0.4`) | Sync GPU-Shared (`NR_LAYER_GPU_ASYNC=0`) | Async GPU-Shared (`NR_LAYER_GPU_ASYNC=1`) | Game FPS Speedup |
| --- | --- | --- | --- |
| **720p light render** | `54.6 FPS` | **`179.5 FPS`** | **`3.29x`** |
| **720p heavy render** | `37.8 FPS` | **`80.8 FPS`** | **`2.14x`** |
| **1080p light render** | `29.4 FPS` | **`89.6 FPS`** | **`3.05x`** |
| **1080p heavy render** | `19.9 FPS` | **`38.6 FPS`** | **`1.94x`** |

### Correctness & Validation Checks

- `make` (64-bit `libnr_layer.so` + 32-bit `libnr_layer32.so` + `nr_daemon`): **0 warnings**.
- `ctest -L host`: **10/10 pass**.
- `XMX_STAGING=1 make test-gpu TEST_ARGS="--here"`: **48/48 pass**.
- `layer_gpu_async`, `layer_present`, and `test_present.py --negative-control`: **all pass**.
- **Khronos Vulkan Validation + Synchronization Validation (`VK_LAYER_KHRONOS_validation`)**: **0 errors, 0 sync hazards**.

### Live Steam Game Verification

- **Dead or Alive 5 Last Round** (32-bit DX9 via DXVK in Steam Linux Runtime + Proton Experimental, `1280x720`, Preset B, `render_scale=0.4`, `NR_GPU_TRANSPORT=1 NR_LAYER_GPU_ASYNC=1 XMX_OPENCL=1 XMX_QUEUE_FAMILY=compute`):
  - **10,836 game presents** (`delivered=10,836`, `undelivered=0`, 0 fallbacks, 0 errors), **`[nr_layer] gpu-async ready: 1280x720 flow=1 cadence=1`**.
  - Present-thread cost (`nr_layer_timing`, 271 windows): **`request p50 = 0.102 ms`**, **`p95 = 0.240 ms`**.
  - **7,992 neural frames completed asynchronously** (`net p50 = 9.0 ms`, `daemon total p50 = 20.0 ms`, `compose = 0.55 ms`, `1.36` presents per NR update, `~48.9 NR/s` daemon throughput).
- **Cyberpunk 2077** (64-bit DX12 via VKD3D-Proton, `1920x1080`, `VKD3D_CONFIG=nodxr`, Preset B, `render_scale=0.4`):
  - Uncovered and fixed two real-world Mesa ANV `00-anv-defaults.conf` interactions in `src/ipc/nr_gpu_bridge.h`:
    1. `force_vk_vendor=-1` (`0xffffffff`) on Cyberpunk 2077 (and Witcher 3, RDR2, Spider-Man, Silent Hill 2, etc.) -> accept `VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA` / `VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS` alongside `0x8086`.
    2. `anv_fake_image_compression_control_xe2_plus=false` for `engine_name_match="vkd3d|DXVK"` made compressed `mt[0]` usable in the game (`bits=0x7`) while non-vkd3d `nr_daemon` rejected `mt[0]` (`bits=0x6`, `VK_ERROR_INVALID_EXTERNAL_HANDLE`) -> prefer uncompressed `DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT` (`mt[1]`, heap `>= 512 MiB`) on Linux export.
  - With both fixes: **9,116 / 9,116 presents** in `mode=async, transport=gpu` (`0` fallbacks, `0` errors), layer **`request p50 = 0.057 ms`** (`p95 = 0.110 ms`) vs **`24.7–42.1 ms`** in sync host sessions (markedly smoother frame pacing).
  - Under 100% 1080p iGPU saturation in-world, daemon cycle was **`129 ms` p50** (`prep = 65.0 ms` waiting on Cyberpunk's deep 2–3-frame `rcs` render queue + `net = 61.0 ms` sharing Xe2 cores/LPDDR5X + `compose = 1.15 ms`, ~7.8 NR updates/s), causing noticeable NR lag on fast first-person camera turns.

### Lag-Reduction Pass: Completed-Frame Copy-Queue (`bcs`) Launch + Global Camera-Pan Flow

1. **Non-graphics copy-queue (`bcs`/`ccs`) completed-frame launch** (`nr_layer_async.{h,c}`, `nr_layer.c`, `NR_LAYER_GPU_ASYNC_COPY_QUEUE=1` default):
   - Expanded `cur_bufs` ring to 5 `CONCURRENT` slots + double-buffered `harvest_in/out` slots.
   - Harvests completed daemon outputs and launches new daemon jobs from the most recently retired `cur_buf` slot on a non-graphics transfer queue (`bcs` family 2 preferred; falls back to `ccs` family 1, or single-queue path when unavailable / disabled via `NR_LAYER_GPU_ASYNC_COPY_QUEUE=0`).
   - When the game itself claims the sole `bcs` queue (as VKD3D-Proton / Cyberpunk 2077 does), `nr_CreateDevice` shares `(cand, 0)` safely via a per-queue mutex wrapped around `vkQueueSubmit`, `vkQueueSubmit2{,KHR}`, `vkQueueBindSparse`, and `vkQueueWaitIdle` (`copy_q=2(shared)`).
   - Verified with **0 issues** under Khronos Validation + Synchronization Validation in both private and VKD3D-like shared modes (`tests/layer/test_gpu_async.py` 10/10 pass).
2. **Global camera-pan estimation + wider local optical flow + tighter release** (`src/engine/shaders/layer_async.comp`):
   - Added `MODE_GLOBAL_FLOW` (1 workgroup, 64 threads, interior 16×10 grid avoiding perimeter HUD) estimating global camera pan up to **`±144×±80 px`**.
   - `MODE_FLOW` seeds local `±32 px` search around the global pan vector (total reach **`±176×±112 px`**) while still probing `(0,0)` for static HUD/foreground; `MODE_APPLY` adds `0.55 * max3(|c_own - ref_g|)` and tighter defaults (`release_thr=18.0`, `hold_thr=3.0`, `smooth_alpha=0.80`) for clean release on disoccluded/fast-changing edges.
   - **Quantitative 96×24 px fast camera-pan + static HUD test** (`1280×720`, Preset B `rs=0.4`, no new daemon launch after pan):
     - Overlap scene region: `flow=0` **`34.48 dB`**, `edit_corr=+0.102` vs new `flow=1` **`45.11 dB` (`+10.6 dB`)**, **`edit_corr=+0.956`** (`99.4%` of NR residual preserved).
     - Static HUD box during 96 px pan: **`44.84 dB`**, **`edit_corr=+0.986`** (locked crisp, no warping smear).
     - Newly disoccluded 96 px edge: **`0.09 / 255`** mean diff from raw (clean release, zero ghosting).
3. **Intel Xe2 (Lunar Lake Arc 140V) GuC `rcs ↔ ccs` scheduling characterization** (`1920×1080`, 100%-GPU saturated synthetic 60 FPS load, 210 presents, Preset B):
   - Intel `xe` DRM configures `timeslice_duration_us = 1000` (1 ms) for same-engine preemption (`rcs ↔ rcs`), while cross-engine `rcs ↔ ccs` transitions wait ~60 ms for `rcs` pipeline drain.

| Mode (`1920×1080`, 100% GPU load, 210 presents) | Game FPS | NR Harvests | NR Rate | `avg_submit` | Notes |
| --- | ---: | ---: | ---: | ---: | --- |
| `XMX_OPENCL=1`, `ccs`, `rs=0.4`, `copy_q=2` | **60.6** | 20 | 5.8 NR/s | 0.02 ms | `net` preempted mid-pass (`84.3 ms`) |
| **`XMX_OPENCL=1`, `ccs`, `rs=0.3`, `copy_q=2`** | **57.6** | **38 (+90%)** | **10.4 NR/s** | 0.03 ms | `net` fits in 1 GuC quantum (`11.8 ms`) |
| Vulkan `rcs`, `rs=0.4`, `copy_q=-1` (old) | 48.2 | 42 | 9.6 NR/s | 0.03 ms | `prep = 29.6 ms` waiting behind `rcs` |
| **Vulkan `rcs`, `rs=0.4`, `copy_q=2` (new)** | 42.7 | **57 (+36%)** | **11.6 NR/s** | 0.03 ms | **`prep = 3.8 ms` (`7.8x` lower)** |
| **Vulkan `rcs`, `rs=0.3`, `copy_q=2` (new)** | 41.0 | **85 (+102%)** | **16.6 NR/s** | 0.03 ms | Every 2.5 game frames |

4. **Post-optimization live Cyberpunk 2077 comparison (`1920×1080`, `VKD3D_CONFIG=nodxr`, Arc 140V, Preset B, optimized OpenCL Xe2):**
   - **Sync `--opencl` (16,219 frames, zero visual lag):**
     - `rs=0.30` (`576×384`, 2,504 frames): **`net p50 = 8.0 ms`**, `prep = 18.4 ms`, `total = 28.0 ms` (**`35.7 FPS`**).
     - `rs=0.40` (`768×448`, 12,130 frames): **`net p50 = 12.0 ms`** (`p95 = 13.0 ms`), `prep = 20.1 ms`, `total = 33.0 ms` (**`30.3 FPS`**).
     - `rs=0.45` (`896×512`): **`net p50 = 14.0 ms`**, `total = 36.0 ms` (`27.8 FPS`); `rs=1.00` (`1920×1152`, 345 frames): `net = 85.0 ms`, `total = 111.0 ms` (`9.0 FPS`).
   - **Async `--opencl --async` (`rs=0.30`, 2,559 frames):**
     - Copy-queue `bcs` cut `prep` from `65.0 ms` down to **`14.6 ms` (`4.5x` better)**.
     - However, with Cyberpunk 2077 saturating 100% of the 8 Xe2 cores and 105 GB/s LPDDR5X on `rcs`, `ccs` time-slicing stretched the `8.0 ms` network to **`net p50 = 73.0 ms`** (`p95 = 77.0 ms`, `total = 92.0 ms`, `~10.9 NR/s`), so neural updates still lagged visibly on fast camera movement.
   - **Practical verdict:** keep **`--async` as an opt-in mode** for games with spare GPU headroom / FPS cap (like DOA5 LR at 720p: `net = 9.0 ms`, `~50 NR/s`) or higher-core discrete Arc B-series cards; recommend **synchronous `--opencl`** as the primary fast path for 100%-GPU-bound AAA titles on iGPU.

---

## 4. Usage

Enable per game via `nr-run` (or persist via `nr-setup --backend opencl --async`):

```sh
nr-run --opencl --async <game>   # auto-sets XMX_QUEUE_FAMILY=compute
```

For 100%-GPU-bound AAA games on iGPU where synchronous zero-lag updates are preferred, use `nr-run --opencl <game>` alone.
