# OpenCL Fast-Mode W8A8 INT8 DPAS and 8-Bit Attention on Arc 140V (2026-12-27)

> **The quality figures below compare with the Fast mode before these changes, on Tekken frames.** That
> mode, and this one, left out the E4M3 rounding between the layers and drew 42–107 % of NR's effect
> differently from Exact over frames of three games. Corrected, with faster C32–C256 kernels, in
> [the next note](windows-opencl-fast-xve-20261227.md).

The baseline is `ad65384`, including the earlier [C32](windows-opencl-c32-20261226.md)
and [C64, C128 and GEMM](windows-opencl-wide-gemm-20261227.md) changes. These
measurements cover the Fast-mode (`XMX_OPENCL=fast`, `-DNO_E4M3=1`) optimizations
while keeping Exact mode (`XMX_OPENCL=1`) 100% bit-exact against Vulkan and `ad65384`.
The GPU was an Intel Arc 140V on Windows with Win32 external memory (`win32-nt`).
The output was 1920×1080 in every run.

## Changes

Fast-mode-only kernels and packers are split into a separate embedded OpenCL unit,
`src/engine/opencl/xe2_fast_int8.cl`, which is appended to `xe2_kernels.cl` only
when `XMX_OPENCL=fast` is active. Exact mode never compiles or creates kernels for
the Fast-only paths.

- **Blocked-B W8A8 INT8 DPAS pipeline (`C = 256, 512, 1024`):**
  - One-time weight repacking (`pack_weights_i8_blk`, cached per weight buffer) into
    `[G, N/32, K/32, 2, 8, 16]` uint32 Blocked-B INT8 layout with per-column FP32
    scales, allowing linear 1024-byte `intel_sub_group_block_read8` weight loads
    without L1 cache set aliasing.
  - Coalesced activation row quantization (`pack_rows_i8_short` for `K <= 512`,
    `pack_rows_i8_long` for `K >= 1024`).
  - 256-GRF `32×64` INT8 DPAS kernels (`gemm_i8_b32x64`, `gemm_i8_rev_b32x64`,
    `qkv_vit_i8_b32x64`, `qkv_win_i8_b32x64`) with paired `16b_8r16x2c` skip loads
    and hoisted row-clipped stores.
- **Fused wide FFNs (`C = 256, 512, 1024`):**
  - Bottleneck (`C = 1024`, `H = 4096`): `gemm_i8_b32x64_qup` fuses `FFN_up` with
    in-register `gate_half8` and per-64-column INT8 quantization via an 8-shuffle
    `pack_8x32_i8` helper, feeding a zero-spill `gemm_i8_b16x64_blk` (`M >= 384`,
    `SK = 1`) or `gemm_i8_b32x32_blk` down-projection without a `K = 4096` row pack.
  - Branched `C = 256`: `ffn_branched_c256_i8` keeps 256 rows/WG per group with
    INT8 `W1` and FP16 `W2`.
  - Split `C = 512`: `ffn_split_c512_i8` fuses the two batched `gemm_fp16` passes
    (INT8 `W1` + FP16 `W2`) and eliminates the `hidden16` DRAM round-trip.
- **8-bit QKV and attention (`window_attention_8b`, `global_attention_8b`):**
  - When Q, K, and V are dead after attention, `qkv_win_i8_8b` and `qkv_vit_i8_8b`
    write normalized `int8` Q and K (using `pack_8x32_i8`) and packed 1-byte E4M3 V
    (`pack_e4m3_rows4`), halving QKV DRAM traffic.
  - 128-GRF `window_attention_8b` and `global_attention_8b` evaluate Q·Kᵀ with 4×
    `intel_sub_group_i8_i8_matrix_mad_k32` DPAS ops and unpack E4M3 V directly into
    SLM (`unpack_e4m3_vnni4`), folding the `256.0f` E4M3 dequant scale into the
    softmax reciprocal.
- **Fast-mode `C = 32, 64, 128` and shared math optimizations:**
  - Zero-shuffle `half_round` / `half_barrier8`, FP32 butterfly reductions
    (`fast_reduce_sum8_f`, `fast_norm_rcp_f8`, `native_rsqrt`/`native_recip`), and
    pre-scaled FP16 attention bias (`pack_bias_h16`, cached per bias buffer).
  - Lean-GRF `FFN_C32_8ROW_RES` (`hc += 16`, accumulator pre-initialized to
    `skip * FfnCos`), `WB_C32_OUT_PROJ` pre-init, and FP16 `row_sum` in
    `WINDOW_SCORE_AND_INV` across the `C = 32, 64, 128` window kernels.
  - Moved `ffn_mix_c128` into the 256-GRF program (`NR_GRF_256`) to eliminate
    128-GRF spilling while keeping `sk0, sk1` separate from `xv` so `xv` expires
    immediately after `W1/W2`.

