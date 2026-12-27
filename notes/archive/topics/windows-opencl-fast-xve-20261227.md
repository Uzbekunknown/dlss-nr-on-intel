# OpenCL Fast mode: the picture it drew, and sixteen-row kernels, on Arc 140V (2026-12-27)

The baseline is `69b2131`, with the [INT8 and 8-bit attention](windows-opencl-fast-xe2-20261227.md)
changes. Everything here is `XMX_OPENCL=fast`; Exact mode's kernels are the same code after the
preprocessor. Intel Arc 140V, Windows, driver 32.0.101.9261, Win32 external memory, 1920×1080 output.

Two results: Fast mode drew another picture than Exact on many game frames, in 0.0.9 too, and now
follows it; and it takes 14–25 % (B) and 14–29 % (A) less time per NR frame.

## The picture

`-DNO_E4M3` left out the rounding to E4M3 between the layers. The network was trained with it, and
without it some frames come out in another style: on one Hogwarts Legacy frame a hood kept the game's
bright blue where Exact draws it almost black, and Spider-Man's rooftops turned browner. The figures in
the INT8 note compare with the Fast mode before it, which had the same fault, so they could not show it.

The share of NR's effect drawn differently is mean |Fast − Exact| over mean |Exact − input|, in 8-bit
RGB. First 13 single frames of Tekken, Hogwarts Legacy and Spider-Man, then 12 Hogwarts frames in a
row with their history (mean PSNR against Exact in brackets):

| Preset | Scale | `69b2131`, single | in a row | now, single | in a row |
| --- | ---: | ---: | ---: | ---: | ---: |
| B | 0.4 | 91.7 % (33.6 dB) | 106.7 % (31.8 dB) | 21.0 % (45.5 dB) | 13.7 % (48.6 dB) |
| B | 1.0 | 60.6 % (34.9 dB) | 58.3 % (36.7 dB) | 10.6 % (48.1 dB) | 10.1 % (50.6 dB) |
| A | 0.4 | 50.8 % (35.3 dB) | 50.2 % (34.2 dB) | 15.4 % (43.7 dB) | 11.6 % (46.4 dB) |
| A | 1.0 | 41.9 % (35.6 dB) | 66.4 % (33.2 dB) | 10.5 % (45.9 dB) | 9.9 % (48.4 dB) |

INT8 adds almost nothing to this error: `ad65384` gave B the same figures as `69b2131`, and so does the
library of the published 0.0.9, run on these frames, for B and A (42.1–107.2 %; its Exact frames are
today's bytes). By game, 0.0.9's share over both networks and scales is 16–63 % on the Tekken frames,
44–110 % on Hogwarts and 52–144 % on Spider-Man: Tekken, where quality had been judged until now, hides
it. On the other two the change NR makes to a pixel correlated with Exact's at 0.45–0.68, and does at
0.98–0.99 now.

What is left is the network's own sensitivity. Exact moves this far from itself on the same single
frames when a tenth of the input values change by one level (range over the 13 frames in brackets):

| Preset | Scale | Fast from Exact | Exact from itself |
| --- | ---: | ---: | ---: |
| B | 0.4 | 21.0 % (15.0–44.4) | 24.0 % (14.5–52.0) |
| B | 1.0 | 10.6 % | 9.8 % |
| A | 0.4 | 15.4 % (10.9–20.0) | 14.1 % (9.2–19.2) |

The worst single frame is 38.4 dB from Exact (B at 0.4), 39.3 for A.

Fast mode still leaves unrounded what stays inside a layer: the gate's output, Q, K and the attention
weights. `test_opencl_xe2.py` now holds the head of a soft picture to Exact's (correlation above 0.95,
two sizes, new and older kernels); on `69b2131` red, green and blue gave 0.50, 0.72 and −0.18 there.

## What limited the kernels

Measured on this GPU, per vector engine (XVE) and Xe core:

- An 8×8 DPAS takes 16 clocks, with halves, floats or INT8 alike.
- L1 and SLM give about 192–240 bytes a clock to a core of eight XVEs, so a 512-byte weight tile costs
  each about 21 clocks. A kernel that loads one tile per DPAS waits for loads.
- Streaming reads from memory reach 105–113 GB/s.

## Changes

`src/engine/opencl/xe2_fast_xve.cl` is a program of its own (about 2 s to compile, no spills). It runs by
default on Windows alone; Linux, where it has not been timed, takes `XMX_CL_FAST_XVE=1`. With `=0`, or
where a driver refuses it (the host says so), the older Fast kernels run. The rounding is in both.

- **Sixteen rows a subgroup** in the C = 32 to 256 window and feed-forward kernels, two pixel rows of a
  window, so each weight tile serves two DPAS.
- **Sums in half precision** (`__builtin_IB_sub_group16_fdpas_hf_hf_hf_hf_8_8`, `_8_4`): half the
  registers, so every kernel stays in the 128-GRF mode with eight threads. V is divided by 8 in the
  weights so an attention sum fits a half.
- **32 lanes an instruction** between the DPAS through inline vISA. The gate is three instructions,
  `x + |x| (1 − e²)` with `e = sat(1 − |x| / 4)`, its factor 0.89453125 moved into W2. The E4M3 rounding
  is seven per 32 values and equals `publish_half8` on every finite half.
- **Stores of a whole cache line** (`__builtin_IB_subgroup_block_write_flat_u16_m8k32v1`). Two
  sixteen-column halves cost up to 40 % of some kernels.
