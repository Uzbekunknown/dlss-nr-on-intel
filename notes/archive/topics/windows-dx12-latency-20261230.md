# Windows DX12 Latency Reduction (`perf/dx12-latency`)

2026-12-30. Measured on Intel Core Ultra 7 256V / Arc 140V (8 GB, Windows 11, driver 32.0.101.9261) on branch `perf/dx12-latency` branched off `perf/xe2-research-0011` (`a2f8776`).

---

## 1. Summary of Changes

### Synchronous DX12 zero-lag wins (`a090f89`)
1. **FSR 3.1 / `NR + FSR` typed FP16 UAV `shrink_texture` (`src/dx12/nr_xess.c`, `src/dx12/nr_xess.hlsl`):**
   - Removed the `strcmp(upscaler, "XeSS")` gate in `texture_view()` so FSR 3.1, OptiScaler `NR + FSR`, and custom upscalers share the direct typed FP16 UAV path instead of two full-resolution texture↔buffer copies.
   - Added `UNORDERED_ACCESS` transition-in/out when `frame_at != UNORDERED_ACCESS`, keeping both halves' resource-state contracts intact.
   - In `SPREAD_TEXTURE`, skipped redundant FP16 UAV writes when `!changed && !any(c.rgb < 0)`.
2. **Duplicate daemon image passes skipped at 1:1 (`src/engine/nr_image_c.h`, `src/engine/nr_image_c.c`):**
   - Added `nr_img_follow_record_direct()` accepting an optional `history_inner_buf`.
   - When `aw == iw && ah == ih` and `decode` already produced `p->active_buf`, skipped redundant `inner_decode` and `history_resize` passes by passing `p->active_buf`, `p->previous_active_buf`, and `p->previous_neural_buf` directly (including the non-motion `cut` delta branch).
3. **Speculative `pre[h_spec]` chaining on OpenCL frames (`src/engine/libxmx.c`):**
   - In `xmx_frame_run()`, for OpenCL network graphs (`cl_id_plus1 > 0`), chained the predicted `pre[h_spec]` onto Vulkan Submission 1 (saving one Vulkan submit + CPU fence wait per steady frame) while keeping `struct xmx_frame_args` / `xmx_frame_result` ABI-unchanged and preserving exact `pre`/`net`/`post` timestamps via `batch.last_cl_ms`.

### Decoupled non-blocking DX12 `shrink-async` pipeline (`7f5e63f`, `cf9eedd`, `2763a9a`)
1. **Four new HLSL passes (`src/dx12/nr_xess.hlsl`, `packaging/windows/build_xess.bat`):**
   - `HARVEST_ASYNC`: promotes a completed daemon frame (`given`, `answer`, `tracker_inflight`) from shared buffers into persistent shrink-extent anchor buffers when stamped and not discarded by `resetHistory`.
   - `TRACK_ASYNC`: advances ping-pong `tracker_ready` and `tracker_inflight` offsets in shrink-pixel units, zeroes `tracker_inflight` on new launch, and clears `ready_meta` on cut.
   - `SPREAD_ASYNC` / `SPREAD_ASYNC_TEXTURE`: warps the latest harvested shrink-res residual along `tracker_ready` with smooth color-likeness disocclusion release (`async_match_from`/`async_match_to`, defaults `0.06`/`0.18`).
2. **Zero-race fence invariant & bounded max-lag yield (`src/dx12/nr_xess.c`):**
   - `async=0|1|N` (`nr-xess.txt`, default `0`, live-reread) launches non-blocking cuts (`Signal(V)` with no `Wait(V+1)`) when idle; `cut.gpu.input`/`cut.gpu.output` are never touched until `GetCompletedValue(fence) >= inflight_value + 1`.
   - `async_max_lag=N` (default `3`, `0` = unbounded) inserts a single bounded `Wait(inflight_value + 1)` + GPU-side harvest once a launch has been in flight for `N` frames, preventing Windows WDDM from starving the background daemon process.
   - `drop_handover` clears `inflight_value` / `wait_queued` if an unexecuted command list is reset; switching `async` off live drains any in-flight job before resuming sync.
3. **OpenCL queue priority hints (`src/engine/nr_opencl_xe2.c`):**
   - Wired `XMX_QUEUE_PRIORITY=low|medium|high|realtime` to `CL_QUEUE_PRIORITY_KHR` (`cl_khr_priority_hints`), falling back cleanly if rejected.
4. **OptiScaler v10 live UI & replay flag (`src/dx12/nr_opti.c`, `tests/dx12/replay_nr_xess.c`):**
   - Added live **Async (low latency)** checkbox in OptiScaler's `NR` tab (persisting `async=` in `nr-xess.txt` without clobbering other keys) and `(async)` indicator in `status_line()`.
   - Added `--async N` and `--async-max-lag N` CLI flags to `replay_nr_xess.c`.

---

## 2. Offline Hogwarts Legacy Replay (1920×1080, 200 frames, B@0.4, OpenCL Fast)

`replay_nr_xess.exe` against `nr_daemon.exe` (`--interval 0 --no-prime`, `after20` medians over frames 20–199, PSNR vs `s1` sync output):