### Rejected experiments

Measured on Arc 140V and excluded from the final code:

- **1-byte E4M3 `Skip0` (`mega_stem_window_pool` / `mega_merge_window_head`):**
  microbenchmarked `4.832 → 4.942 ms` (slower) and `5.004 → 4.972 ms` (neutral);
  both kernels are compute-bound rather than DRAM-bound.
- **128-GRF `gemm_fp16_trans` (`16×32/SG` transition GEMM):** profiled neutral
  against 256-GRF `gemm_fp16` (`1.629 vs 1.603 ms` across 10 calls on A@1.0).
- **Multi-pair `ffn_mix_c64` (`lws = 128/256`) and `ffn_mix_c128` `STRIPS = 3, 4`:**
  `p = 1 lws = 32` (`0.537 ms`) beat `p = 4` (`0.543 ms`) and `p = 8` (`0.560 ms`);
  `STRIPS = 2` in 256-GRF (`0.364 ms`) beat `STRIPS = 3` (`0.524 ms`) and `4` (`0.487 ms`).
- **INT8 `W2` in branched/split FFNs and INT8 `ffn_mix_c64/128/256` / `window_block_c64/128`:**
  added quantization overhead or exceeded quality error budgets without net speedup.
- **Online-quantized `global_attention`:** slower than pre-quantized `qkv_vit_i8_8b` + `global_attention_8b`.

## Frame and network times

The table gives median NR frame and network times in milliseconds without event
profiling, comparing `ad65384` against the updated backend in the same OpenCL
context (20 alternating ABBA/BAAB groups per Fast cell; 10 groups per Exact
non-regression cell). Timings exclude input upload, game rendering, proxy work,
and presentation.

| Preset | Mode | Scale | Field | Frame base → opt (ms) | Frame Δ | Net base → opt (ms) | Net Δ | Wins | Clock (MHz) |
| --- | --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| B | Fast | 0.40 | 768×448 | 10.631 → 9.201 | -13.45% | 8.813 → 7.374 | -16.33% | 20/20 | 1850 / 1950 |
| B | Fast | 0.55 | 1088×640 | 19.755 → 16.571 | -16.12% | 17.273 → 14.111 | -18.31% | 20/20 | 1950 / 1950 |
| B | Fast | 0.80 | 1536×896 | 34.893 → 29.059 | -16.72% | 31.240 → 25.367 | -18.80% | 20/20 | 1950 / 1950 |
| B | Fast | 1.00 | 1920×1152 | 55.055 → 43.895 | -20.27% | 50.945 → 39.767 | -21.94% | 20/20 | 1950 / 1950 |
| A | Fast | 0.40 | 768×448 | 19.707 → 15.695 | -20.36% | 17.821 → 13.869 | -22.18% | 20/20 | 1950 / 1950 |
| A | Fast | 0.55 | 1088×640 | 33.899 → 27.265 | -19.57% | 31.439 → 24.743 | -21.30% | 20/20 | 1950 / 1950 |
| A | Fast | 0.80 | 1536×896 | 65.283 → 50.862 | -22.09% | 61.608 → 47.197 | -23.39% | 20/20 | 1950 / 1950 |
| A | Fast | 1.00 | 1920×1152 | 106.920 → 80.712 | -24.51% | 102.763 → 76.497 | -25.56% | 20/20 | 1950 / 1950 |
| B | Exact | 1.00 | 1920×1152 | 64.921 → 64.871 | -0.08% | 60.684 → 60.703 | +0.03% | 5/10 | 1950 / 1950 |
| A | Exact | 1.00 | 1920×1152 | 120.804 → 121.238 | +0.36% | 116.740 → 117.184 | +0.38% | 4/10 | 1950 / 1950 |

At `B Fast 0.40`, the clock dipped slightly below 1950 MHz during the sweep
(1850 / 1950 MHz; a dedicated 20-group repeat gave `11.154 → 9.601 ms`,
`-13.92%` frame / `9.082 → 7.561 ms`, `-16.74%` net, 20/20 wins, at
1775 / 1850 MHz). Exact paired medians at 1.00 were `-0.06%` (B) and `+0.01%` (A),
confirming zero regression in Exact mode.

A standalone event-profiled run (`XMX_CL_PROFILE=12`) on the production DLL at
scale 1.00 measured:

