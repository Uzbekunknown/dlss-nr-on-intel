# Mesa 26.3's Jay backend and float16 subnormals

## What changed

On 2026-12-19 the Linux machine (Arc 140V, Xe2) took a system update of 476 packages. The ones
that touch this project: Mesa and `vulkan-intel` 26.2.7 → 26.3.2, glslang and SPIRV-Tools
1.4.363 → 1.4.370, Intel's OpenCL stack (IGC 2.42.6 → 2.43.9, compute-runtime 26.40 → 26.44),
`linux-firmware` 20261019 → 20261124, and kernel 7.2.15 → 7.3.9. The runs below are on 7.2.15
with GuC 70.72.1, before the reboot. Booted on 7.3.9 with GuC 70.83.0, `make test` at `7b8f766`
failed the same eleven Vulkan kernel checks (73 of 84, `test_denorm` flushing 2^-20 in all three
GEMMs) and passed all 84 with `anv_disable_jay=true`: neither the kernel nor the GuC plays a part.
The first `make test` after the update, at `86f5b96`, failed 12 of its 62 local checks (the 22
cpu checks had passed on GitHub):

- eleven Vulkan kernel checks: `test_denorm`, `test_window_block`, `test_gemm_residual`,
  `test_window_residual`, `test_window_attention`, `test_gemm_qkv`, `test_glue`, `test_ffn_fused`,
  `test_staged_partial`, `test_staged32`, `test_epilogue`;
- the live async+OpenCL check of `test_opencl_xe2`, which has a cause of its own (the last
  section).

## The driver, not the code

The 26.2.7 driver was still in pacman's cache. Unpacked beside the tree, not installed, with an
ICD file that names its library by absolute path:

```
tar --zstd -xf /var/cache/pacman/pkg/vulkan-intel-1:26.2.7-1-x86_64.pkg.tar.zst -C old
# old/intel_icd.json: "library_path": "<absolute path>/old/usr/lib/libvulkan_intel.so"
VK_DRIVER_FILES=old/intel_icd.json python3 tests/engine/test_denorm.py
```

