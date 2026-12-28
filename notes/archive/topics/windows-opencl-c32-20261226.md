# OpenCL C32 on Windows at high render scales (2026-12-26)

Compared with `ddb8de7` on an Intel Arc 140V (8 GB) via Win32 external memory.
The numbers are for NR alone. Game rendering, the presentation layer and DX12
proxy work are outside the timed region.

## GPU frame time

Preset B, OpenCL Exact, no event profiling. Times are medians in ms. The
percentage is the decrease in median frame time. A win means the two updated
frames in a group of four took less time in total than the two baseline frames.

| Output | Scale | Baseline | Updated | Reduction | Wins |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1920×1080 | 1.0 | 71.55 | 68.72 | 3.95% | 16/16 |
| 1920×1080 | 0.8 | 44.72 | 43.01 | 3.82% | 16/16 |
| 1280×720 | 1.0 | 32.75 | 31.56 | 3.64% | 16/16 |
| 1920×1080 | 0.4 | 13.49 | 12.99 | 3.72% | 15/16 |

The median sampled GPU clock was 1950 MHz on both sides except at 0.4,
where it was 1950 MHz before and 1900 MHz after. At 1080p and scale 1.0
the network alone took 66.90 ms before and 64.15 ms after.

## What changed

- Each half of a 16-lane subgroup now reduces four rows of the cosine norm.
  Both halves preserve the original channel pairing and rounding order. This
  helper also runs in the wider window blocks and the QKV kernels.
- The graph fuses the stem only for complete unshifted 8×8 windows. C32
  kernels interleave the two channel halves for contiguous subgroup writes.
  Border windows use clipped 2D block I/O. The decoder only fuses the
  four-pixel source read for even horizontal origins and widths.
- Pooling exchanges unquantized rows through local memory in two blocks.
  Two transformed loads provide the head projection weights in DPAS order.
  A single 2D store clips the unused head columns and out-of-range pixels.
  Compact heads with an unaligned row stride retain scalar stores.

## Separate profiling pass

At 1920×1080, scale 1.0, preset B, Exact, the median sum of the five
C32 kernel families fell from 26.64 to 24.02 ms (9.83%). Each entry is
the median GPU time for all calls of that kernel per frame, measured over
ten groups of four. The medians need not sum to the median total.

| Kernel | Baseline ms | Updated ms |
| --- | ---: | ---: |
| `mega_stem_window_pool` | 8.877 | 7.953 |
| `mega_merge_window_head` | 8.935 | 8.024 |
| `mega_ffn_window_c32` | 4.203 | 3.914 |
| `mega_ffn_window_c32_pool` | 2.169 | 2.004 |
| `mega_upsample_ffn_window_c32` | 2.440 | 2.127 |

The decoder upsample initially regressed in Fast with 2D stores everywhere.
Contiguous writes for complete windows fixed that regression. In Fast,
the median C32 sum fell from 19.73 to 17.08 ms (13.45%).

With profiling enabled, the 1080p frame medians at scale 1.0 were as follows.
All six clock medians were 1950 MHz.

| Preset | Mode | Baseline ms | Updated ms | Reduction | Wins |
| --- | --- | ---: | ---: | ---: | ---: |
| B | Exact | 69.68 | 67.04 | 3.79% | 10/10 |
| B | Fast | 60.62 | 57.67 | 4.87% | 12/12 |
| A | Exact | 133.95 | 129.76 | 3.13% | 8/8 |

## Method and correctness

A local timing build compiled both versions of the OpenCL programs and
bound each to the same captured graph in one GPU context. The old stem
received its two original zero padding arguments. It alternated ABBA and
BAAB groups over four deterministic inputs from `speed_test.frames`. Each
version saw each input equally often. Frames used `GPUImagePipeline` and
`LocalSubmits`, with the input upload outside the timer. Each size warmed
up for at least ten frames and 0.75 s (2 s at 1080p and scale 1.0).
The normal DLL contains only the updated kernels.

To repeat a standalone throughput check, build each revision with
`packaging\windows\build_win.bat`, set `XMX_OPENCL=1`, and run
`python src/cli/speed_test.py --path gpu --preset B` sequentially.
Use `XMX_CL_PROFILE=25` for a separate breakdown of the warm-up at 1080p.
Clock and residency differences can outweigh this change across processes.

The baseline and updated DLLs produced identical hashes of both the FP32
head and the composed BGRA output on 60 synthetic frames. Each preset (A,
B) ran in each mode (Exact, Fast) against its own baseline. Three frames
per case exercised a fresh history, a shifted image and a new input at
1080p (1.0, 0.8), 720p (1.0, 0.4) and 837×481 (0.95).
Four distinct saved Tekken inputs at 1080p also matched at scales 1.0
and 0.8 in B Exact, for eight additional head and image comparisons.
The GPU test in `tests/engine/test_opencl_xe2.py` checks the 16-column
head with and without fusion against the compact Vulkan output.