- **B Fast @ 1.00 (`182` nodes, `39.19 ms` GPU span):** C32 mega kernels `14.73 ms`
  (`mega_stem_window_pool` `4.75 ms`, `mega_merge_window_head` `5.09 ms`, other C32
  mega `4.90 ms`), C64 `ffn_mix`+`window_block` `5.01 ms`, C128 `ffn_mix`+`window_block`
  `4.08 ms`, INT8 GEMM/QKV/FFN + row pack `10.17 ms`, 8-bit attention `1.95 ms`,
  transitions + unary `2.89 ms`.
- **A Fast @ 1.00 (`438` nodes, `76.43 ms` GPU span):** C32 mega kernels `19.00 ms`,
  C64 `ffn_mix`+`window_block` `10.80 ms`, C128 `ffn_mix`+`window_block` `11.57 ms`,
  INT8 GEMM/QKV/FFN + row pack `27.30 ms`, 8-bit attention `4.28 ms`,
  transitions + unary `2.96 ms`.

## Method

A local timing DLL loaded both `ad65384` and the updated backend into the same
OpenCL context and shared buffer table. Both sides bound identical weights and
input/output buffers; each side executed its own graph fusion and kernel selection.
Groups alternated between ABBA and BAAB over four deterministic inputs from
`speed_test.frames`. Timers covered `GPUImagePipeline.process_device` and local
submission (`frame`) as well as the inner network execution (`net`). The production
`libxmx.dll` contains only the updated code.

For a standalone check, build the baseline and updated revisions separately, set
`XMX_OPENCL=fast` (or `XMX_OPENCL=1`), and run the GPU path in `src/cli/speed_test.py`
across `(1920, 1080)` at scales `(0.4, 0.55, 0.8, 1.0)` with one GPU process at a time.

## Output and parity checks

### Exact mode (`XMX_OPENCL=1`)

- **SHA-256 parity vs `ad65384`:** 15/15 cases matched (`0` mismatches) across
  1080p scales `0.4, 0.55, 0.8, 1.0` (synthetic fresh, shifted, and temporal frames,
  plus Tekken saved-game frames and odd size `837×481@0.95`).
- **`tests/engine/test_opencl_xe2.py`:** 14/14 checks passed (`max_err = 0.000000`,
  `100.000%` bit-exact vs Vulkan across `320×320`, `512×288`, `768×448`, `1088×640`,
  fused and unfused C32 head, `win32-nt` and `host-shadow` fallback, plus Fast-mode
  finite-head check).
- **Exact Tekken check (1.00):** `mean = 0.0000`, `max = 0` on both Preset B and Preset A.

### Fast mode (`XMX_OPENCL=fast`) quality vs `ad65384` Fast

Evaluated on saved Tekken frames (fresh single-frame and 4-frame temporal sequence)
in 8-bit sRGB levels (`/255`), plus odd-size `837×481@0.95` finite/sanity checks
(passed for both Preset B and Preset A):

| Preset | Scale | Fresh mean (/255) | Fresh PSNR | Fresh >4 | Fresh max | Seq mean (/255) | Seq PSNR | Seq >4 | Seq max |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| B | 0.40 | 0.1374 | 56.74 dB | 0.0000% | 3 | 0.1434 | 56.55 dB | 0.0000% | 2 |
| B | 0.55 | 0.0982 | 58.19 dB | 0.0000% | 3 | 0.1011 | 58.04 dB | 0.0000% | 3 |
| B | 0.80 | 0.0869 | 58.72 dB | 0.0000% | 3 | 0.0863 | 58.76 dB | 0.0000% | 2 |
| B | 1.00 | 0.0789 | 59.14 dB | 0.0000% | 4 | 0.0837 | 58.89 dB | 0.0000% | 4 |
| A | 0.40 | 0.3062 | 52.91 dB | 0.0063% | 8 | 0.3075 | 52.88 dB | 0.0000% | 5 |
| A | 0.55 | 0.1585 | 56.02 dB | 0.0013% | 6 | 0.1344 | 56.81 dB | 0.0000% | 4 |
| A | 0.80 | 0.1261 | 57.04 dB | 0.0032% | 19 | 0.1156 | 57.48 dB | 0.0008% | 7 |
| A | 1.00 | 0.1235 | 57.11 dB | 0.0036% | 17 | 0.1106 | 57.65 dB | 0.0019% | 14 |

All 135 Windows x64 CMake targets built with 0 MSVC warnings. `publish_check.py`,
`build_check.py`, and `claims_check.py` passed. Live game frame rates and other
GPUs were not measured.