On the same commit and the same SPIR-V (glslang 1.4.370's), all eleven pass on 26.2.7 and fail
on 26.3.2, every run. `vulkaninfo` names the two `Mesa 26.2.7-arch1.1` and `Mesa 26.3.2-arch1.1`.

## What 26.3.2 does

Mesa 26.3 compiles compute shaders on Xe2 with a new backend, Jay: `INTEL_DEBUG=cs` prints
`Jay SIMD32 shader` where 26.2.7 printed brw's `Native code for unnamed compute shader`. Both
versions report `shaderDenormPreserveFloat16 = true` and `denormBehaviorIndependence = ALL`, so
libxmx declares `DenormPreserve 16` on every module (`phase71`). How the 12 shaders of
`test_denorm`'s process set `cr0` bit 10 (FP16_DENORM_PRESERVE, `0x400`), with the Mesa shader
cache disabled so that each one is compiled:

| | brw (26.2.7) | Jay (26.3.2) |
| --- | --- | --- |
| `DenormPreserve 16` declared (libxmx's default) | 12 of 12 set it: `and cr0, 0xfffffbff`, then `or cr0, 0x400` | 8 of 12 toggle it: `xor cr0, 0x400`; 4 have no write, two of them with DPAS |
| nothing declared (`XMX_DENORM16=driver`) | no write (`phase71`) | no write |

The four keep the default mode, which flushes. Starting from that default, a toggle sets the bit,
so the eight should keep subnormals; that part is inferred, not measured kernel by kernel. Under
Jay, then, the declared mode reaches some kernels and not others. `test_denorm`'s operand of
2^-20 times the identity comes out 0 in all three of its GEMMs (16x32x16 tiled, 64x64x64
staged, 72x32x32 with a partial block), so they are among the four. The other ten checks
compare one kernel against another (fused against unfused, staged against tiled, a 32-row block
against a 64-row one) and part where one keeps a subnormal and the other flushes it. They all pass under brw without the declaration, with every
kernel flushing, and under Jay without it, with no kernel written to. They fail only under Jay
with it. What the failing run printed:

| check | differs |
| --- | --- |
| `test_window_block` | 64 of 2048 values, first -1.070987 against -1.070971 |
| `test_gemm_residual` | 146 of 8256 bytes |
| `test_window_residual` | 15 of 31 680 bytes |
| `test_window_attention` | 1536 of 8320 bytes |
| `test_gemm_qkv` | Q at 27 of 12 352 |
| `test_ffn_fused` | 134 bytes |
| `test_staged_partial` | 107 bytes against the tiled kernel |
| `test_staged32` | 39 825 bytes against the 64-row block, at 64x1024x4096 |

## The switch

`anv_disable_jay=true` (a driconf option, which Mesa also reads from the environment) or
`INTEL_DEBUG=no-jay` puts brw back on 26.3.2. `test_denorm` then keeps 2^-20 in all three GEMMs,
and all eleven checks pass. With `anv_disable_jay=true` the whole of `make test` passes on
26.3.2: 84 of 84 checks, the cpu ones run here. Without it, 73 of 84 pass, and the eleven fail.

## What it does to a frame

- `frame_replay.py` at 320x320, on its own synthetic input, gives the same heads on 26.2.7 and on
  26.3.2: `3ce733ae3460ac5a…`, and `a6038af30aac41c9…` with the changed input. No float16
  subnormal reached a GEMM there.
- `test_daemon_c` (CPU, GPU and C byte for byte, 18 frames), `test_net_c`, `test_resident`,
  `test_image_c` and `test_image_pipeline --full-model` pass on 26.3.2. They compare paths on one
  driver.
- `test_opencl_xe2`'s head parity between OpenCL, which IGC compiles and not Mesa, and Vulkan
  held at `max_err=0` on 26.3.2, on its frames.
- 56 real frames, from two local `--dump` captures: Dead or Alive 5 Last Round, 19 frames at
  1920x1080, and Mortal Kombat 1, 37 frames, ten at 1920x1200 and then 27 at 1600x900. Each
  capture was replayed in order through a fresh Python daemon, Preset A (its default with no
  `NR_PRESET`) at render scale 1.0 (DOA5's field is 1920x1152), by `tools/bench/restill.py`, each
  driver with a shader cache of its own. Every answer is the same bytes on 26.2.7, on 26.3.2 with
  Jay and on 26.3.2 with brw. On these frames, then, Jay's mix of kept and flushed subnormals
  moves no output byte; the eleven checks catch it on the subnormals they put there on purpose.

## Speed

`speed_test.py --preset B --path gpu` (5 frames to warm up and 15 timed, per case) on 26.3.2 and
kernel 7.3.9, Jay and brw in the order Jay, brw, brw, Jay, each with a shader cache of its own,
power profile `performance`. The network's time in ms, the mean of each compiler's two runs,
which agree within 1.5 %:

| case | brw | Jay | Jay against brw | OpenCL, under either |
| --- | --- | --- | --- | --- |
| 1280x720 at 0.4 | 13.9 | 12.0 | −13.7 % | 5.7 |
| 1920x1080 at 0.4 | 26.3 | 22.9 | −13.1 % | 9.6 |
| 1280x720 at 1.0 | 72.2 | 63.0 | −12.7 % | 28.1 |
| 1920x1080 at 1.0 | 147.9 | 130.1 | −12.0 % | 60.0 |

OpenCL's network, which IGC compiles, takes the same time under both. Against the run of 12-12
on 26.2.7, another day on another kernel and so a coarser comparison, brw on 26.3.2 is 2-5 %
slower and Jay 9-10 % faster.

In a game: with DOOM on its still main menu (960x540, render scale 0.3, a 320x192 field, host
frames, the Vulkan backend), the C daemon was swapped on the same socket for a minute each. The
network took 7.09, 8.04 and 7.16 ms on average under Jay, brw and Jay again, over 3600 frames
each (the daemon logs it in whole milliseconds).

`anv_disable_jay=true` from libxmx would cost these 12-14 % and change none of the real frames
above.

## In games

After the update, with the laptop's lid closed, the games ran on a 1920x1200 virtual output made
by KWin, from Steam with the owner's launch options, Preset B at render scale 0.3. The game's
frame rate is counted from that output's PipeWire stream: a frame that differs from the one
before it.

- Dead or Alive 5 Last Round (32-bit DXVK, 1280x720, GPU transport, OpenCL, async): a training
  fight with combos and the camera moving, in four phases of 30 s with NR on, off, on and off:
  59.2, 58.5, 58.9 and 59.4 FPS. NR answered about 60 times a second, at medians of 11 ms `in`,
  5 ms network and 4.6 ms prep; prep was 0.95 ms on the still main menu. The layer counted
  25 516 requests in the session and none undelivered.
- DOOM (Vulkan 1.0, so host frames, 960x540, the Vulkan backend under Jay, sync): walking,
  turning and shooting in the first mission, in the same four phases: 59.9, 60.0, 60.0 and
  60.0 FPS. 4166 NR frames at medians of 10 ms `in` and 8 ms network; 57 of them had a cut
  above 0.05, from fast turns.
- Cyberpunk 2077 (VKD3D-Proton, 1920x1080, GPU transport, OpenCL, async): in the world but
  standing still, 4308 frames at a network time of 59 ms and about 12 answers a second, as on
  12-13 (73 ms, about 11). Steam then refused to start it again, its family-library copy being
  in use elsewhere; it was played the next day.

On 12-20, with the lid open, Cyberpunk 2077 was played at Preset B and render scale 0.4 (a
768x448 field), power profile `performance`. Its frame rate was counted from a PipeWire stream of
the laptop's own 60 Hz panel, so NR off reads 60 at most. NR was switched on and off in phases of
45 to 60 s inside one run: first with the owner's launch options (async), then in a second run
with `--sync` in place of `--async`. Driving meant pushing the car back and forth with the camera
orbiting it; on foot, walking with the view turning. Medians per phase, ranges across phases:

| mode | play | phases on / off | FPS, NR on | FPS, NR off | answers a second | `in` | network | prep |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| async | driving | 4 / 4 | 47.0–49.9 | 59.4–59.8 | 8.6–9.3 | 99–106 ms | 78–84 ms | 13–14 ms |
| sync | driving, then on foot | 3 / 3 | 34.8–35.7 | 59.7–60.0 | 34.8–35.6 | 27–28 ms | 10 ms | 15.5–16.2 ms |

Under async the game kept about 48 FPS (frames of one or two refreshes, no gap above 40 ms but
one of 151 ms), and NR's answer was about 100 ms old when it arrived, 9 times a second: the
network took eight times as long as under sync, sharing the GPU with a game whose frame rate is
not capped. Under sync each frame waited for its own answer, at a steady two refreshes a frame
(one gap of 164 ms) and about 35 FPS. On 12-13, before the update, sync at render scale 0.4 gave
30.3 FPS and a 12 ms network, then counted from the daemon's frames. No frame was refused or fell
back in either run. Phases in which V died (the car, driven into the barriers, caught fire, twice)
or in which the input left the game were dropped.

## Vulkan and OpenCL on real frames

The replay above (Preset A, render scale 1.0) under `XMX_OPENCL=1` gives the same bytes on the
OpenCL driver from before the update (compute-runtime 26.40, IGC 2.42.6, unpacked beside the
tree) as on the new one, under Jay as under brw. It does not give Vulkan's bytes:

| capture | identical to Vulkan | the others: mean PSNR | worst | largest difference | NR's own change |
| --- | --- | --- | --- | --- | --- |
| DOA5 LR | 12 of 19 | 61.1 dB | 49.3 dB | 17 of 255 | 26.2 dB, worst 25.3 |
| MK1 | 18 of 37 | 65.7 dB | 48.1 dB | 25 of 255 | 33.9 dB, worst 23.0 |

26.2.7 and the old OpenCL driver part the same way, so this predates the update. A frame's
history is the answer before it, so one difference can carry into the frames after it: the
count is not of independent events. The checks behind "bit-exact" in `STATE.md`
(`test_opencl_xe2`, `test_net_c`, `test_image_c`, `test_daemon_c`) hold, and the OpenCL note's
replay of this DOA5 capture at render scale 0.4 found 12 of 12 frames identical at 1280x720 and
11 of 12 at 1920x1080 under Preset B, and 12 of 12 at 1280x720 under A. With A at 1.0 about half
of them differ.

## The cold cache

`test_opencl_xe2`'s `live async+OpenCL launches, harvests, and applies` failed in that run with
`launches=1 harvests=0`, and passed in three reruns. It fails every time with
`MESA_SHADER_CACHE_DISABLE=true`, on 26.2.7 as on 26.3.2 (2 of 2 runs each). The daemon builds
its pipelines on its first frame, and with an empty cache that takes longer than the check's
twenty async rounds. After the update the cache held nothing for the new driver, since Mesa keys
it on the driver's build. The OpenCL binary cache in `/tmp` was not the cause: a run with it
moved aside passed. `test_gpu_async.py` passed in the same run, on the same empty cache, because
it runs three sync rounds against its daemon first, and in sync mode the layer waits for each
answer. The OpenCL check now does the same:
3 of 3 runs pass with the cache disabled, 2 of 2 with it warm, 2 of 2 on 26.2.7 with it disabled.
Each run launches 7-8 frames and harvests 6-7, where it launched 2 and harvested 1 before.

## Open

- A report to Mesa: Jay applies a declared `DenormPreserve 16` to some compute shaders only.
- The eleven checks fail on 26.3.2 as installed, so `make test` reads 73 of 84 here until Mesa
  or the checks change.
- Why OpenCL and Vulkan part on real frames at render scale 1.0.
- Cyberpunk 2077 under async with the game's frame rate capped: whether NR then gets more of the
  GPU and answers sooner.
