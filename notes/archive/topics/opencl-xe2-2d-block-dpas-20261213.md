# OpenCL Xe2 Backend: 2D-Block-IO + XMX DPAS (`XMX_OPENCL=1`, Supersedes Phase 33)

2026-12-13. Reopens and overturns the standing conclusion of `notes/archive/phases/phase33-opencl-measured.md` ("OpenCL does not beat Vulkan") and resolves the open requirements left by `notes/archive/improve/improve-large-grf.md` (per-dispatch GRF mode selection + 256-GRF kernels).

Implemented as an opt-in Linux backend inside `libxmx` (`src/engine/nr_opencl_xe2.{h,c}` + `src/engine/opencl/xe2_kernels.cl`, enabled via `XMX_OPENCL=1` for bit-exact E4M3 or `XMX_OPENCL=fast` for `no-e4m3`), using `dlopen("libOpenCL.so.1")`, embedded kernel source with disk ISA binary cache, dual GRF compilation (`256-GRF` + `auto-large-GRF`), and zero-copy Vulkan DMA-BUF import (`CL_EXTERNAL_MEMORY_HANDLE_DMA_BUF_KHR = 0x2067`). Verified end-to-end across **both Preset B (31 blocks) and Preset A (71 blocks)**, both the native C daemon (`work/nr_daemon`) and Python daemon, on Intel Arc 140V (Lunar Lake, Xe2, 8 Xe2 cores / 64 XMX engines, 1950 MHz, 8 MiB L2, ~105–109 GB/s LPDDR5X).

---

## 1. Executive Summary (Verified Measurements)

- **Bit-exactness vs production Vulkan Mesa 26.2 ANV:**
  - **Preset B** (`512x288`, `768x432`, `1024x576`): **`max_head_err = 0.000000`**, **`mean_head_err = 0.000000`**, **`RGB PSNR = inf dB`**, **`max_px_diff = 0/255`**.
  - **Preset A** (all 71 blocks, `512x288` and `768x432`): **`max_head_err = 0.000000`**, **`RGB PSNR = inf dB`**, **`max_px_diff = 0/255`**.
  - **10-frame real game sequence** (Dead or Alive 5 LR captures, `512x288`, Preset B): **10/10 frames `max_px_diff = 0/255`** (`RGB PSNR = inf dB`), 9/10 frames `max_head_err = 0.000000` (1 frame `0.022136` float32 head delta, `0/255` composed RGB delta).
  - **Real game frames at render scale 1.0** (2026-12-19, `tools/bench/restill.py`, Preset A): **not all exact** — `12/19` DOA5 LR frames (`1920x1080`) and `18/37` MK1 frames (`1920x1200`, `1600x900`) identical to Vulkan, the others at `48.1–49.3 dB` worst and up to `25/255`; the same on the drivers from before that day's update (`mesa-26.3-jay-denorm-20261219.md`).
- **End-to-end neural-network speedup (same hardware, same weights, same graph):**
  - **Preset B 720p (`512x288`):** `13.3–15.1 ms` Vulkan -> **`8.09–8.42 ms`** OpenCL bit-exact (**`1.60–1.78x`**), **`7.65–7.96 ms`** `no-e4m3` (**`1.65–1.87x`**).
  - **Preset B 1080p (`768x432`):** `25.3–26.2 ms` Vulkan -> **`16.08–16.26 ms`** OpenCL bit-exact (**`1.58–1.60x`**), **`14.99–15.53 ms`** `no-e4m3` (**`1.67–1.72x`**).
  - **Preset B 1440p (`1024x576`):** `41.8–42.4 ms` Vulkan -> **`27.90–28.65 ms`** OpenCL bit-exact (**`1.48–1.50x`**), **`26.99–27.16 ms`** `no-e4m3` (**`1.56x`**).
  - **Preset A 720p (`512x288`, 71 blocks):** `25.3–29.3 ms` Vulkan -> **`15.15–15.36 ms`** OpenCL bit-exact (**`1.68–1.90x`**), **`14.22–14.42 ms`** `no-e4m3` (**`1.77–2.03x`**).
  - **Preset A 1080p (`768x432`, 71 blocks):** `48.1–53.2 ms` Vulkan -> **`30.98–32.35 ms`** OpenCL bit-exact (**`1.55–1.64x`**), **`30.40–31.94 ms`** `no-e4m3` (**`1.58–1.67x`**).
- **Zero-copy Vulkan <-> OpenCL DMA-BUF interop (verified end-to-end):**
  - Full 183-pass Preset B (`768x432`) reading `features_host16` directly from a Vulkan-exported buffer and writing `head4` directly into a Vulkan-exported buffer via `clCreateBufferWithProperties(CL_EXTERNAL_MEMORY_HANDLE_DMA_BUF_KHR = 0x2067)`:
    - `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT`: **16.23 ms** median (`15.49 ms` min), **`max_err = 0.000000`**, **`exact = 100.000%`**.
    - `VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT`: **16.04 ms** median (`15.78 ms` min), **`max_err = 0.000000`**, **`exact = 100.000%`**.
- **Async compute queue isolation by default:**
  - `cl_intel_command_queue_families` reports `family[0] = "ccs"` (1 Compute Command Streamer) and `family[1] = "bcs"` (1 Blitter). Intel NEO OpenCL executes directly on the `ccs` engine without competing on the game's 3D `rcs` engine.

---

## 2. Why Phase 33 Missed This Factor

Phase 33 (`notes/archive/phases/phase33-opencl-measured.md`) measured a scalar-load OpenCL DPAS kernel (`16x32` per SG16) in default 128-GRF mode, achieving `3.53 TFLOP/s` vs `3.83 TFLOP/s` in Vulkan (`8%` slower), and left `cl_intel_subgroup_2d_block_io` untested. `improve-large-grf.md` later reached 256-GRF mode in Mesa ANV only process-wide, hurting latency-bound window/attention passes more than it helped GEMMs.

