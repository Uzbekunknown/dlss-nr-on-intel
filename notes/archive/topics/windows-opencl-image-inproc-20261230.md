# Windows OpenCL Image Pipeline & In-Process DX12 Engine (2026-12-30)

Branch: `perf/opencl-image-inproc` (over `perf/dx12-latency` `83cf2cc`).
Hardware: Intel Core Ultra 7 256V / Arc 140V (8 GB), Windows 11, driver `32.0.101.9261`.

## Stage 1 — OpenCL Image Pipeline & Zero-Copy D3D12 Interop (`b1ed62e`)

Moved `image_preprocess`, `image_compose`, `image_stats`, `image_history`, and D3D12 release `stamp` into OpenCL (`src/engine/opencl/xe2_image.cl`, embedded via `cmake/embed_text.cmake`, controlled by `XMX_CL_IMAGE=0|1`, default `1`).

### Key findings
- **Direct D3D12 → OpenCL zero-copy buffer import:** Intel Arc 140V (`32.0.101.9261`) accepts `ID3D12Device::CreateSharedHandle` buffers directly via `CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_WIN32_KHR` (`0x2061`) with full D3D12↔OpenCL coherency. `EXT_SEM_IMPORT_HANDLES` returned `-30`, so `vkWaitSemaphores` / `vkSignalSemaphore` remain the fence bridge.
- **100% bit-exact FP32 division:** `(float)((double)a / (double)b)` produced 1-ULP differences vs Intel Vulkan GLSL in `area_divide`, `history_sample`/`catmull`, and `comp_grade`. Replacing `divide_exact()` with FP32 FMA residual (`q = a / b; err = fma(-q, b, a); return q + err / b;`) restored **100.000% Exact SHA-256 parity** across `test_image_preprocess.py` (6/6), `test_image_stats.py` (16/16), `test_image_pipeline.py --full-model` (19/19), `test_image_c.py` (26/26 frames exact), `test_daemon_c.py` (byte-identical), `test_opencl_xe2.py` (18/18), and the 1080p Hogwarts Legacy replay (20/20 SHA-256 exact).

### `speed_test.py --preset B --path gpu` (`XMX_CL_IMAGE=0 → 1`)

| Case | OpenCL Fast (`xve=on`) round trip | OpenCL Exact round trip |
| --- | --- | --- |
| `640×360@0.4` | `4.6 → 4.1 ms` (`-10.9%`, prep `0.46→0.34`, comp `0.11→0.08`) | `5.6 → 5.3 ms` (prep `0.45→0.37`, comp `0.11→0.09`) |
| `1280×720@0.4` | `5.5 → 5.1 ms` (`-7.3%`, prep `0.65→0.52`, comp `0.35→0.33`) | `6.8 → 6.4 ms` (`-5.9%`, prep `0.67→0.56`, comp `0.35→0.34`) |
| `1920×1080@0.4` | `8.3 → 8.0 ms` (`-3.6%`, prep `1.14→0.99`, comp `0.77→0.74`) | — |
| `640×360@1.0` | `6.1 → 6.0 ms` | — |
| `1280×720@1.0` | `16.9 → 16.6 ms` | `25.7 → 23.0 ms` |
| `1920×1080@1.0` | `32.1 → 31.6 ms` | `49.3 → 48.4 ms` |

## Stage 2 — In-Process C Engine (`nr_inproc.dll`)

Added `work/nr_inproc.dll` (`src/ipc/nr_inproc.h` ABI v1, `src/daemon/nr_inproc.c`) linking `nr_daemon_core`, `nr_runtime_c`, and `xmx`. `src/dx12/nr_xess.c` dynamically loads `<NR_ROOT>\work\nr_inproc.dll` via `LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)` on its `cut_worker` thread (never inside `DllMain` / `OptiPluginInit`), preserving full compatibility across `nr_xess.dll`, `nr_ffx.dll`, and OptiScaler v10 `dlss-nr.asi`.

