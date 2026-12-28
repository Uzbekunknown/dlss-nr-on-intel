# OpenCL C64, C128 and GEMM on Arc 140V (2026-12-27)

The baseline is `8c896d6`, including the earlier [C32 changes](windows-opencl-c32-20261226.md).
These measurements cover the additional changes only. The GPU was an Intel Arc 140V
on Windows with Win32 external memory. The output was 1920×1080 in every run.

## Changes

- The FFN and mix kernel now uses one subgroup per branch. C64 processes
  eight rows in a workgroup. C128 shares each pair of weight tiles across
  two eight-row strips. Local memory use falls from 8 to 1 KiB for C64
  and from 16 to 4 KiB for C128. The original order of products and the
  FP32 accumulators are preserved.
- In the wide window blocks, the subgroup stores V and K in local memory
  before computing Q. This shortens the time Q stays in registers.
- The 64×32 E4M3 and ViT QKV kernels load 16 input rows for each pair
  of DPAS fragments. The plain 64×32 GEMM prefetches just the weights.
  Removing activation prefetch from the 32×32 kernel also looked promising
  in isolation but cost time on the full 1080p graph, so it stays enabled.
- For long reductions, split-K groups can share the input across two
  column tiles. The split boundaries are unchanged. At the 128-tile
  threshold, the 256×1024×4096 projection now uses a 32×32 tile.

## Frame times

The table gives median NR frame times in milliseconds without event profiling.
The reduction compares the two medians. A win means two updated frames took
less time in total than the two baseline frames within the same group.
Timings exclude the input upload, game rendering, proxy work and presentation.

| Preset | Mode | Scale | Field | Baseline ms | Updated ms | Reduction | Wins |
| --- | --- | ---: | --- | ---: | ---: | ---: | ---: |
| B | Exact | 0.4 | 768×448 | 13.336 | 12.858 | 3.58% | 21/24 |
| B | Exact | 0.55 | 1088×640 | 23.674 | 22.941 | 3.10% | 24/24 |
| B | Exact | 0.8 | 1536×896 | 44.084 | 42.105 | 4.49% | 24/24 |
| B | Exact | 1.0 | 1920×1152 | 69.345 | 67.498 | 2.66% | 23/24 |
| B | Fast | 0.4 | 768×448 | 11.642 | 11.327 | 2.71% | 16/20 |
| B | Fast | 0.55 | 1088×640 | 20.860 | 20.012 | 4.07% | 19/20 |
| B | Fast | 0.8 | 1536×896 | 37.883 | 36.005 | 4.96% | 20/20 |
| B | Fast | 1.0 | 1920×1152 | 60.876 | 58.460 | 3.97% | 19/20 |
| A | Exact | 0.4 | 768×448 | 23.989 | 23.161 | 3.45% | 10/10 |
| A | Exact | 0.55 | 1088×640 | 43.242 | 41.269 | 4.56% | 10/10 |
| A | Exact | 0.8 | 1536×896 | 80.350 | 76.990 | 4.18% | 16/16 |
| A | Exact | 1.0 | 1920×1152 | 134.258 | 128.449 | 4.33% | 10/10 |

GPU clock medians were 1950 MHz on both sides except for B Fast at 0.4
(1850 MHz baseline, 1700 MHz updated). Treat this small difference cautiously.
A separate B Exact profiling run at 1.0 measured the combined C64 FFN and
window work at 7.16 → 6.54 ms and C128 at 6.04 → 4.89 ms. The 64×32
E4M3 GEMMs took 4.68 → 4.40 ms and the 64×32 ViT QKV passes 2.28 → 2.11 ms.

The A Exact 0.8 row is a dedicated repeat. The original sweep gave
97.222 → 80.742 ms (16.95%, 10/10). That slow baseline did not recur.
A further run with event profiling gave 81.169 → 77.980 ms (3.93%, 10/10).
Use about 4% for this case. The cause of the original outlier is unknown.

## Method

A local timing DLL loaded both kernel sets in the same context. The captured
graph bound identical weights and buffers to both versions. Each version used
its own FFN group size, GEMM tile choice and split-K layout. The groups
alternated between ABBA and BAAB over the same four deterministic inputs from
`speed_test.frames`. Each version saw each input equally often. The timer
covered `GPUImagePipeline.process_device` and local submission. Each size
warmed up for at least ten frames and 0.75 s, or 2 s at scale 1.0.
The production DLL contains only the updated code.

For a standalone comparison, build the two revisions separately, set
`XMX_OPENCL=1` or `XMX_OPENCL=fast`, and use the GPU path in
`src/cli/speed_test.py` with `SIZES = ((1920, 1080),)` and
`SCALES = (0.4, 0.55, 0.8, 1.0)`. Run a single GPU process at a time.
Record GPU clock and repeat in reverse order to check for drift.

## Output checks

Compared SHA-256 hashes of the FP32 head and the composed BGRA image
between the two production DLLs. Each preset and mode was compared with
its own baseline. All 76 pairs matched for both outputs.

- 60 synthetic frames across A and B, Exact and Fast. Three frames per
  case used a fresh history, a shifted input and another frame at each
  requested scale in 1080p, plus 837×481 at 0.95.
- 16 saved-game input evaluations using four distinct Tekken frames
  at all four requested scales, B Exact.

The OpenCL test also checks Vulkan parity at the fields corresponding
to 0.4 and 0.55. Live game frame rates and other GPUs were not measured.