The actual performance win requires **four mechanisms together**, none of which Vulkan Mesa ANV exposes today:

1. **Hardware 2D Block Load/Store/Prefetch (`cl_intel_subgroup_2d_block_io`):**
   - Loads `8x16` A-tiles (`intel_sub_group_2d_block_read_16b_8r16x1c`), VNNI-transformed `16x16` B-tiles (`intel_sub_group_2d_block_read_transform_16b_16r16x1c`), and `32x16` / `16x32` L1/L2 prefetches in single hardware LSC messages with zero address-register bloat and zero SLM staging for GEMMs.
2. **Subgroup-16 Native Register Chaining (Zero-SLM Fused FFNs):**
   - On Xe2 with `intel_reqd_sub_group_size(16)`, a `dpas.8x8` FP16->FP32 output (`float8`, 8 rows x 16 cols distributed as 8 values per lane across 16 lanes) has the **exact same register layout** as a subsequent DPAS `src1` A-operand (`short8`) after `convert_half8_rte()`.
   - In Vulkan Mesa ANV (`subgroupSize=32`), cooperative-matrix `coopmat<8x16>` fragments cannot be converted to A-operands in registers without bouncing through shared local memory (SLM) and barriers.
   - In OpenCL SG16, all fused FFNs (`ffn_fused_c32`, `ffn_fused_stem`, `ffn_fused_merge`, `ffn_fused_branched`) execute `GEMM1 -> gate + e4m3 -> GEMM2` **entirely in registers with ZERO SLM and ZERO barriers**.
3. **Per-Kernel GRF Partitioning (Dual-Program Compilation):**
   - Compiling heavy compute kernels (`gemm_*`, `gemm_qkv_*`, `ffn_fused_*`) with `-cl-intel-256-GRF-per-thread` enables `32x32` per-SG16 tiles (`8` accumulators, `4x` weight reuse) with zero register spilling.
   - Compiling latency/SLM-bound passes (`window_block_c32_*`, `window_attention`, `global_attention`, `unary_*`) with `-cl-intel-enable-auto-large-GRF-mode` (128-GRF where occupancy wins) preserves full thread occupancy.
   - Measured impact on `window_block_c32_*` alone at `768x432`: forcing 256-GRF regresses total frame time by `+0.56 ms` (`16.06 -> 16.62 ms`), directly confirming `improve-large-grf.md`'s diagnosis while proving per-kernel selection captures the full gain.
4. **Pre-VNNI Bitwise E4M3 Weight Decoding + Split-K:**
   - Offline packing of E4M3 weights into `uint16` VNNI pairs `(lo=w[2k,n], hi=w[2k+1,n])` lets a single `intel_sub_group_2d_block_read_16b_8r16x2c` fetch `16x32` E4M3 weights (`512` bytes, `2x` less DRAM/L2 traffic than FP16).
   - Bitwise shift-unpack (`((r & 0x80) << 8) | ((r & 0x7F) << 7)`) maps every E4M3 weight directly to `val * 2^-8` in exact FP16 — **including all E4M3 subnormals** (`2^-9 * 2^-8 = 2^-17`, exact FP16 subnormal) — with a single `acc *= 256.0f` after the K-loop.
   - Xe2 DPAS preserves FP16 subnormals without flushing to zero: raw E4M3 GEMM output vs Vulkan is **`0.000000` max error (`100.000%` bit-exact)**.
   - For small-M, large-K bottleneck GEMMs (`M <= 192`, `K >= 1024`), Split-K (`SK = 2..4`) + `float4` reduction keeps all 64 XMX engines saturated.

---

## 3. Full End-to-End Benchmark Tables (Arc 140V, Lunar Lake)

Environment: Linux, Mesa 26.2.7 ANV Vulkan (`force_guc_low_latency=true`), Intel OpenCL 3.0 NEO `26.40.40196` (`libOpenCL.so.1`), real weights (`dlssnr-b-logical.safetensors`, `dlssnr-logical.safetensors`), real game frame (`doa5cap/001_in.png`), `NR_SCRATCH_ARENA=0`.

### 3.1 Multi-Resolution & Preset Sweep (v4 Prototype)

| Model & Field Size (at `rs=0.4`) | Vulkan Mesa 26.2 GPU / graph wall | OpenCL Xe2 Exact (GPU span / dev wall) | Exact Speedup (GPU / wall) | Exact Error vs Vulkan | OpenCL Xe2 `no-e4m3` (GPU span / dev wall) | `no-e4m3` Speedup |
| --- | --- | --- | --- | --- | --- | --- |
| **Preset B 720p** (`512x288`, 31 blk) | `14.20 ms` / `13.30–13.68 ms` | `8.34–8.42 ms` / **`8.09–8.35 ms`** | **`1.57–1.69x`** / **`1.60–1.69x`** | `max=0.000000`, `inf dB` | `7.74–7.96 ms` / **`7.65–7.94 ms`** | `1.65–1.84x` |
| **Preset B 1080p** (`768x432`, 31 blk) | `25.92–26.23 ms` / `25.27–25.78 ms` | `16.23–16.52 ms` / **`16.12–16.33 ms`** | **`1.59–1.60x`** / **`1.57–1.59x`** | `max=0.000000`, `inf dB` | `15.23–15.62 ms` / **`14.99–15.53 ms`** | `1.67–1.72x` |
| **Preset B 1440p** (`1024x576`, 31 blk) | `41.81–42.39 ms` / `42.04–42.09 ms` | `27.90–28.65 ms` / **`28.43–28.54 ms`** | **`1.48–1.50x`** / **`1.47–1.48x`** | `max=0.000000`, `inf dB` | `27.16 ms` / **`26.99 ms`** | `1.56x` |
| **Preset A 720p** (`512x288`, 71 blk) | `27.52–29.26 ms` / `25.30–25.45 ms` | `15.23–15.36 ms` / **`15.15 ms`** | **`1.81–1.90x`** / **`1.68x`** | `max=0.000000`, `inf dB` | `14.42–15.30 ms` / **`14.22–14.33 ms`** | `1.80–2.03x` |
| **Preset A 1080p** (`768x432`, 71 blk) | `50.22–53.20 ms` / `48.06–48.59 ms` | `31.57–32.35 ms` / **`30.98–31.08 ms`** | **`1.59–1.64x`** / **`1.55–1.56x`** | `max=0.000000`, `inf dB` | `31.25–31.94 ms` / **`30.40–31.30 ms`** | `1.61–1.67x` |