- `inproc=1` is written by default for DX12 installs in `windows_wizard_core.py` (`nr_dx12_inproc=True`), keeping `nr_daemon.exe` packaged as automatic fallback (`inproc=0` or missing DLL).
- Environment variables (`XMX_*`, engine-side `NR_*`, and auto `XMX_QUEUE_PRIORITY=high` for `async > 0`) are applied via `SetEnvironmentVariableW` before loading `nr_inproc.dll` so `/MT` CRTs capture them.
- `duplicate_gpu_handle()` uses `GetCurrentProcess()` directly for same-PID imports; `xmx_opencl_image()` exposes active OpenCL image state to engine diagnostics.
- Warm in-process startup: `0.1 s` (`model ready in 0.1s`).

### Hogwarts Legacy 200-frame offline replay (`1920×1080`, `B@0.4`, format 10, `prime=1`)

| Run | Mode | `med` ms | `p95` ms | `prep` ms | `net` ms | `comp` ms | `work` ms | SHA-256 vs `s1_out` |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| `s1` | daemon, `img=0` | `14.307` | `15.721` | `0.918` | `8.0` | `0.390` | `10.073` | reference |
| `climg_s1` | daemon, `img=1` | `14.040` | `14.823` | `0.864` | `8.0` | `0.406` | `9.662` | **20/20 exact** |
| `inproc_f10` | in-process, `img=1` | `14.206` | `15.374` | `0.921` | `8.0` | `0.407` | `9.794` | **20/20 exact** |

### Live Cyberpunk 2077 same-session A/B (`1920×1080`, `B@0.4`, `NR + XeSS`, XeFG On, `XMX_CL_IMAGE=1`)

All 5 runs exited cleanly (`exit=0`, `0 declined`, `0 failed`, `nr_daemon` count `0` on all `inproc=1` runs, original game folder restored & SHA-256 verified):

| Run | Mode | Avg FPS | Min FPS | p95 ms | p99 ms | `>66.7ms` | NR/s | `net` ms | `prep` ms | `comp` ms | `work` ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `daemon_sync_exact` | daemon | `38.16` | `26.08` | `76.68` | `116.51` | `101/1276` | `20.20` | `13.0` | `1.90` | `0.51` | `16.61` |
| **`inproc_sync_exact`** | **inproc** | **`42.94`** (`+12.5%`) | **`34.37`** (`+31.8%`) | **`58.20`** (`-24.1%`) | **`73.91`** (`-36.6%`) | **`28/1387`** (`-72%`) | **`23.40`** | **`12.0`** | **`1.46`** | `0.50` | **`14.77`** |
| `daemon_lag2_exact` | daemon (`high`) | `43.76` | `23.03` | `86.85` | `118.97` | `247/1513` | `4.04` | `14.0` | `91.75` | `0.51` | `106.38` |
| **`inproc_lag2_exact`** | **inproc** (auto `high`) | **`48.74`** (`+11.4%`) | **`26.84`** (`+16.5%`) | **`74.83`** (`-13.8%`) | **`85.47`** (`-28.2%`) | `199/1622` | **`7.60`** (`+88%`) | `14.0` | **`21.05`** (`-77%`) | `0.51` | **`35.98`** (`-66%`) |
| **`inproc_lag2_fast`** | **inproc** (`xve=on`, auto `high`) | **`48.10`** | **`28.19`** | **`70.95`** | **`85.07`** | **`159/1591`** | **`8.40`** | **`11.0`** | `21.30` | `0.50` | **`33.49`** |

Moving execution in-process removed cross-process IPC hand-off and dramatically reduced Windows WDDM scheduling starvation on the first OpenCL slice (`prep 91.75 → 21.05 ms` under `async_max_lag=2`, cutting sync `p99` by `36.6%` and raising sync FPS `+12.5%`).
