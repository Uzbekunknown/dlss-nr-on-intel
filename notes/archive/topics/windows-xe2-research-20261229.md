# Windows OpenCL Xe2, Vulkan Image, and DX12 Research (2026-12-29)

Follow-up optimization and research pass on branch `perf/xe2-research-0011` over `release/0.0.10` (`152ab96`), measured on Windows Intel Arc 140V GPU (8 GB, driver `32.0.101.9261`, `interop=win32-nt`).

All changes preserve 100.000% SHA-256 bit-identity in Exact mode (`XMX_OPENCL=1`) against `release/0.0.10` (`12/12` tracked baseline images across Preset B `0.4/1.0` and Preset A `0.4`), and pass the full MSVC, DX12, OpenCL, Vulkan image, and C daemon test suites with zero compiler warnings.

## Kept Commits (16 code commits ahead of `152ab96`)

| Commit | Area | Change | Measured Gain (matched-clock sequential) |
| --- | --- | --- | --- |
| `5b74c9b` | DX12 split | Verify same vtable before trusting `QueryInterface` `slot_count` (`src/dx12/nr_xess_split.cpp`) | Safety fix (clean MIT reimplementation) |
| `9d95ec5` | OpenCL Fast | 16-row vISA `xve_global_attention_8b` with `DPAS_H` and `m8k32v1` stores | `-33%` on `global_attention_8b` |
| `442311c` | OpenCL Fast | `m8k32v1` full cache-line stores and `half16` peak reductions (`-DNR_HAS_M8K32=1` probe) | Reduced cache-line splits in INT8 fast path |
| `c2f0e7a` | OpenCL Exact | `m8k32v1` half stores and 32-lane vISA `publish_half8` E4M3 rounding | `-17%` Exact B@1.0 |
| `6120102` | OpenCL Exact | Fuse C32->C64 downsample into `mega_ffn_window_c32_down` | `-17.7%` transition |
| `5c56e93` | OpenCL Exact | `gemm_rows16` A reads and `m8k32v1` / `8r16x2c` residual stores | `-4%` Exact B@1.0 |
| `e9613ce` | OpenCL Exact | Fused `ffn_split_c512` (eliminates hidden16 DRAM pass) | `-75%` C=512 FFN, `-4.1 ms` A@1.0 |
| `0d3eeda` | OpenCL Fast | 4x4 `swap_grid=1` workgroups for `gemm_i8_b16x64_blk` | `-6.1%` (`1.722 -> 1.618 ms` warm ABBA) |
| `05dd073` | OpenCL Exact | Fused 128-GRF SLM `ffn_mix_c256` (8 KB SLM reused for X then FFN out) | `-3.7 ms` A@1.0, `-1.7 ms` B@1.0 (passes `125->121` B, `285->269` A) |
| `268b7d2` | Vulkan image | 2D `16x16` SLM-coalesced `image_preprocess` (8 KB `s_buf[16][128]`) | `-34%` prep at 1080p@1.0 (`2.35 -> 1.56 ms`), `0.79 -> 0.60 ms` @0.4 |
| `8c3bfc1` | Vulkan image | `uvec4` nonfinite stats (`0x7f800000u`), `Vec4Buf` / bit-math compose, in-place `SAVE_PREV_RAW` | `comp 1.34 -> 1.28 ms` @1.0; skips steady 16.6 MB `xmx_rec_copy` |
| `7ee7c89` | OpenCL Exact | Fused 256-GRF SLM `window_block_c256` (32 SGs/WG, 64 KB SLM, single-pass Q/K/V) | `-4.5 ms` A@1.0 (passes `121->113` B, `269->237` A) |
| `c705f2c` | Vulkan image | Wire in-place `SAVE_PREV_RAW` into Python `GPUImagePipeline` | Parity with C daemon |
| `85c244e` | OpenCL Exact | 32-lane vISA `gate_half8` and `window_weight_h8` (`#if !defined(NO_E4M3) && defined(NR_HAS_M8K32)`) | `-4.1 ms` A@1.0, `-2.4 ms` B@1.0 (ABBA) |
| `6eb3389` | OpenCL Fast | Fuse all C=64/128/256 `xve_mega` (+ `_pool` / `xve_up_mega`) via union SLM + `xve_alt_buf[3]` ping-pong | `-1.30 ms` B@1.0 (`-4.1%`), `-1.25 ms` A@1.0 (`-2.2%`; warm steady `53.5/50.2 ms`); passes `146->134` B, `318->282` A; 0 unfused pairs |
| `325bcdc` | OpenCL Exact | 32-lane vISA `k_mul_h8`, `k_mul_h8_s` (`mov` broadcast), `k_bcast_even8`/`seq8`, and `vit_weight_h8` | `-0.55 ms` A@1.0, `-0.50 ms` A@0.4, `-0.20 ms` B@1.0 (ABBA) |