Note on `no-e4m3`: disabling runtime activation E4M3 quantization saves only `~0.6–1.1 ms` (`~4–6%`) while dropping composed RGB PSNR vs exact output to `37.61 dB` (`max_px = 24/255`). Because bit-exact E4M3 rounding adds almost zero cost in OpenCL, **exact mode is strictly preferable**.

### 3.2 Side-by-Side Per-Category GPU Profile (Preset B, `768x432`, Bit-Exact)

| Kernel Family | Passes (Vk / CL) | Vulkan Mesa 26.2 GPU | OpenCL Xe2 Exact GPU | Saved (ms) | Family Speedup |
| --- | --- | --- | --- | --- | --- |
| **GEMMs + QKV + Branched FFN** (`gemm staged`) | 126 / 130* | `12.632 ms` (49.1%) | **`7.777 ms`** (48.4%) | `-4.855 ms` | **`1.62x`** |
| — `gemm_qkv_fp16` (window `C=64..256`) | — / 12 | *(in staged)* | `2.069 ms` (12.9%) | — | — |
| — `ffn_fused_branched` (`hc+=32`, zero-SLM) | — / 12 | *(in staged)* | `1.272 ms` (7.9%) | — | — |
| — `gemm_qkv_e4m3` (ViT + `C=512` split) | — / 12 | *(in staged)* | `1.176 ms` (7.3%) | — | — |
| — `gemm_residual_fp16` (plain + win-rev) | — / 24 | *(in staged)* | `1.133 ms` (7.0%) | — | — |
| — `gemm_e4m3` + `gemm_e4m3_sk` (`C>=512`) | — / 52* | *(in staged)* | `1.755 ms` (10.9%) | — | — |
| — `gemm_fp16` (plain/batched) | — / 18 | *(in staged)* | `0.411 ms` (2.6%) | — | — |
| **Fused `C=32` Window Blocks** (`reg`+`pool`+`head`) | 6 / 6 | `6.205 ms` (24.1%) | **`3.542 ms`** (22.0%) | `-2.663 ms` | **`1.75x`** |
| **Fused `C=32` FFNs** (`c32`+`stem`+`merge`) | 6 / 6 | `4.227 ms` (16.4%) | **`2.595 ms`** (16.1%) | `-1.632 ms` | **`1.63x`** |
| **Window Attention** (`8x8` softmax, 1-barrier SLM) | 16 / 16 | `1.312 ms` (5.1%) | **`1.199 ms`** (7.5%) | `-0.113 ms` | **`1.09–1.20x`** |
| **Global ViT Attention** (`1D` bottleneck) | 8 / 8 | `0.232 ms` (0.9%) | **`0.153 ms`** (1.0%) | `-0.079 ms` | **`1.52x`** |
| **Vectorized Unary** (`upsample_add`, `pool2`, `e4m3`) | 17 / 17 | `1.101 ms` (4.3%) | **`0.773 ms`** (4.8%) | `-0.328 ms` | **`1.42x`** |
| **TOTAL (GPU timestamp sum)** | **179 / 183** | **`25.708 ms`** | **`16.078 ms`** | **`-9.630 ms`** | **`1.60x`** |

*\*Extra 4 passes in OpenCL are `splitk_reduce` dispatches paired with Split-K E4M3 GEMMs.*

### 3.3 Why Full-Model Speedup Is `1.50–1.90x` vs `2.0–3.0x` on Isolated GEMMs

Isolated compute/weight-bound GEMMs on Xe2 OpenCL run **`2.0–3.0x`** faster than Vulkan Mesa 26.2 (peaking at `~9.1–11.8 TFLOP/s` FP16/E4M3 on Arc 140V vs `~3.8–4.5 TFLOP/s` in Vulkan). In the full U-Net/ViT graph, **LPDDR5X DRAM bandwidth (~105 GB/s effective on Arc 140V)** bounds the full-resolution (`C=32`) and high-resolution (`C=64`) stages:

- `window_block_pool` (`432x768`): reads `42.5 MB` FP32 + writes `26.5 MB` FP16 = `69.0 MB` -> **pure DRAM floor `0.66 ms`** (measured `1.18 ms`, 58% of peak DRAM including QKV+attention+pool math).
- `window_block_head` (`432x768`): `47.8 MB` -> **DRAM floor `0.46 ms`** (measured `1.12 ms`).
- `ffn_fused_merge` (`432x768`): `69.0 MB` -> **DRAM floor `0.66 ms`** (measured `0.82 ms`, **80% of DRAM roofline**!).
- `ffn_fused_stem` (`432x768`): `53.1 MB` -> **DRAM floor `0.51 ms`** (measured `0.75 ms`, **68% of DRAM roofline**!).
- `unary` (`upsample_add_v4`, `pool2_v4`, `e4m3_half_v4`): measured `0.77 ms` (**~90–95% of DRAM roofline**).