| Run | Replay med (ms) | p95 (ms) | Mean (ms) | Daemon `prep` / `net` / `comp` / `work` (ms) | NR frames | Quality vs `s1` |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Baseline sync (`a2f8776`) | 14.950 | 16.197 | 14.998 | 1.157 / 8.0 / 0.389 / 10.408 | 197 | ref |
| **Step 1 sync (`a090f89`)** | **14.311** | **15.586** | **14.426** | **0.917 / 8.0 / 0.391 / 10.092** | 197 | **20/20 SHA-256 exact** |
| Async `lag=0` (unbounded) | 4.447 | 6.612 | 4.637 | 1.792 / 22.0 / 0.452 / 24.994 | 32 | 42.58 dB med (31.77 min) |
| **Async `lag=3` (default)** | **4.322** | **5.539** | **4.407** | — | **98 (3.06×)** | **47.51 dB med (46.08 min)** |

---

## 3. Live Cyberpunk 2077 (`-benchmark`, 1920×1080, B@0.4, OpenCL Fast, XeFG On)

All runs completed with `0` daemon errors, `0` declined frames, and SHA-256 verified restoration of the game directory.

| Mode | Display FPS | Min / Max FPS | Rendered `mean` / `med` / `p95` / `p99` (ms) | `>66.7 ms` | Daemon `work` / `net` / `prep` / `comp` (ms) | `NR/s` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Prior `rel-0011` `NR + XeSS` Sync | 30.79 | 18.08 / 51.02 | — | — | — | — |
| Prior `rel-0011` `NR + FSR` Sync | 20.96 | 8.14 / 55.05 | — | — | — | — |
| **`NR + XeSS` Sync (`a090f89`+)** | **34.56 (+12.2%)** | 21.00 / 60.10 | 57.87 / 53.74 / 95.23 / 142.09 | 272 / 1206 | 17.1 / 14.0 / 1.2 / 0.5 | 15–17 |
| **`NR + XeSS` Sync (`ccs`, `high`)** | **34.76 (+12.9%)** | 23.94 / 49.58 | 57.52 / 53.55 / 83.55 / 130.80 | 205 / 1184 | 17.7 / 15.0 / 1.2 / 0.5 | 13–16 |
| **`NR + FSR` Sync (direct UAV)** | **26.37 (+25.8%)** | 12.16 / 59.21 | 75.82 / 60.31 / 164.51 / 260.36 | 459 / 1148 | 19.3 / 16.0 / 1.3 / 0.5 | 12–17 |
| `NR + XeSS` Async `lag=0` (default) | 37.30 | 23.29 / 62.06 | 53.62 / 51.05 / 85.87 / 107.20 | 259 / 1271 | 1434.2 / 1108.5 / 111.2 / 0.6 | 0.4–0.6 |
| `NR + XeSS` Async `lag=0` (`ccs`) | 32.57 | 19.97 / 59.76 | 61.39 / 55.77 / 100.13 / 179.28 | 355 / 1197 | 1600.0 / 1152.0 / 152.8 / 0.6 | 0.4–0.6 |
| `NR + XeSS` Async `lag=0` (`high`) | 39.14 | 24.36 / 65.26 | 51.10 / 48.72 / 82.10 / 116.36 | 193 / 1332 | 1045.1 / 830.0 / 80.1 / 0.5 | 0.6–1.0 |
| **`NR + XeSS` Async `lag=3` (`high`)** | **50.44 (+63.8%)** | **29.33 / 95.65** | **39.64 / 34.82 / 68.18 / 95.35** | **93 / 1665** | **119.7 / 16.0 / 97.8 / 0.4** | **3.6–4.2** |
| **`NR + FSR` Async `lag=3` (`high`)** | **49.73 (+137.3%)** | **29.03 / 84.53** | **40.19 / 34.67 / 68.90 / 91.93** | **101 / 1646** | **119.8 / 15.0 / 101.0 / 0.5** | **3.6–4.0** |

### Key Finding: Windows WDDM Starvation under Unbounded Async
- With `async_max_lag=0`, Cyberpunk 2077 submits 3D frames continuously at 100% GPU saturation without yielding its queue; Windows WDDM starves the background `nr_daemon` process for **0.8–2.9 s per frame** (`prep` 1.2 → 80–153 ms, `net` 14 → 830–1152 ms), even with `XMX_QUEUE_FAMILY=compute` or `XMX_QUEUE_PRIORITY=high`.
- Adding a single bounded `Wait(inflight_value + 1)` every `async_max_lag=3` frames breaks the starvation completely:
  - OpenCL `net` immediately drops back to full speed (**`15–16 ms`** vs `830–1152 ms`), while `prep` reflects waiting until the bounded yield.
  - `NR/s` increases **7×** (`0.4–0.6 → 3.6–4.2 NR/s`), queue-to-reply drops **10×** (`1.8–2.9 s → 190–221 ms`), **and** display FPS jumps to **`50.44` (`NR + XeSS`) / `49.73` (`NR + FSR`)** with **4–6.5× fewer frames over 66.7 ms**.
- `nr-xess-fsr_sync.log` confirmed `shrink: accessing FSR's FP16 output directly for SHRINK and SPREAD`.

---

## 4. Verification

- `cmake --build work\cmake-msvc --config Release` and `packaging\windows\build_xess.bat`: 0 warnings across HLSL, C, and C++.
- `test_nr_xess.exe`: all passed, including FSR 3.1 direct FP16 UAV (`UNORDERED_ACCESS` and `PIXEL_COMPUTE_READ`) and all 7 async tests (non-blocking launch, harvest + motion-warped carry, disocclusion release, `resetHistory`, FSR 3.1 direct UAV async, bounded `async_max_lag` wait with no duplicate harvest, and `drop_handover` cleanup).
- `test_nr_opti.exe`, `test_xess_panel.exe`: all passed (0 failures).
- `test_image_c.py`, `test_opencl_xe2.py` (100.000% Exact), `test_daemon_c.py`: all passed.