- **Transitions fused into their neighbours:** projection and 2× upsampling with the feed-forward pass
  after them, the C = 32 down projection with the window before it, and C = 256's feed-forward and
  window passes.
- **A prefetch of the next step's weights** in the INT8 `gemm_i8_b16x64_blk`.

Two faults came up on the way. The C engine, which the daemon runs, reuses a dead buffer for the next
result; with the pass between them gone, the fused C = 32 up kernel read and wrote one buffer and the
head fell apart. The Python pipeline allocates differently and hid it, so graph passes have to be
tested through `test_net_c`. The result now goes to a buffer of its own (67 MB at scale 1.0, 11 MB at
0.4) and its readers are pointed there. And scratch that had to grow was freed while recorded nodes or
other captured graphs could still use it, in Exact mode too. A graph now holds a reference to the
scratch it uses. A sweep of the render scale from 0.30 to 1.00 and back, twice, leaves GPU memory
where it was after the first.

## Frame times

Median NR frame and network times in milliseconds without event profiling, both versions in one
OpenCL context, alternating ABBA and BAAB groups (20 a scale for B, 12 for A). Timings exclude the
input upload, game rendering, proxy work and presentation.

| Preset | Scale | Frame, `69b2131` → now | Change | Network | Change | Groups won |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| B | 0.40 | 9.060 → 7.789 | −14.0 % | 7.297 → 6.008 | −17.7 % | 20/20 |
| B | 0.55 | 15.958 → 13.289 | −16.7 % | 13.575 → 10.821 | −20.3 % | 20/20 |
| B | 0.80 | 28.685 → 22.461 | −21.7 % | 25.077 → 18.812 | −25.0 % | 20/20 |
| B | 1.00 | 43.892 → 33.074 | −24.7 % | 39.819 → 29.013 | −27.1 % | 20/20 |
| A | 0.40 | 16.055 → 13.734 | −14.5 % | 14.168 → 11.846 | −16.4 % | 12/12 |
| A | 0.55 | 27.925 → 21.675 | −22.4 % | 25.415 → 19.210 | −24.4 % | 12/12 |
| A | 0.80 | 51.271 → 38.659 | −24.6 % | 47.625 → 34.935 | −26.6 % | 12/12 |
| A | 1.00 | 79.901 → 57.128 | −28.5 % | 75.825 → 53.023 | −30.1 % | 12/12 |

GPU clock medians were 1950 MHz on both sides, except A at 0.4: 1950 MHz for the baseline and 1700
for the new version, so that row understates it.

The project's own speed test (`speed_test.py --path gpu`, B, medians of two runs for OpenCL and three
for Vulkan) gives NR's time for a frame in milliseconds:

| Output | Scale | Vulkan | Exact | Fast |
| --- | ---: | ---: | ---: | ---: |
| 1280×720 | 0.4 | 11.0 | 7.3 | 5.3 |
| 1920×1080 | 0.4 | 20.8 | 12.1 | 7.8 |
| 1280×720 | 1.0 | 52.8 | 30.1 | 17.4 |
| 1920×1080 | 1.0 | 105.6 | 63.7 | 32.7 |

With the older kernels (`XMX_CL_FAST_XVE=0`), Linux's default, Fast takes 9.8 ms at 1080p and scale 0.4
and 47.6 at 1.0. The rounding costs them about 8 % (9.1 and 43.9 ms in the table above, without it).

## Checks

- Exact mode's frames have the SHA-256 of `ad65384`'s in 15 of 15 cases for B and for A.
- `test_opencl_xe2.py`, and `test_net_c.py`, `test_image_c.py` and `test_daemon_c.py` with
  `XMX_OPENCL=1` and `=fast`: pass. In Fast mode too the C and Python daemons answer with the same bytes.
- `test_gpu_async.py` in Fast mode, with Khronos and synchronization validation: 0 errors.
- Ten geometries in one process, scales up, down and back, for B, A, B without external memory and B
  with the older kernels: every frame finite, the same bytes on return.
- Pictures no game draws (flat black, white and primary colours, checkerboards of 1 to 64 pixels, binary
  noise, one white dot), B and A at 0.4: every head finite, no half overflows, and Fast stays near Exact.
- The CPU suite (29) and the GPU suite (45) pass. MSVC gives no warnings, nor does gcc on the backend's file.

Not measured: a game, Linux (its driver may refuse the inline vISA or the store builtins), a desktop Arc
B-series card, Xe3.

## Measured and dropped

- One token per lane instead of one channel: the scattered writes cost more than it saved.
- Sixteen rows with float sums: 20 % off the stem kernel, against 39 % with half sums.
- Eight rows with everything else: 18 % off.
- Prefetching the next kernel's weights: 10–54 % slower. The same prefetch in the other INT8 kernels:
  nothing, or slower.
- An early `clFlush`: nothing.
- One-byte images between the kernels: 4–11 % at best, and the C = 64 window pass slower.

## What is left

- The passes around the network take about 1.75 ms of 7.8 at scale 0.4: the first submission 0.33, the
  picture's preparation 0.32 (1.85 at 1.0), the composition 0.77, the Vulkan–OpenCL hand-offs 0.35.
- `global_attention_8b`: 1.28 ms at scale 1.0.
- The bottleneck's weights, 96 MiB a frame, bound it by memory at small scales: 1.26 ms at 0.4.
- Sixteen rows and whole-line stores in Exact mode, which needs its order of sums kept.