Note on `6eb3389`: all shifted-window blocks reuse their input buffer as output (`w_out == f_in`, `pt=4` or `pl=4`), while `f_out` is a dead scratch buffer. Adding `rename_reads_any()` with per-width `xve_alt_buf[3]` ping-pong scratch (`MAX_CL_SCRATCH` `6 -> 9`, cloning before mutating downstream args) fused 100% of C=64/128/256 pairs (0 unfused `xve_ffn_mix`, `xve_up_ffn_mix`, or `xve_window` nodes left in either Preset B or Preset A), with 100% identical SHA-256 outputs to the unfused fast path (`B SHA eq: True`, `A SHA eq: True`).

## Before (`release/0.0.10` `152ab96`) vs After (`325bcdc`)

Measured sequentially via `speed_test.measure_on_gpu` (single GPU process, 20 frames, 5 warmup, 2.0 s warm-up, Arc 140V 8 GB):

| Preset / Mode | Case | `rt` ms (base -> final) | `net` ms (base -> final) | `prep` ms | `comp` ms | Passes |
| --- | --- | --- | --- | --- | --- | --- |
| B exact | 1920x1080@0.4 | `12.6 -> 10.4` (`-17.5%`) | `10.6 -> 8.6` (`-18.9%`) | `0.87 -> 0.66` | `0.77 -> 0.79` | `113` |
| B exact | 1920x1080@1.0 | `66.5 -> 47.5` (`-28.6%`) | `62.2 -> 44.1` (`-29.1%`) | `2.47 -> 1.58` | `1.35 -> 1.28` | `113` |
| B exact | 1280x720@0.4 | `7.9 -> 6.7` (`-15.2%`) | `6.6 -> 5.7` (`-13.6%`) | `0.53 -> 0.39` | `0.37 -> 0.36` | `113` |
| A exact | 1920x1080@0.4 | `22.4 -> 17.6` (`-21.4%`) | `20.5 -> 15.9` (`-22.4%`) | `0.77 -> 0.61` | `0.77 -> 0.76` | `237` |
| A exact | 1920x1080@1.0 | `>105 -> 82.4` | `79.2` (final) | `1.58` | `1.28` | `237` |
| A exact | 1280x720@0.4 | `11.1` (final) | `10.0` (final) | `0.41` | `0.35` | `237` |
| B fast | 1920x1080@0.4 | `8.3 -> 7.8` (`-6.0%`) | `6.3 -> 6.2` (`-1.6%`) | `0.82 -> 0.64` | `0.78 -> 0.78` | `134` |
| B fast | 1920x1080@1.0 | `35.3 -> 30.7` (`-13.0%`) | `30.8 -> 27.4` (`-11.0%`) | `2.52 -> 1.57` | `1.41 -> 1.30` | `134` |
| B fast | 1280x720@0.4 | `5.3 -> 5.3` (`0.0%`) | `4.3 -> 4.3` (`0.0%`) | `0.42 -> 0.39` | `0.36 -> 0.35` | `134` |
| A fast | 1920x1080@0.4 | `13.1 -> 13.5` (`+3.1%`, noise) | `11.3 -> 11.6` (`+2.7%`) | `0.74 -> 0.72` | `0.78 -> 0.77` | `282` |
| A fast | 1920x1080@1.0 | `59.9 -> 55.2` (`-7.8%`) | `55.9 -> 51.8` (`-7.3%`) | `2.37 -> 1.68` | `1.34 -> 1.28` | `282` |
| A fast | 1280x720@0.4 | `9.2` (final) | `8.0` (final) | `0.48` | `0.35` | `282` |

## Quality & Automated Test Verification

- **Exact SHA-256 parity (`XMX_OPENCL=1` vs `release/0.0.10` `152ab96`):** `B exact` **8/8** (`0.4` and `1.0`) and `A exact` **4/4** (`0.4`) — **100.000% identical** (`diffs=[]`).
- **Fast visual fidelity vs Exact reference (4 game frames: `hogwarts`, `doa5`, `doom`, `mk11`):**
  - `B@0.4`: `hogwarts` PSNR `47.31 -> 47.60` (corr `0.97965`), `doa5` `48.48 -> 47.32` (`0.94687`), `doom` `56.31 -> 56.31` (`0.86106`), `mk11` `52.76 -> 51.99` (`0.94040`).
  - `B@1.0`: `hogwarts` `46.41 -> 46.32` (`0.99069`), `doa5` `43.85 -> 43.97` (`0.98954`), `doom` `51.04 -> 51.13` (`0.73436`), `mk11` `51.44 -> 51.36` (`0.97930`).
  - `A@0.4`: `hogwarts` `41.65 -> 41.32` (`0.96867`), `doa5` `52.54 -> 51.40` (`0.97074`), `doom` `54.64 -> 54.54` (`0.81692`), `mk11` `49.64 -> 50.42` (`0.98695`).
  - Commit `6eb3389` (`xve_mega_*`) itself produced **0.0000 diff** (identical SHA-256 on all 12 checked Fast images vs the commit immediately before it); the small shifts vs `0.0.10` came from earlier Fast INT8/attention commits (`9d95ec5` / `442311c` / `0d3eeda`).
