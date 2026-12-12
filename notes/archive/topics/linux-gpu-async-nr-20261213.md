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
  - Under 100% 1080p iGPU saturation in-world, daemon cycle was **`129 ms` p50** (`prep = 65.0 ms` waiting on Cyberpunk's deep 2–3-frame `rcs` render queue + `net = 61.0 ms` sharing Xe2 cores/LPDDR5X + `compose = 1.15 ms`, ~7.8 NR updates/s), causing noticeable NR lag on fast first-person camera turns (next target: launch daemon from most recently completed `cur_buf` slot to eliminate the 65 ms `rcs` wait and widen optical-flow / global camera-pan search beyond `±32 px`).

---

## 4. Usage & Combined Roadmap

Enable in `nr-run` or game launch options:

```sh
NR_GPU_TRANSPORT=1 NR_LAYER_GPU_ASYNC=1 XMX_QUEUE_FAMILY=compute nr-run ...
```

Paired with the OpenCL Xe2 2D-Block-IO + DPAS backend (`notes/archive/topics/opencl-xe2-2d-block-dpas-20261213.md`), the two advances are strictly orthogonal:

- **Decoupled Async NR** removes the present stall so game frame rate approaches native (`1.94–3.29x` higher FPS).
- **OpenCL Xe2 (`libxmx_cl`)** accelerates the background neural network on `ccs` by **`1.60–1.90x`**, cutting the age of the cached NR delta in half (~62 Hz neural refresh at 1080p Preset B, ~120 Hz at 720p Preset B on Arc 140V).