Consequently:
- **Preset A** (deeper compute-heavy middle stages) and **720p** (smaller pixel count relative to weight traffic) benefit most (**`1.69–1.90x`** exact).
- **1440p Preset B** (highest full-res pixel bandwidth share) still gains **`1.48–1.50x`** exact.
- On **discrete Intel Arc B-series (Battlemage B580 / B570 / Pro B70)** with `456+ GB/s` GDDR6 (4.3x higher memory bandwidth than Arc 140V LPDDR5X), the DRAM ceiling lifts dramatically and the compute/register-file advantage of 2D-Block-IO + SG16 DPAS is expected to yield an even larger full-model speedup (hypothesized `~1.9–2.3x`; unmeasured until tested on discrete hardware).

---

## 4. Critical Hardware & Compiler Mechanics Discovered

Documented here so future productization (`libxmx_cl`) avoids every pitfall:

1. **IGC `cl_intel_subgroup_2d_block_io` Parameter Semantics (No `-1` Subtraction!):**
   - Unlike raw hardware SEND surface descriptors (`width-1`, `height-1`, `pitch-1`), OpenCL's `intel_sub_group_2d_block_read_*` / `write_*` / `prefetch_*` builtins take **exact `width_bytes`, `height_rows`, `pitch_bytes`** directly. Passing `width - 1` silently corrupts the last column.
   - Hardware constraints: base pointer 64-byte aligned, `width_bytes >= 64` and multiple of 4, `pitch_bytes >= 64` and multiple of 16 (fallback scalar path handles narrow outputs like `head4` or `C=16` adapter features).
   - Required compiler pragma: do **not** pass `-cl-std=CL3.0` when passing stack-local pointer casts `(ushort *)&a0` to `2d_block_read`, because CL3.0 treats local pointers as `__generic` whereas the builtin expects `__private`. Default OpenCL 1.2 mode compiles cleanly with zero casts issues.
2. **IGC Aggressive `fpext(fptrunc(x))` Folding (Must Guard Every `half_round`!):**
   - Just like Intel's Windows Vulkan driver (`phase71-intel-windows-driver.md`), Intel OpenCL IGC folds `convert_float(convert_half_rte(x))` (and even `+ (half)(-0.0h)` inside conditional branches) back into unrounded FP32, dropping full-model accuracy from `inf dB` to `45 dB`.
   - **Verified bit-exact & fastest barrier (0/65,536 diffs across all IEEE-754 FP16 values including `-0.0`, subnormals, `65504`, `±inf`):**
     ```c
     inline float half_round(float x) {
         return convert_float(sub_group_shuffle(convert_half_rte(x), get_sub_group_local_id()));
     }
     ```
   - Microbenchmarked **`2.5x` faster** (`0.81 ms`) than FP32 magic-constant rounding (`2.03 ms`) and **`6.5x` faster** than `volatile ushort` (`5.23 ms`).
3. **IGC Pure-`half` Butterfly Reduction Reassociation:**
   - Writing `cosine_rcp` in pure `half` (`th = ph + shuf_xor(ph, 4); o0h = th + shuf_xor(th, 2); o1h = shuf_xor(o0h, 1); nh = o0h + o1h`) causes IGC to reassociate/promote the butterfly reduction when intermediate stages are not externally observed (`1270/4096` 1-ULP diffs -> `46.0 dB` full model).
   - Keeping `hmul` / `hadd` / `hfma` routed through `half_round()` preserves exact vendor fragment-tree order (`0/4096` diffs -> **`inf dB`**), while `w_att[kt] * inv_h` in `window_attention` / `window_block_c32` stays safely `0/4096` bit-exact in native `half8`.
4. **Zero-Arg-Bind Replay (`clCloneKernel`):**
   - Calling `clSetKernelArg` 183 times per frame adds avoidable host overhead. Cloning each kernel instance per recorded graph node (`clCloneKernel`) and binding all buffer/scalar arguments once at capture time makes graph replay a tight loop of `clEnqueueNDRangeKernel` calls with `~0.15 ms` total host+queue overhead (`GPU_sum 16.08 ms` vs `dev_wall 16.12 ms`).

---

## 5. Production Integration in `libxmx` (`XMX_OPENCL=1`) & Full Daemon Measurements

### 5.1 Architecture Implemented (`src/engine/nr_opencl_xe2.{h,c}`, `src/engine/opencl/xe2_kernels.cl`)