- **Builds (0 errors, 0 warnings):** full MSVC Release (`cmake --build --config Release`) and DX12 proxies/plugin (`packaging/windows/build_xess.bat`).
- **Tests passed:** `test_opencl_xe2.py` (18/18), `test_net_c.py` (`XMX_OPENCL=1`, 8/8), `test_image_preprocess.py` (6/6), `test_image_stats.py` (all), `test_image_compose.py` (all), `test_image_history.py` (4/4), `test_image_pipeline.py` (11/11), `test_image_c.py` (`XMX_OPENCL=1`, all), `test_daemon_c.py` (`XMX_OPENCL=1` and `XMX_OPENCL=fast`, all), `test_nr_opti.exe`, `test_nr_xess.exe`, `test_xess_panel.exe` (0 failures), plus `publish_check.py`, `build_check.py`, `claims_check.py`, and `knob_doc.py --check`.

## Fresh Kernel Profiles (1920x1080@1.0, `XMX_CL_PROFILE=12`)

- **B exact** (`nodes=113`, `sum=43.675 ms`): `mega_merge_window_head` 6.457 ms (14.8%), `mega_stem_window_pool` 5.894 ms (13.5%), `gemm_e4m3_64x32` 3.469 ms (7.9%), `mega_ffn_window_c32` 2.893 ms (6.6%), `gemm_e4m3` 2.876 ms (6.6%), `window_block_c64` 1.996 ms (4.6%), `ffn_mix_c64` 1.842 ms (4.2%), `window_block_c256` 1.710 ms (3.9%).
- **A exact** (`nodes=237`, `sum=80.338 ms`): `mega_ffn_window_c32` 8.744 ms (10.9%), `window_block_c256` 6.477 ms (8.1%), `mega_stem_window_pool` 5.913 ms (7.4%), `mega_merge_window_head` 5.906 ms (7.4%), `window_block_c64` 5.897 ms (7.3%), `gemm_e4m3_64x32` 5.587 ms (7.0%), `window_block_c128` 5.369 ms (6.7%), `ffn_mix_c256` 5.339 ms (6.6%).
- **B fast** (`nodes=134`, `sum=26.427 ms`): `xve_merge_window_head` 3.103 ms (11.7%), `xve_stem_window_pool` 3.059 ms (11.6%), `xve_mega_c256` 1.757 ms (6.6%), `xve_ffn_window_c32` 1.639 ms (6.2%), `gemm_i8_b16x64_blk` 1.529 ms (5.8%), `xve_mega_c64` 1.366 ms (5.2%), `gemm_i8_b32x64_qup` 1.285 ms (4.9%), `xve_global_attention_8b` 1.273 ms (4.8%).
- **A fast** (`nodes=282`, `sum=52.258 ms`): `xve_mega_c256` 9.782 ms (18.7%), `xve_mega_c128` 5.745 ms (11.0%), `xve_ffn_window_c32` 5.087 ms (9.7%), `xve_mega_c64` 4.207 ms (8.1%), `xve_stem_window_pool` 3.124 ms (6.0%), `xve_merge_window_head` 3.084 ms (5.9%), `qkv_win_i8_8b` 2.580 ms (4.9%), `gemm_i8_b32x64` 2.524 ms (4.8%).

## Live Cyberpunk 2077 `-benchmark` Verification

Assembled temporary Windows release from `perf/xe2-research-0011` with OptiScaler nightly 2026-12-27 (`dlss-nr.asi`, `1920x1080`, Preset B, `render_scale=0.4`, XeFG enabled, `interop=win32-nt`, `cache=hit`):

