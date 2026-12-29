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
   - `async_max_lag=N` (default `2`, `0` = unbounded) inserts a single bounded `Wait(inflight_value + 1)` + GPU-side harvest once a launch has been in flight for `N` frames, preventing Windows WDDM from starving the background daemon process.
   - `drop_handover` clears `inflight_value` / `wait_queued` if an unexecuted command list is reset; switching `async` off live drains any in-flight job before resuming sync.
3. **OpenCL queue priority hints & auto-injection (`src/engine/nr_opencl_xe2.c`, `src/dx12/nr_xess.c`):**
   - Wired `XMX_QUEUE_PRIORITY=low|medium|high|realtime` to `CL_QUEUE_PRIORITY_KHR` (`cl_khr_priority_hints`), falling back cleanly if rejected.
   - In `start_daemon()`, when `config.async_cadence > 0` and `nr-env.txt` does not set `XMX_QUEUE_PRIORITY`, automatically injects `XMX_QUEUE_PRIORITY=high` into the daemon's environment.
4. **OptiScaler v10 live UI, Windows Setup & replay flags (`src/dx12/nr_opti.c`, `packaging/windows/windows_wizard_core.py`, `packaging/windows/windows-wizard.ps1`, `tests/dx12/replay_nr_xess.c`):**
   - Added live **Async (low latency)** checkbox and **Async max lag** combo (`1 / 2 / 3 / 4 / Unbounded (0)`, plus a dynamic custom slot for hand-edited values) in OptiScaler's `NR` tab, clearing `cache` when enabling async and displaying `(async, lag N)` / `(async, unbounded)` in `status_line()`.
   - Added matching DX12 **Async, low latency** and **Async max lag** controls (`nr_dx12_async`, `nr_dx12_async_lag`) to Windows Setup across EN/RU/ES/ZH with mutual exclusion against `EditCache` (`Select-Dx12Mode`), atomic `nr-xess.txt` updates preserving `CACHE_KEYS` and the `GAME_FILES` SHA-256 record for clean uninstall.
   - Added `--async N` and `--async-max-lag N` CLI flags to `replay_nr_xess.c`.

---

## 2. Offline Hogwarts Legacy Replay (1920×1080, 200 frames, B@0.4, OpenCL Exact `exact/e4m3`)

`replay_nr_xess.exe` against `nr_daemon.exe` (`--interval 0 --no-prime`, `after20` medians over frames 20–199, PSNR vs `s1` sync output):

| Run | Replay med (ms) | p95 (ms) | Mean (ms) | Daemon `prep` / `net` / `comp` / `work` (ms) | NR frames | Quality vs `s1` |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Baseline sync (`a2f8776`) | 14.950 | 16.197 | 14.998 | 1.157 / 8.0 / 0.389 / 10.408 | 197 | ref |
| **Step 1 sync (`a090f89`)** | **14.311** | **15.586** | **14.426** | **0.917 / 8.0 / 0.391 / 10.092** | 197 | **20/20 SHA-256 exact** |
| Async `lag=0` (unbounded) | 4.447 | 6.612 | 4.637 | 1.792 / 22.0 / 0.452 / 24.994 | 32 | 42.58 dB med (31.77 min) |
| Async `lag=3` | 4.322 | 5.539 | 4.407 | — | 98 (3.06×) | 47.51 dB med (46.08 min) |
| **Async `lag=2` (default)** | **4.255** | **5.573** | — | — | **103 (3.22×)** | **47.51 dB med (45.78 min)** |

---

## 3. Live Cyberpunk 2077 (`-benchmark`, 1920×1080, B@0.4, XeFG On)

All runs completed with `0` daemon errors, `0` declined frames, and SHA-256 verified restoration of the game directory. Note: `cp_live`, `cp_live_p2`, and `cp_live_p3` passed `XMX_OPENCL=1` + `XMX_OPENCL_FAST=1` (ignored by `libxmx`), so their daemon stderr confirmed **OpenCL Exact (`exact/e4m3`)**. `cp_live_p4` additionally tested true **OpenCL Fast (`XMX_OPENCL=fast`, `fast/no-e4m3, xve=on`)**.

### Earlier sessions (`cp_live`, `cp_live_p2`, `cp_live_p3`, OpenCL Exact `exact/e4m3`)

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
| `NR + XeSS` Async `lag=3` (`high`, p2) | 50.44 (+63.8%) | 29.33 / 95.65 | 39.64 / 34.82 / 68.18 / 95.35 | 93 / 1665 | 119.7 / 16.0 / 97.8 / 0.4 | 5.09 |
| `NR + FSR` Async `lag=3` (`high`, p2) | 49.73 (+137.3%) | 29.03 / 84.53 | 40.19 / 34.67 / 68.90 / 91.93 | 101 / 1646 | 119.8 / 15.0 / 101.0 / 0.5 | 4.76 |
| `NR + XeSS` Async `lag=3` (default, p3) | 52.93 (+71.9%) | 32.29 / 91.48 | 37.79 / 34.30 / 61.94 / 70.25 | 36 / 1708 | 120.5 / 14.0 / — / — | 5.22 |
| **`NR + XeSS` Async `lag=2` (`high`, p3)** | **53.15 (+72.6%)** | 31.22 / 103.55 | 37.64 / 33.47 / 64.06 / 72.40 | 36 / 1717 | 83.5 / 13.0 / — / — | 6.59 |
| **`NR + FSR` Async `lag=2` (`high`, p3)** | **54.94 (+162.1%)** | **32.06 / 117.09** | **36.40 / 33.42 / 62.37 / 69.54** | **34 / 1772** | **80.8 / 13.0 / — / —** | **6.91** |