- **Zero build-time OpenCL SDK dependency:** `libxmx` loads `libOpenCL.so.1` via `dlopen` only when `XMX_OPENCL=1` (or `XMX_OPENCL=fast`) is set on Linux; otherwise the Vulkan path is 100% untouched (clean inline stubs on non-Linux/MSVC builds, 0 warnings under `-Wall -Wextra`).
- **Embedded source + atomic ISA binary cache:** `cmake/embed_text.cmake` embeds `src/engine/opencl/xe2_kernels.cl` at build time; compiled binaries for both GRF programs (`256-GRF` and `auto-large-GRF`) are cached in `/tmp/nr_xe2_cl_<uid>_<tag>_<fnv64>.bin` keyed by source + options + device + driver version (`<30 ms` warm daemon start).
- **Zero-copy Vulkan <-> OpenCL bridge inside `libxmx`:**
  - `XMX_BUF_GRAPH` buffers (weights and neural activations) allocate directly in OpenCL.
  - `XMX_BUF_DEVICE` (`kind=3`, e.g. `features16` / `head4` on `device_image_io=1`) and `XMX_BUF_HOST_WRITE` (`kind=2`) buffers allocate as exportable Vulkan `OPAQUE_FD` buffers and are lazily imported into OpenCL zero-copy via `vkGetMemoryFdKHR` + `clCreateBufferWithProperties(0x2067)` on first neural-net touch.
  - **ANV `HOST_CACHED` trap avoided:** On Intel ANV + `xe`, adding `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT` forces `CPU_CACHING_WC` (uncached write-combined), which caused `1920x1080` host readback (`legacy_out_buf`) to jump from `0.2 ms` to `~30 ms`. Keeping `XMX_BUF_HOST_READ` (`kind=1`) non-exportable preserves `HOST_CACHED` for all CPU readbacks (`legacy_out_buf`, `stats`, `scalars`), using a lightweight synced OpenCL shadow only on host-read tests (`device_image_io=0`) while `nr_daemon` stays 100% zero-copy DMA-BUF.
  - Mixed Vulkan + OpenCL batches (`xmx_batch_submit` / `xmx_frame_second`) execute `[pre_vk] -> [OpenCL net on ccs] -> [post_vk + signal]` transparently with zero changes to `nr_image_c`, `nr_daemon`, or `nr_layer`.
  - Pre-VNNI E4M3 repacking happens lazily on first GEMM capture (un-swizzling `[0,2,1,3]` and packing `(2k,n)|(2k+1,n)<<8`), preserving `nr_weights_c` and `xmxres` binary contracts.
- **Bonus bug fixed during integration (`src/engine/nr_net_c.c`):** `check_e4m3_decodes()` previously tested hardcoded invalid E4M3 FP16 bit patterns (`0x1000`, `0x0100`, `0x8100`, `0x6200`), causing `nr_e4m3_encode_f16` to fail and silently disabling E4M3 weights in the native C daemon even on Vulkan. Replaced with all 254 valid E4M3 patterns from `nr_e4m3_build_lookup()`.

### 5.2 Verified Production Daemon + Layer Results (`work/nr_daemon` + `work/libnr_layer.so`)

- **Byte-exact C/Python parity & automated test (`tests/engine/test_opencl_xe2.py`):**
  - `tests/engine/test_opencl_xe2.py`: **8/8 pass** (Preset B `320x320` & `512x288` `max_err=0.000000`, live `nr_daemon` + `NR_LAYER_GPU_ASYNC=1 XMX_OPENCL=1 XMX_QUEUE_FAMILY=compute` `avg_net=8.69 ms` at 720p, Khronos Validation + Sync Validation 0 issues).
  - `tests/engine/test_net_c.py` (`XMX_OPENCL=1`): **8/8 pass** (Preset B & Preset A, `320x320` & `576x1024`, `input_f32`, `full16_head`, `single_mode`, `staging`, `branched=1`, `e4m3=1`).
  - `tests/engine/test_image_c.py` (`XMX_OPENCL=1`): **all pass** (`prep`, `compose`, `default_seq` 14 frames exact, `change_on` 6 frames exact, `staging` 6 frames exact).
  - `tests/daemon/test_daemon_c.py` (`XMX_OPENCL=1`): **all pass** (live daemon, 8 frames incl. motion, 10 masked & 10-bit HDR frames exact vs Python daemon).
  - Default Vulkan regression (`XMX_STAGING=1 make test-gpu TEST_ARGS="--here"`): **48/48 pass, 0 skipped, 0 failed**.
- **Real Dead or Alive 5 LR 12-frame gameplay sequence (`doa5cap`, `work/nr_daemon`, `rs=0.4`, `temporal=1`, host-socket round-trip):**
  - **720p Preset B (`1280x720`):** Vulkan `net=16.23 ms` (`wall=20.68 ms`) -> **`XMX_OPENCL=1` `net=9.32 ms` (`1.74x`) / `wall=14.29 ms` (`1.45x`)**, **`12/12` frames exact (`max_px=0/255`)**.
  - **1080p Preset B (`1920x1080`):** Vulkan `net=26.07 ms` (`wall=34.68 ms`) -> **`XMX_OPENCL=1` `net=16.79 ms` (`1.55x`) / `wall=25.59 ms` (`1.36x`)**, `11/12` exact (`max_px=1/255`).
  - **720p Preset A (`1280x720`, 71 blocks):** Vulkan `net=25.94 ms` (`wall=30.27 ms`) -> **`XMX_OPENCL=1` `net=16.38 ms` (`1.58x`) / `wall=21.02 ms` (`1.44x`)**, **`12/12` frames exact (`max_px=0/255`)**.
- **End-to-end 4-way benchmark (`work/nr_daemon` + `work/libnr_layer.so` + `work/test_present`, Preset B, `rs=0.4`, Arc 140V):**

| Workload | 1. Sync Vulkan (baseline) | 2. Sync `XMX_OPENCL=1` | 3. Async Vulkan (`XMX_QUEUE_FAMILY=compute`) | 4. Async `XMX_OPENCL=1` + `XMX_QUEUE_FAMILY=compute` |
| --- | --- | --- | --- | --- |
| **720p light** (`1280x720`) | `67.5 FPS` | **`93.8 FPS`** (**`1.39x`**) | — | — |
| **720p heavy** (`1280x720`) | `48.0 FPS` | **`60.8 FPS`** (**`1.27x`**) | `139.1 FPS` (`2.90x`, `avg_net=60.1 ms`) | **`139.4 FPS`** (**`2.90x`**, **`avg_net=23.5 ms` — `2.55x` lower NR lag!**) |
| **1080p light** (`1920x1080`) | `35.3 FPS` | **`52.2 FPS`** (**`1.48x`**) | — | — |
| **1080p heavy** (`1920x1080`) | `29.5 FPS` | **`40.1 FPS`** (**`1.36x`**) | `129.1 FPS` (`4.38x`, `avg_net=109.3 ms`) | **`132.2 FPS`** (**`4.48x`**, **`avg_net=79.9 ms` — `−29.5 ms` lower NR lag!**) |