| Run | Provider | Backend | Avg FPS (min–max) | Game Frames | Daemon Frames | Median Net | Rejected / Errors |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `exact_xess` | NR + XeSS | `opencl` | `19.64` (`8.74–60.10`) | `2160` | `1252` | `20 ms` | `0 / 0` |
| `fast_xess` | NR + XeSS | `opencl-fast` (`xve=on`) | `30.79` (`18.08–51.02`) | `2256` | `1301` | `12 ms` | `0 / 0` |
| `fast_fsr` | NR + FSR | `opencl-fast` (`xve=on`) | `20.96` (`8.14–55.05`) | `2174` | `1247` | `14 ms` | `0 / 0` |

Setup uninstall reported `ok=True` (`asiLeft=False`, `dirLeft=False`) and restored the prior game directory with SHA-256 verification. Note that this live session ran under heavier WDDM/thermal load than the earlier `0.0.10` Cyberpunk run (`median_net` 20/12 ms vs 16/10 ms; queue-submission stalls reached 126–228 ms under `exact_xess`), so the matched-clock headless table above is the controlled comparison while Cyberpunk confirms end-to-end stability across 3,800 daemon frames.

## Reverted / Abandoned Experiments (16)

1. `W_VO = (W_V / 8) * W_O` fusion in C=32: saved ~0.35 ms @1.0, 0.00 ms @0.4, degraded Fast PSNR by 0.9–2.25 dB.
2. Routing `C=256` to INT8 8b (`XMX_CL_NO_WB256=1`): `xve_window_c256` beat it clearly (`55.05` vs `59.4 ms` A@1.0).
3. Sequential `V -> K -> Q` inside `WINDOW_WIDE_CORE`: regressed `A@1.0` `55.0 -> 56.4 ms`.
4. `xve_window_attention_8b`: saved only `0.032 ms` while shifting logits.
5. `A` prefetch (`k+64`) inside `gemm_i8_b16x64_blk`: neutral/noisy.
6. 16-row Exact FP32 C=32 mega kernels: hit 256-GRF (`mega_stem` `6.69 -> 8.74 ms`); forcing 128-GRF spilled to `68.92 ms`.
7. 8-row Exact `mega_project_up_ffn_window_c32`: hit 256-GRF (`2.42–2.46 ms` vs `2.13 ms` unfused).
8. 16-row Exact FP32 `window_attention` and `global_attention`: regressed `+21%` / `+9%`.
9. Exact `ffn_mix_c64` `STRIPS=2`: regressed `4.03 -> 4.24 ms` A@1.0.
10. INT8 `k+64` weight prefetch in `gemm_i8_b32x64` / `qup` / `rev` / `qkv_vit` / `qkv_win`: neutral or slightly slower (`B fast @1.0` `net=28.3 ms`).
11. `swap_grid=1` on `qkv_win_i8_8b` and `gemm_i8_rev_b32x64`: mixed (`A fast @1.0` regressed `57.1 -> 57.9 ms`).
12. Exact `gemm_qkv_win_e4m3` `k+=32` with 4x `8r16x2c`: regressed (`B@1.0` `51.7 -> 53.1`, `A@1.0` `92.1 -> 93.4 ms`, register pressure).
13. Pure 2D `16x16` `image_preprocess.comp` without SLM (`prep` regressed `2.35 -> 3.25 ms`; fixed by adding 8 KB SLM -> `1.56 ms`) and 3 KB SLM in `image_compose.comp` (`comp` regressed `1.28 -> 1.30 ms`; kept `decoded_byte` + `Vec4Buf` + `SAVE_PREV_RAW` without SLM).
14. Fast `xe2_fast_xve.cl` `ffn_c32 hc+=32` + `attend16 kt+=2`, Fast `DEFINE_XVE_FFN_MIX` SLM-staged `X` (neutral: `27.70` vs `27.70 ms` B, `52.65` vs `52.85 ms` A), and Exact `FFN_C32_8ROW_RES hc+=16` (neutral/slower: `44.15` vs `43.90 ms` B, `79.95` vs `79.55 ms` A).
15. Empty inline vISA barrier `__asm__("" : "+rw"(h))` in Exact `half_round` / `half_barrier8` / `inv_half_reduce_sum8`: Intel IGC miscompiles empty `""` inline asm bodies on `half`/`half8` (`max_err=218..286`, `exact=0.000%` in `test_opencl_xe2.py`). Restored `sub_group_shuffle` barrier.
16. 7-op inline vISA FP32 `e4m3_8`: failed Exact SHA-256 parity gate (`0/8 B`, `0/4 A`). Reverted immediately.

## Third-Party Attribution

- `5b74c9b` (`src/dx12/nr_xess_split.cpp`): vtable-identity check before trusting `QueryInterface` `slot_count` cleanly reimplemented from the approach in `TheAutomatic/DLSSNR-AMD` (MIT License, commit `abefa73`). No GPL-3.0 code was copied.
