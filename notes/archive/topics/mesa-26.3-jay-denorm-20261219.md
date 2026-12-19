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
- Not measured: a real frame. Where subnormals do reach the GEMMs, Jay's mix of kept and flushed
  takes the picture away from Windows'. When every GEMM flushed, the two were 47-49 dB apart
  (`phase71`).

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
- Whether libxmx should set `anv_disable_jay=true` for its own process, as it already sets
  `force_guc_low_latency` without overriding the user's value. What Jay does to the graph's time
  against brw is not measured.
- A real frame under Jay and under brw.