### Same-session A/B (`cp_live_p4`, `NR + XeSS`, priority / `lag=1` vs `2` / true OpenCL Fast)

| Mode | Backend | Display FPS | Min / Max FPS | Rendered `mean` / `med` / `p95` / `p99` (ms) | `>66.7 ms` | Daemon `work` / `net` / `prep` / `comp` (ms) | `NR/s` |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `lag=2`, default prio | Exact (`exact/e4m3`) | 53.69 | 31.43 / 103.71 | 37.25 / 33.31 / 63.63 / 70.71 | 45 / 1733 | 83.2 / 13.0 / 66.5 / 0.4 | 6.57 |
| **`lag=2`, `high` prio** | Exact (`exact/e4m3`) | **54.34 (+76.5%)** | 31.05 / 113.18 | 36.81 / 33.25 / 64.40 / 71.53 | 54 / 1755 | 81.6 / 14.0 / 64.2 / 0.4 | 6.47 |
| `lag=1`, default prio | Exact (`exact/e4m3`) | 53.69 | 29.35 / 121.70 | 37.26 / 33.19 / 68.15 / 81.14 | 111 / 1746 | 48.4 / 14.0 / 32.8 / 0.4 | 7.30 |
| **`lag=2`, default prio** | **Fast (`no-e4m3, xve=on`)** | **54.14 (+75.8%)** | **32.90 / 100.66** | **36.94 / 33.93 / 60.79 / 71.08** | **34 / 1747** | **78.8 / 10.0 / 65.6 / 0.4** | **6.83** |

### Key Decisions & Findings
- **Windows WDDM starvation under unbounded async:** With `async_max_lag=0`, Cyberpunk 2077 never yields its queue; Windows WDDM starves `nr_daemon` for **0.8–2.9 s per frame** (`prep` 1.2 → 80–153 ms, `net` 14 → 830–1152 ms), even with `XMX_QUEUE_FAMILY=compute` or `XMX_QUEUE_PRIORITY=high`. A bounded `Wait(inflight_value + 1)` breaks starvation completely (`net` drops to `10–16 ms`, `NR/s` rises 7–13×).
- **Default `async_max_lag = 2`:** Matches `lag=1`'s display FPS (`53.69`) while cutting `>66.7 ms` hitches by **2.5×** (`111 → 45`) and lowering `p99` by `9.6–10.4 ms` (`81.14 → 70.71 ms`). `lag=1` remains selectable in both OptiScaler and Windows Setup for players prioritizing freshest NR updates (`7.30 NR/s`).
- **Auto `XMX_QUEUE_PRIORITY=high`:** In the same-session `cp_live_p4` A/B at `lag=2`, `high` improved display FPS by **`+0.65 FPS`** (`53.69 → 54.34 FPS`, max `113.18 FPS`), so `start_daemon()` injects `XMX_QUEUE_PRIORITY=high` when `async > 0` and no explicit override exists in `nr-env.txt`.
- **True OpenCL Fast (`XMX_OPENCL=fast`, `xve=on`):** Drops daemon `net` from `13.0 → 10.0 ms`, lifts min FPS to `32.90`, and gives the tightest frame pacing (`p95 = 60.79 ms`, `>66.7 ms = 34/1747`, `6.83 NR/s`) even without `high` priority.
- `nr-xess-fsr_sync.log` confirmed `shrink: accessing FSR's FP16 output directly for SHRINK and SPREAD`.

---

## 4. Verification

- `cmake --build work\cmake-msvc --config Release` and `packaging\windows\build_xess.bat`: 0 warnings across HLSL, C, and C++.
- `test_nr_xess.exe`: all passed, including FSR 3.1 direct FP16 UAV (`UNORDERED_ACCESS` and `PIXEL_COMPUTE_READ`) and all 7 async tests (non-blocking launch, harvest + motion-warped carry, disocclusion release, `resetHistory`, FSR 3.1 direct UAV async, bounded `async_max_lag` wait with no duplicate harvest, and `drop_handover` cleanup).
- `test_nr_opti.exe`: all passed, including `Async (low latency)` toggle, `Async max lag` preset switching (`2` default, `1`, `Unbounded (0)`), `status_line()` tags, and tooltip width `<= 80`.
- `test_xess_panel.exe`: passed (`rc=0`).
- `test_image_c.py`, `test_opencl_xe2.py` (100.000% Exact), `test_daemon_c.py`: all passed (`rc=0`).
- `test_windows_wizard.py` (`128` tests, `OK`, `skipped=1`) and `windows-wizard.ps1 -SelfTest` (`130` named controls, `286` EN/ZH/RU/ES keys, UTF-8 BOM `EF BB BF` preserved): all passed.
- Auto-priority smoke test (`replay_nr_xess.exe --env` without `XMX_QUEUE_PRIORITY` in `nr-env.txt`): `replay.log` confirmed `async mode active: starting daemon with XMX_QUEUE_PRIORITY=high` and daemon log confirmed `libxmx: OpenCL queue priority=high`.
- Repo checks (`build_check.py`, `claims_check.py`, `publish_check.py`, `knob_doc.py --check`): all `rc=0`.