**Recommended Linux launch options (maximum FPS + minimum NR latency):**

```sh
NR_GPU_TRANSPORT=1 NR_LAYER_GPU_ASYNC=1 XMX_OPENCL=1 XMX_QUEUE_FAMILY=compute nr-run <game>
```

*(Note: setting `XMX_QUEUE_FAMILY=compute` alongside `XMX_OPENCL=1` is important in async mode so `nr_daemon`'s Vulkan `first`/`pre`/`post` passes also stay on `ccs` rather than queuing behind the game's 3D `rcs` stream.)*

### 5.3 Live Steam Game Verification & Full `render_scale` Sweep (up to `1.0`)

- **Live Steam session — Dead or Alive 5 Last Round (32-bit DX9 via DXVK in Steam Linux Runtime + Proton Experimental, `1280x720`, Preset B, `render_scale=0.4`, `NR_GPU_TRANSPORT=1 NR_LAYER_GPU_ASYNC=1 XMX_OPENCL=1 XMX_QUEUE_FAMILY=compute`):**
  - **10,836 game presents** (`delivered=10,836`, `undelivered=0`, 0 fallbacks, 0 errors), **`transport=gpu-shared`**, **`libxmx: OpenCL Xe2 backend active (exact/e4m3, cache=hit)`**, **`[nr_layer] gpu-async ready: 1280x720 flow=1 cadence=1`**.
  - **7,992 neural network frames completed asynchronously** (`512x320` network field):
    - `net_ms`: **`p50 = 9.0 ms`** (`min 8.0 ms`, `mean 12.0 ms`, `p95 18.0 ms`) — **`1.56x` faster** than the `14.0 ms` Sync Vulkan median recorded previously in the same title and menu/character-select scenes.
    - Daemon end-to-end: **`total p50 = 20.0 ms`** (`prep=7.36 ms` waiting on the game's `rcs` capture semaphore, `compose=0.55 ms`, steady throughput `~48.9 NR/s`, ratio `1.36` presents per NR update).
    - Layer present-thread cost (`nr_layer_timing`, 271 windows): **`request p50 = 0.102 ms`** (`min 0.044 ms`, `p95 0.240 ms`).
- **Live Steam session — Cyberpunk 2077 (64-bit DX12 via VKD3D-Proton, `1920x1080`, `VKD3D_CONFIG=nodxr`, Preset B, `render_scale=0.4` -> `768x448` field):**
  - Sync host path (`XMX_OPENCL=1`, 14,876 + 7,116 frames): **`net_ms p50 = 16.0–17.0 ms`**, **`total p50 = 22.0 ms`** — **`1.53–1.62x` faster** than the prior `26 ms` (`31–32 ms` total) Vulkan median in the same title.
  - Async `gpu-shared` path (`NR_LAYER_GPU_ASYNC=1 XMX_OPENCL=1 XMX_QUEUE_FAMILY=compute`, after fixing Mesa ANV `force_vk_vendor=-1` and `vkd3d` compressed `mt[0]` export in `nr_gpu_bridge.h`): **9,116 / 9,116 presents** (`undelivered=0`, 0 fallbacks, 0 errors), layer **`request p50 = 0.057 ms`** (`p95 = 0.110 ms`), in-world daemon `total p50 = 129 ms` (`prep = 65.0 ms` `rcs`-queue wait + `net = 61.0 ms` under 100% iGPU contention).
- **Full `render_scale` sweep up to `1.0` (`work/nr_daemon` + `work/libnr_layer.so`, GPU-shared, Arc 140V, light `stall=0`):**

| Preset / Resolution | `render_scale` | Network Field | Sync Vulkan (`net` / `tot` / FPS) | Sync `XMX_OPENCL=1` (`net` / `tot` / FPS) | Speedup (`net` / FPS) |
| --- | ---: | --- | --- | --- | --- |
| **B / 720p** (`1280x720`) | `0.4` | `512x320` | `13.0` / `15.0 ms` / `67.0 FPS` | **`9.0`** / **`11.0 ms`** / **`88.6 FPS`** | **`1.44x`** / **`1.32x`** |
| **B / 720p** (`1280x720`) | `0.5` | `640x384` | `20.0` / `22.0 ms` / `45.4 FPS` | **`13.0`** / **`15.0 ms`** / **`66.9 FPS`** | **`1.54x`** / **`1.47x`** |
| **B / 720p** (`1280x720`) | `0.75` | `960x576` | `39.5` / `42.0 ms` / `23.6 FPS` | **`27.0`** / **`29.0 ms`** / **`33.5 FPS`** | **`1.46x`** / **`1.42x`** |
| **B / 720p** (`1280x720`) | **`1.0`** | **`1344x768`** | `69.0` / `72.0 ms` / `13.6 FPS` | **`47.0`** / **`50.0 ms`** / **`19.8 FPS`** | **`1.47x`** / **`1.46x`** |
| **B / 1080p** (`1920x1080`) | `0.4` | `768x448` | `25.0` / `28.0 ms` / `35.4 FPS` | **`16.0`** / **`19.0 ms`** / **`51.7 FPS`** | **`1.56x`** / **`1.46x`** |
| **B / 1080p** (`1920x1080`) | `0.5` | `960x576` | `39.0` / `42.5 ms` / `23.2 FPS` | **`26.0`** / **`29.0 ms`** / **`33.3 FPS`** | **`1.50x`** / **`1.44x`** |
| **B / 1080p** (`1920x1080`) | `0.75` | `1472x832` | `82.0` / `87.5 ms` / `11.4 FPS` | **`57.0`** / **`62.0 ms`** / **`16.0 FPS`** | **`1.44x`** / **`1.40x`** |
| **B / 1080p** (`1920x1080`) | **`1.0`** | **`1920x1152`** | `143.0` / `150.0 ms` / `6.6 FPS` | **`101.0`** / **`108.5 ms`** / **`9.1 FPS`** | **`1.42x`** / **`1.38x`** |
| **A / 720p** (`1280x720`) | **`1.0`** | **`1344x768`** | `128.5` / `131.5 ms` / `7.5 FPS` | **`88.0`** / **`91.0 ms`** / **`10.9 FPS`** | **`1.46x`** / **`1.45x`** |
| **A / 1080p** (`1920x1080`) | **`1.0`** | **`1920x1152`** | `252.5` / `259.5 ms` / `3.8 FPS` | **`189.0`** / **`195.0 ms`** / **`5.1 FPS`** | **`1.34x`** / **`1.34x`** |

- **Decoupled Async at `render_scale=1.0` (Preset B, paced ~75–81 FPS GPU load, `NR_LAYER_GPU_ASYNC=1 XMX_QUEUE_FAMILY=compute`):**
  - **720p (`1344x768`, base `80.9 FPS`):** Async Vulkan `80.1 FPS` (`8.2 NR/s`, `avg_net=114.1 ms`) vs **Async OpenCL `79.6 FPS` (`11.9 NR/s`, `avg_net=76.1 ms`, `avg_submit=0.03 ms` — `1.50x` fresher neural updates)**.
  - **1080p (`1920x1152`, base `75.2 FPS`):** Async Vulkan `74.0 FPS` (`4.4 NR/s`, `avg_net=214.5 ms`) vs **Async OpenCL `73.9 FPS` (`6.2 NR/s`, `avg_net=148.1 ms`, `avg_submit=0.05 ms` — `1.45x` fresher neural updates)**.

### 5.4 Deep Kernel & Graph Fusion Pass (`-29.5%` / `-33.0%` Additional OpenCL Speedup, 100% Bit-Exact)

A follow-up profiling and kernel-engineering pass on `src/engine/opencl/xe2_kernels.cl` and `src/engine/nr_opencl_xe2.c` (`XMX_CL_PROFILE=N` opt-in event profiler, 0 overhead when unset) achieved a further **`1.30–1.50x`** speedup over the initial OpenCL integration while preserving **`max_err = 0.000000` (`100.000%` bit-exact vs Vulkan)** and **0 bytes of register spill (`CL_KERNEL_PRIVATE_MEM_SIZE == 0`)** across all 37 kernels:

- **Per-kernel GRF & occupancy tuning (`USE_256[]`):** Moved 128-GRF-clean kernels (`gemm_residual_fp16`, `gemm_residual_rev_fp16`, `gemm_qkv_vit_e4m3`, `gemm_qkv_win_fp16`, `ffn_fused_stem`, all `mega_*`, `window_block_*`, `ffn_mix_c64/c128`, attention, and unary) to `prog_auto` (`max_wg=1024`, 2x thread occupancy, 0 spills), keeping wide-tile compute GEMMs on `prog_256` (`max_wg=512`, 0 spills).
- **Wide Xe2 block IO + SLM block reads:** Switched 16-bit weight/activation reads to `transform_16b_16r16x2c` / `read_16b_8r16x2c`, and transposed `slm_K[2][4][8][16]` so every attention & mega kernel reads `K^T` via `intel_sub_group_block_read8` (8 block reads instead of 64 scalar gathers).
- **2-pass exact graph-liveness peephole fusion (`fuse_c32_graph()`, disable with `XMX_CL_NO_MEGA=1`):** Reduced `1080p rs=0.4` from `177 -> 144` passes and `720p rs=1.0` from `162 -> 130` passes, eliminating intermediate DRAM round-trips across all high-resolution stages:
  - **C=32 mega-kernels:** `mega_stem_window_pool` (Block 0), `mega_merge_window_head` (Block 70), `mega_ffn_window_c32` (with `hc += 32` `16r16x2c`), `mega_ffn_window_c32_pool` (absorbs E4M3 skip + 2x2 pool), `mega_upsample_ffn_window_c32` (absorbs decoder `upsample_add` + `raw_a`/`cur` elimination).
  - **C=64 / C=128 fused blocks:** `ffn_mix_c64` (`2.03x`) & `ffn_mix_c128` (`1.43x`) fusing branched FFN + mix GEMM + residual in registers/SLM; `window_block_c64` (`3.1x`) & `window_block_c128` (`2.1x`) plus `_pool` transition variants fusing QKV + window attention + output projection + skip/pool (eliminating Q/K/V/merged DRAM); `unary_publish_pool2_v4` for C=256/512 transitions.
- **7-op pure 32-bit `unpack_e4m3_vnni8` + `64x32` register-blocked E4M3 GEMMs:** `gemm_e4m3_64x32` (`M >= 64, tiles >= 128`) and `gemm_qkv_vit_e4m3_64x32` (`M >= 128`) execute 16 DPAS per `B` load/unpack (`1.41x` faster on `gemm_e4m3`, `1.33x` on `gemm_qkv_vit_e4m3`).
- **Hardware 2D-block zero-padding for shifted window borders:** `intel_sub_group_2d_block_read_16b_8r16x1c/x2c` with surface `(row_ptr, C*2, W, C*2)` and coord `(k, wx0)` hardware-zero-pads `wx0 < 0` and `wx0 + 7 >= W` identically to bounds-checked scalar gathers (`0` diffs verified), removing scalar border loops in `gemm_qkv_win_e4m3` (`-41%` at 1080p, `-29%` at 720p), `gemm_qkv_win_fp16`, and `window_block_c64/c128`.

#### Measured Locked-1950 MHz Sync Matrix (`work/nr_daemon` + `work/libnr_layer.so`, GPU-shared, Arc 140V)

| Preset / Resolution / `render_scale` | Vulkan Mesa 26.2 (`p50` / FPS) | OpenCL Xe2 Exact (`p50` / FPS / CL span) | Speedup vs Vulkan | OpenCL Xe2 `fast` (`p50` / FPS / CL span) |
| --- | --- | --- | --- | --- |
| **B / 720p** (`1280x720`, `rs=0.4`) | `14.20 ms` (`70.2 FPS`) | **`7.99 ms` (`125.0 FPS`, `6.32 ms` span)** | **`1.78x`** | `7.62 ms` (`131.4 FPS`, `5.79 ms`) |
| **B / 1080p** (`1920x1080`, `rs=0.4`) | `27.58 ms` (`36.2 FPS`) | **`14.07 ms` (`70.9 FPS`, `11.39 ms` span)** | **`1.96x`** | `12.99 ms` (`77.1 FPS`, `10.11 ms`) |
| **B / 1080p** (`1920x1080`, `rs=0.3`) | `20.32 ms` (`49.2 FPS`) | **`10.78 ms` (`92.8 FPS`, `8.18 ms` span)** | **`1.88x`** | `9.79 ms` (`101.6 FPS`, `7.21 ms`) |
| **B / 720p** (`1280x720`, **`rs=1.0`**) | `72.56 ms` (`13.8 FPS`) | **`34.59 ms` (`28.8 FPS`, `31.27 ms` span)** | **`2.10x`** | `30.86 ms` (`32.1 FPS`, `27.46 ms`) |
| **B / 1080p** (`1920x1080`, **`rs=1.0`**) | `147.96 ms` (`6.7 FPS`) | **`75.11 ms` (`13.3 FPS`, `69.36 ms` span)** | **`1.97x`** | `67.86 ms` (`14.8 FPS`, `61.66 ms`) |
| **A / 720p** (`1280x720`, `rs=0.4`) | `27.07 ms` (`36.8 FPS`) | **`14.20 ms` (`70.3 FPS`, `11.86 ms` span)** | **`1.91x`** | `13.12 ms` (`76.4 FPS`, `10.67 ms`) |
| **A / 1080p** (`1920x1080`, `rs=0.4`) | `49.42 ms` (`20.2 FPS`) | **`23.57 ms` (`42.5 FPS`)** | **`2.10x`** | `23.01 ms` (`43.5 FPS`, `19.85 ms`) |

#### Single-Quantum Verification Under 100% GPU Load (`1920x1080`, `stall=1800`, bare game `55.4 FPS` / `18.36 ms`)

- Bringing `1080p B rs=0.4` OpenCL span down from `16.19 ms` to **`11.39 ms`** (`< 12 ms`) eliminated the Intel Xe2 GuC `ccs` preemption penalty under 100% GPU load (`NR_LAYER_GPU_ASYNC=1 XMX_QUEUE_FAMILY=compute`):
  - **Async Vulkan (`rs=0.4`):** `avg_net = 89.88 ms` (`3.6x` GuC preemption blowup from `25 ms`).
  - **Async OpenCL Exact (`rs=0.4`):** **`avg_net = 12.13 ms`** (**`7.4x` lower network latency than Vulkan under 100% GPU load**, essentially zero preemption penalty vs `11.39 ms` idle!).
  - **Async OpenCL Exact (`rs=0.3`):** **`avg_net = 9.14 ms`**.
  - **Sync (`rs=0.4`, same 100% load):** Vulkan `21.3 FPS` (`46.89 ms`) -> OpenCL Exact **`30.3 FPS` (`33.00 ms`, `+42%`)**.

#### Live Cyberpunk 2077 Sync Sweep After Optimization (`1920x1080`, `VKD3D_CONFIG=nodxr`, `nr-run --opencl`, 16,219 frames, zero lag)

- `rs=0.30` (`576x384`, 2,504 frames): **`net p50 = 8.0 ms`**, `prep = 18.4 ms`, `total = 28.0 ms` (**`35.7 FPS`**).
- `rs=0.40` (`768x448`, 12,130 frames): **`net p50 = 12.0 ms`** (`p95 = 13.0 ms`), `prep = 20.1 ms`, `total = 33.0 ms` (**`30.3 FPS`** vs `16–17 ms` net pre-opt and `26 ms` Vulkan).
- `rs=0.45` (`896x512`, 74 frames): **`net p50 = 14.0 ms`**, `total = 36.0 ms` (`27.8 FPS`).
- `rs=1.00` (`1920x1152`, 345 frames): **`net p50 = 85.0 ms`**, `total = 111.0 ms` (`9.0 FPS`).

### 5.5 Remaining Future Work

- **Windows support:** Implement Win32 NT handle import (`cl_khr_external_memory_win32` or Level Zero `zeMemAllocDevice` NT handles) matching `nr_gpu_bridge`'s existing Win32 external handles and verify on Intel's Windows OpenCL driver.
- **Discrete Arc B-series measurements:** Benchmark `XMX_OPENCL=1` on Arc B580 / B570 / Pro B70 where `456+ GB/s` GDDR6 lifts the DRAM ceiling.
- **Auto-enable evaluation:** After live game testing across multiple DXVK/VKD3D titles, evaluate enabling `XMX_OPENCL=1` automatically on Linux Xe2 GPUs.
