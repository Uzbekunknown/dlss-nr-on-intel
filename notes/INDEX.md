# Index of the notes

Ninety-four files, sixty-five phases. This is what each one settles, so a reader arriving
cold can go straight to the answer instead of the archaeology.

**Read `STATE.md` (repo root) first** — it carries the current state, the standing conclusions and
the traps, and **`docs/ARCHITECTURE.md`** for the recovered network as a specification
rather than as archaeology. This index is for going deeper on one question.

Historical files are organized under:
- `notes/reference/` — static PTX/PE/tensor/coopmat tables and reproduction guides (`ptx-*`, `reference/tensor-table.txt`, `reference/rdata-strings.txt`, `reference/reproduce.md`, `reference/reviewing.md`)
- `notes/archive/phases/` — `phase0-*.md` through `phase76-*.md`
- `notes/archive/improve/` — `improve-*.md`
- `notes/archive/topics/` — dated deep dives (`gpu-*`, `archive/topics/hw-coopmat.md`, `archive/topics/opendlss-reference.md`, `archive/topics/players-20261103.md`, `windows-*`, `archive/topics/minimum-requirements.md`)
- `notes/archive/handoff/` — historical `HANDOFF-*.md` and `CLAUDE-*.md` snapshots
- `notes/measurements/` — structured benchmark data (`measurements/players.json`)

Notes are the record of what was *measured*, including measurements that turned out
wrong. Where a note is superseded it says so at the top and is kept anyway: several of
this project's worst hours went into re-deriving something a withdrawn note already
disproved.

## Start here

| note | what it settles |
| --- | --- |
| [DirectX 12: the game's descriptor tables after a cut behind the upscaler](archive/topics/dx12-tables-after-upscaler-20261231.md) | #66, Shadow of the Tomb Raider on a B580: why `mode=after` could close a game that `mode=before` ran. A cut after XeSS left out every descriptor table set before XeSS bound its own heap; a stand-in game with Intel's XeSS drew black for three of four ways to go on after it, and right now. And the session that failed with "previous must be a live buffer": motion known nowhere at a render scale below 1.0. |
| [Windows DX12 latency reduction](archive/topics/windows-dx12-latency-20261230.md) | Branch `perf/dx12-latency` over `perf/xe2-research-0011` (`a2f8776`): FSR 3.1 / `NR + FSR` typed FP16 UAV `shrink_texture`, skipped duplicate 1:1 daemon `inner_decode`/`history_resize`, speculative OpenCL `pre[h_spec]`, decoupled non-blocking `shrink-async` (`async=0|1|N`, `HARVEST_ASYNC`/`TRACK_ASYNC`/`SPREAD_ASYNC[_TEXTURE]`, OptiScaler live toggle), OpenCL `CL_QUEUE_PRIORITY_KHR`, and bounded `async_max_lag=3` yield solving Windows WDDM starvation. Hogwarts 200-frame replay: Sync `14.95 -> 14.31 ms` (20/20 SHA-256 exact), Async `lag=3` `4.32 ms` (98 NR frames, 47.51 dB med / 46.08 dB min). Live Cyberpunk 2077 (`1080p`, B@0.4, OpenCL Fast, XeFG on): Sync `NR + XeSS` `30.79 -> 34.56 FPS` (`+12.2%`), `NR + FSR` `20.96 -> 26.37 FPS` (`+25.8%`); Async `lag=3` `high` **`NR + XeSS` `50.44 FPS` (`+63.8%`, `mean 39.64 ms`, `net 16.0 ms`)**, **`NR + FSR` `49.73 FPS` (`+137.3%`, `mean 40.19 ms`, `net 15.0 ms`)**, 0 errors/declined. |
| [Windows OpenCL Xe2, Vulkan image, and DX12 research](archive/topics/windows-xe2-research-20261229.md) | Arc 140V on branch `perf/xe2-research-0011` over `release/0.0.10` (`152ab96`): 16 code commits combining Exact 32-lane vISA (`publish_half8`, `gate_half8`, `window_weight_h8`, `vit_weight_h8`, `k_mul_h8`/`k_bcast`), Exact fused SLM blocks (`ffn_split_c512`, `ffn_mix_c256`, `window_block_c256`, `mega_ffn_window_c32_down`), Fast fused `xve_mega_c{64,128,256}` (+ `_pool`/`up_mega` via `xve_alt_buf[3]` ping-pong, 0 unfused pairs) + `xve_global_attention_8b` + `m8k32v1` stores, and Vulkan 2D SLM `image_preprocess` + `SAVE_PREV_RAW`. B Exact `1080p@1.0`: `66.5 -> 47.5 ms` (`-28.6%`), A Exact `1080p@0.4`: `22.4 -> 17.6 ms` (`-21.4%`), B Fast `1080p@1.0`: `35.3 -> 30.7 ms` (`-13.0%`), A Fast `1080p@1.0`: `59.9 -> 55.2 ms` (`-7.8%`). Exact remains 100.000% SHA-256 bit-identical (`12/12`), all unit/DX12/daemon tests pass, and live Cyberpunk 2077 `-benchmark` completed cleanly (3,800 daemon frames, 0 errors/rejected). Documents all 16 reverted experiments (including IGC empty-asm miscompile) and MIT attribution. |
| [Windows OpenCL Fast mode's picture and sixteen-row kernels](archive/topics/windows-opencl-fast-xve-20261227.md) | Arc 140V at 1080p (`XMX_OPENCL=fast` over `69b2131`). Fast mode left out the E4M3 rounding between the layers, in 0.0.9 too, and drew 42–107 % of NR's effect differently from Exact on frames of three games; with it 10–21 %, which is as far as Exact moves from itself when a tenth of the input changes by one level. Half-precision kernels of sixteen rows with inline vISA for C=32–256 take 14–25 % (B) and 14–29 % (A) off the NR frame: 7.8 ms at B@0.4 and 32.7 at B@1.0, against 12.1 and 63.7 for Exact. |
| [Windows OpenCL Fast-mode INT8 and 8-bit attention](archive/topics/windows-opencl-fast-xe2-20261227.md) | Arc 140V at 1080p, scales 0.4, 0.55, 0.8 and 1.0 (`XMX_OPENCL=fast` over `ad65384`). Blocked-B W8A8 INT8 DPAS, fused C=256/512/1024 FFNs, 8-bit QKV/attention, and C32/64/128 Fast math cut NR frame time by 13.45–20.27% (B) and 19.57–24.51% (A) — 16.33–21.94% (B) and 21.30–25.56% (A) network time — at 56.55–59.14 dB (B) / 52.88–57.65 dB (A) from the Fast mode before it on Tekken (not from Exact: see the row above), while keeping Exact mode (`XMX_OPENCL=1`) 100% SHA-256 bit-exact. |
| [Windows OpenCL C64, C128 and GEMM](archive/topics/windows-opencl-wide-gemm-20261227.md) | Arc 140V at 1080p, scales 0.4, 0.55, 0.8 and 1.0. B Exact took 2.66–4.49% less time per NR frame compared with the C32 revision. |
| [Windows OpenCL C32 at high render scales](archive/topics/windows-opencl-c32-20261226.md) | Arc 140V, 1080p B at scale 1.0, Exact. C32 kernels took 9.83% less GPU time and NR frame time fell from 71.55 to 68.72 ms in a separate unprofiled run. |
| [Mesa 26.3's Jay and float16 subnormals](archive/topics/mesa-26.3-jay-denorm-20261219.md) | the update from Mesa 26.2.7 to 26.3.2 on the Arc 140V fails eleven Vulkan kernel checks. Its new Jay backend applies the declared `DenormPreserve 16` to 8 of 12 compute shaders (`xor cr0, 0x400`, where brw set the bit in all 12), so some kernels keep float16 subnormals and others, the GEMMs among them, flush. 26.2.7 from pacman's cache through `VK_DRIVER_FILES`, or `anv_disable_jay=true` / `INTEL_DEBUG=no-jay`, passes all eleven. Synthetic full-graph heads and 56 real game frames (Preset A, render scale 1.0) are the same bytes under Jay, brw and 26.2.7, Jay runs the Vulkan graph 12–14 % faster than brw, and DOA5 LR and DOOM held ~60 FPS in gameplay with NR on and off. Cyberpunk 2077 played at B@0.4 (OpenCL): async 47–50 FPS with NR on and its answers ~100 ms old, sync 35–36 FPS with every frame answered in 27 ms. On the same frames OpenCL and Vulkan part (30 of 56 identical, the rest ≥ 48 dB), as before the update. Also: `test_opencl_xe2`'s live check needed a warm Mesa shader cache, and now runs three sync rounds first |
| [Windows XeSS frame time](archive/topics/windows-xess-frame-time-20261219.md) | Cyberpunk 2077 on Arc 140V with NR and XeSS frame generation toggled independently, including input fence waits, daemon processing and rendered frame times; GPU timestamps around the split (queue hand-off 0.1 ms, proxy passes 1.47 → 0.59 ms with XeSS's FP16 output read in place, NR switched inside one run: its cost is its own work plus 0.7 ms, the game's work unchanged, runs of the game alone 20 % apart); R16G16B16A16_FLOAT motion vectors followed; the session's first frame without the game waiting; SPREAD's reads at the end of an exact-64 KiB copy fault on Arc, hence a 256-byte tail on the proxy's buffers |
| `archive/topics/opencl-xe2-2d-block-dpas-20261213.md` | **supersedes `phase33`**: opt-in OpenCL Xe2 backend in `libxmx` (`XMX_OPENCL=1`, `nr_opencl_xe2.{h,c}` + `xe2_kernels.cl` + ISA binary cache + zero-copy Vulkan DMA-BUF import) runs both Preset B (31 blk) and Preset A (71 blk) **100% bit-exact** (`max_err=0.000000`, `RGB PSNR=inf dB`, `test_net_c`/`test_image_c`/`test_daemon_c` pass; real game frames, Preset A at render scale 1.0: 30 of 56 identical to Vulkan, the rest ≥ 48 dB, `archive/topics/mesa-26.3-jay-denorm-20261219.md`) at **`1.50–1.90x`** faster neural net (`8.09 ms` B@720p, `16.08 ms` B@1080p, `15.15 ms` A@720p), **`1.39–1.48x`** higher end-to-end sync daemon+layer FPS, and up to **`2.55x`** lower background NR lag under `NR_LAYER_GPU_ASYNC=1` |
| `archive/topics/linux-gpu-async-nr-20261213.md` | Linux GPU-shared decoupled async presentation in `nr_layer` (`NR_LAYER_GPU_ASYNC=1` + `layer_async.comp` + `XMX_QUEUE_FAMILY=compute`): **`1.94–3.29x`** higher game FPS on Arc 140V (720p light `54.6 -> 179.5 FPS`, 1080p light `29.4 -> 89.6 FPS`, 1080p heavy `19.9 -> 38.6 FPS`), Khronos Validation + Sync Validation 0 issues |
| `archive/phases/phase76-render-scale-against-nvidia.md` | render scale against NVIDIA's full picture: its 310.9.16 DLL has no smaller network that runs (`ScalingRatio` is an output, 1.0 or 0.85; the evaluation's ratio is fixed at 1.0); on a smaller frame the model, NVIDIA's own included, draws a different change (its half-size picture 0.74-0.78 of its full one), so 0.5 leaves 55-60 % of NVIDIA's change unreproduced and 0.4 68 %, against 11 % at full size, and the upscale costs only 0.01; at one cost B at a higher scale beats A at a lower |
| `archive/phases/phase75-inside-the-network.md` | NVIDIA's network from inside: 156 launches for A and 80 for B, its scratch and its two E4M3 layouts (`[c/16][h][w][16]`, and `mma.m16n8k32` A fragments over 4x4 pixel blocks); its activations against ours at every stage; each of our encoder blocks on its own input within 1-3.4 % of its output, the head and the composition within 0.08 of a level: the residual is those small differences compounded, not FP16 accumulation |
| `archive/phases/phase74-vendor-parity.md` | NVIDIA's own DLL run on an RTX 5060 Ti on frames of our choosing, no game needed: our A and B against the vendor's, 0.989-0.997 correlation of the change and a residual of 6-13 % of it on 18 frames of three games, Hogwarts Legacy's among them (a desktop capture 0.985); how it runs (the snippet in the NGX core's place under Wine, MSVC's parameter vtable, NvAPI through dxvk-nvapi), presets numbered from 1, the defaults our `standard`; the knobs away from their defaults (the DLL clamps `Intensity` at 1, and the skin strength acts only with `UseAutoMask`); history over eight frames and a pan with motion vectors, `MVec` read as our motion |
| `archive/phases/phase45-frame-profile.md` | where every millisecond of a frame goes, per pass, from GPU timestamps |
| `archive/topics/players-20261103.md` | every player's report to 11-03 as data (`measurements/players.json`): eleven A-series cards compute NR's shape exactly and a Pro B70 offers it natively; the network on each GPU as a fixed part and a part per megapixel, the A770's fixed part ~55 us a pass and half of a frame at 1280x720, so it plays level with this laptop there; a B580 3.9x faster than an A770 at that size; where a game's frame goes on the GPU path and on the CPU path; and the speed test's round trip still measuring the CPU path |
| `archive/phases/phase47-live-mode.md` | the live mode, 10.6 fps at 512x288, and the bottleneck leaving the graph |
| `archive/phases/phase38-there-was-no-bug.md` | the "driver bug" that shaped three phases does not exist |
| `archive/phases/phase9-numerics.md` | why bit-identical agreement with a CPU reference is impossible here |
| `archive/topics/opendlss-reference.md` | a second implementation that claims the vendor's own arithmetic, runnable here: where ours differs from it by specification; the decoder skips a block early and six more places MLX-DLSS's graph computed something else — a raw value into four GEMMs, block 30's pool, the wide blocks' and the ViT's publishes, the ViT's own attention — found step by step and fixed; our head against its now RGB corr 0.98-0.997, 0.5-1.9 levels of 255, and what is left is arithmetic; and the padded field — every field with both sides a multiple of 256 draws a 25-30 % weaker pass, 1280x720 ran on one, and the vendor's rule steps around it |
| `reference/reviewing.md` | how to run `/ultrareview` on this repo without wasting a run |
| `archive/topics/windows-dump-measurements-20261010.md` | the raw-dump measurements, warm-up rules and limits of rounded timing logs |
| `archive/topics/windows-first-releases-20261009.md` | the first Windows releases, elevation tests and the original tester diagnosis |
| `archive/topics/gpu-only-20261014.md` | strict same-Arc pixel residency; complete 1080p/1440p present measurements, GPU metadata reductions and failure checks |
| `archive/topics/gpu-frame-stages-20261013.md` | Windows CPU/GPU image-stage comparison, scopes, allocation probe and negative high-resolution E4M3 results |
| `archive/handoff/HANDOFF-until-2026-10-07.md` | HANDOFF's dated entries from the first render to PR #9, moved out word for word on 2026-10-14: history, and the evidence HANDOFF's open items point to |
| `archive/handoff/HANDOFF-2026-10-08-to-2026-10-15.md` | HANDOFF's dated entries from the Windows release's preparation to 0.0.1.2, moved out word for word on 2026-10-30 |
| `archive/handoff/HANDOFF-2026-10-16-to-2026-10-28.md` | HANDOFF's dated entries from DirectX 12 through the game's XeSS and preset B to a daemon restarted under the game, with PR #20's review rounds, moved out word for word on 2026-11-01 |
| `archive/handoff/HANDOFF-2026-10-30-to-2026-10-31.md` | HANDOFF's dated entries from PR #20's network swap in DirectX 12 to the GPU report for Arc A-series owners, with DirectX 12 through the release, 0.0.2 and the panel inside DirectX 12, moved out word for word on 2026-11-04 |
| `archive/handoff/HANDOFF-2026-11-01-to-2026-11-04.md` | HANDOFF's dated entries from the 0.0.3 release to `6ef670e` in Mortal Kombat 11, with 0.0.3.1, the Arc A-series reports, the players' data and the staged GEMM's walk order, and the Open items closed by 11-11, moved out word for word on 2026-11-11 |
| `archive/handoff/HANDOFF-2026-11-05-to-2026-11-06.md` | HANDOFF's dated entries from the Windows release's own Python to the daemon keeping the panel's unsaved edits, with 0.0.4, NR through OptiScaler in Hogwarts and the FSR 3.1 design, the panel's frame counter and its present on a semaphore, Hogwarts Legacy's DLSS 5 update with the `hogwarts` profile, and 0.0.5's release, moved out word for word on 2026-11-11 |
| `archive/handoff/HANDOFF-2026-11-08-to-2026-11-19.md` | HANDOFF's dated entries from `cleanup` with `newnr` merged in to `alchemist` merged with `newnr`: the GPU path's frame around the network, the E4M3 and by-column weights, PRs #39 to #41 and #45, INT8 measured again, 0.0.6 with FSR 3.1, the edit cache's first build, DirectX 12 on the game's own data, the Arc A-series switch, with the Open items closed by 11-21 after them, moved out word for word on 2026-11-21 |
| `archive/handoff/HANDOFF-2026-11-16-to-2026-11-21.md` | HANDOFF's dated entries from the fused kernels' timings on Mesa to NVIDIA's network, its knobs and its history against ours: the fused kernels' layout per driver, the 8-bit outputs in DirectX 12, the edit cache and 0.0.7, issues #47-#50, NVIDIA's own DLL as a reference; moved out on 2026-11-27, without what concerned the maintainers' own machines and conversations |
| `archive/handoff/HANDOFF-2026-11-22-to-2026-12-03.md` | HANDOFF's dated entries from the half accumulator timed again on Mesa to release 0.0.8 checked on Windows: E4M3 by a magic constant, the GPU path's frame in two submissions and in C, NR in front of OptiScaler v10's custom upscalers (#53), the steady frames off the pipe in C, `shrink`, the speed test on the GPU path and the shape check (#48), one build with CMake, the 12-03 kernels and 0.0.8's setup window, moved out word for word on 2026-12-08 |
| `archive/handoff/HANDOFF-2026-12-03-to-2026-12-12.md` | HANDOFF's dated entries from 0.0.8 through Linux native C daemon, 32-bit/64-bit Linux GPU shared transport (`SCM_RIGHTS` + timeline semaphore sync), live Dead or Alive 5 LR verification, and the 2026-12-12 repository restructure (replaced by root `STATE.md`) |
| `contrib/README.md` | where a contributor keeps their own journal (`contrib/<github-login>.md`) instead of editing HANDOFF, and what an entry says |
| `archive/handoff/HANDOFF-branches-and-reference-until-2026-11-11.md` | HANDOFF's long "Where things stand" bullets on the releases and the branches, and its reference sections 0 ("The one thing to know"), 2 ("What is solid"), 3 ("Withdrawn") and 5 ("Layout, commands, repo"), moved out word for word on 2026-11-11; HANDOFF keeps a pointer under each number, because other files cite them |
| `archive/handoff/CLAUDE-until-2026-11-04.md` | the brief as written on 2026-09-07 with every correction made to it in place since: the roadmap phase by phase, the weight format as it was got wrong three times, the first hardware probe, the open questions and where each was answered; moved out word for word on 2026-11-04, when "notes/CLAUDE.md" became a short brief. What older notes cite as "notes/CLAUDE.md" is here |
| `archive/handoff/CLAUDE-2026-11-04-to-2026-12-12.md` | the short agent brief from 2026-11-04 to 2026-12-12, archived when root `CLAUDE.md` and `STATE.md` replaced it |
| `reference/reproduce.md` | how to run the resident path from a clean checkout |

## The binary, the weights, the graph

| note | what it settles |
| --- | --- |
| `archive/phases/phase0-acquire.md` | provenance of the DLL, cryptographically |
| `archive/phases/phase1-binary-map.md` | 89 % of the file is weights; no CUDA runtime imports |
| `archive/phases/phase2-graph-rtti.md` | the layer taxonomy, out of intact MSVC RTTI |
| `archive/phases/phase3-weight-format.md` | FP16, not FP8 — the figure that was wrong for days |
| `archive/phases/phase3-ptx-unlock.md` | the `.data` containers are Zstandard and decompress to PTX |
| `archive/phases/phase3-architecture.md` | five encoder/decoder stages, ViT-1D bottleneck, 32 per head |
| `archive/phases/phase3-execution-order.md` | our decode is byte-identical to a capture from real RTX hardware |
| `archive/phases/phase6-mlx-dlss-unpack.md` | **the container is packed backend payloads, not dense FP16** |
| `archive/phases/phase3-block-layout.md`, `archive/phases/phase3-block-internals.md` | the ordered layout inside each block family |
| `archive/phases/phase3-bias-region.md` | the 128C region is the attention bias, in a 12-bit permutation |
| `archive/phases/phase5-softmax-found.md` | the attention is a softmax, hand-rolled in `f16x2` |
| `archive/phases/phase5-attn-scale-fp32.md` | `attn_scale` is FP32 per head |
| `phase5-*` (the rest) | stem, output head, channel order, resampling, I/O structs, narrow blocks |
| `archive/phases/phase5-no-softmax.md` | **withdrawn** — kept so nobody re-derives it |
| `archive/phases/phase72-preset-b.md` | 310.9.16's second network, preset B: one builder in `.text` makes both presets from five stage depths, A {4,4,6,8,8} and B {2,2,2,2,2}, so B is A's graph in 31 blocks with A's eight-block bottleneck; the window phases and skips by rule; B's 113.3 M weights unpacked through MLX-DLSS's decoders under A's block numbers; 0.54-0.58 of A's time here, the full-resolution blocks and the bottleneck unchanged; 66 of 120 kernels identical to 310.8's; `DLSSNR.MaskBlendMode`, the one new hint, keeps the automatic skin mask on beside a game's control mask and leaves the default output as it was; B not milder on faces in particular, but about 30 % milder overall under the vendor panel's settings; and a control mask's automatic lanes are −1, not MLX-DLSS's 0; through the daemon B is 4.8 ms + 67 ms a megapixel against A's 11 + 118, and on Linux the GPU's governor clocked a frame with gaps around it down to 700-1200 MHz of 1950 until libxmx asked Mesa for the low-latency strategy (`XMX_LOW_LATENCY`); the network's own flicker does not follow its resolution, and B's is half of A's |
| `archive/phases/phase73-game-tuning.md` | Hogwarts Legacy's DLSS 5 update ships 310.9.16 unchanged; what the game sets, read out of its executable: Tone 50, Detail 84, Character 27 percent times 0.01 through NVIDIA's Unreal plug-in and Streamline, unchanged into NGX, so tone 0.5, structure 0.84, skin 0.27; the `hogwarts` profile, and the GPU path's automatic-mask lanes |

## Running it

| note | what it settles |
| --- | --- |
| `archive/topics/hw-coopmat.md` | six cooperative-matrix configs, all M=8 N=16, subgroup scope |
| `archive/phases/phase71-intel-windows-driver.md` | the first Windows session, on Intel's own driver: the fp16 configuration is there (four configs), the compiler folds `packHalf2x16`'s round trip so `half_round` is chosen per driver, the unmerged window attention hangs the engine, the picture is 47-49 dB from Linux's at 1.2-1.4x the graph time, and the two part at the first GEMM because Mesa flushes float16 subnormals by default where Intel's driver keeps them |
| `archive/phases/phase4-subnormal-flush.md` | subnormal FP16 operands flushed on XMX (premise later corrected; the flush is Mesa's default mode, not the hardware's: `phase71`) |
| `archive/phases/phase4-accumulation-choice.md` | NVIDIA accumulates in FP16; we use FP32 and are more accurate |
| `archive/phases/phase7-first-render.md` | the first real frame, with its two adversarial controls |
| `archive/phases/phase8-xmx-graph.md` | the whole graph on XMX, and the graph is chaotic |
| `archive/phases/phase15-residency.md` | activations never return to the host |
| `archive/phases/phase16-hdr.md` | the display codec, so an HDR frame survives the round trip |
| `archive/phases/phase12-temporal.md` | the temporal gate discriminates: 0.705 right, 0.032 wrong motion |
| `archive/phases/phase70-post-process.md` | what the vendor does after the network, read from the DLL: `cg2r_post_process_kernel` is a whole grading chain, the styles set three of its values (natural exposure -0.1, contrast -0.25, saturation -0.1; cinematic saturation -0.15) scaled by the tone, and the history is the prediction before any of it, in half |
| `archive/phases/phase28-frame-replay.md` | one submission a frame, commands reused |
| `archive/phases/phase27-pipeline-specialization.md` | specialize before believing a register ceiling |
| `archive/phases/phase32-scratch-and-qk.md` | the scratch arena: 720p from 5041 to 2303 MiB |
| `archive/improve/improve-large-grf.md` | Xe2's 256-register mode, reached with a three-place Mesa patch: correct at every size, and 13-26 % slower in a frame with kernels tuned for full occupancy; what a win would take |
| `archive/topics/minimum-requirements.md` | what the system actually needs, by layer, and which line enforces it: the only hard gate is the cooperative-matrix shape on the daemon side, and everything else - GPU transport, the panel, the effect's trigger - degrades instead of refusing. Also the SPIR-V version rule that the panel's build depends on, `VUID-VkShaderModuleCreateInfo-pCode-08737` |

## Performance, and the levers that are closed

| note | what it settles |
| --- | --- |
| `archive/phases/phase20-machine-limits.md` | 70-91 GB/s of 136.5, the clock ceiling held, 64 XMX engines |
| `archive/phases/phase26-the-register-ceiling.md` | every engine busy, each ~90 % idle; the register file is the wall |
| `archive/phases/phase45-frame-profile.md` | per-pass timings; everything that moves data is at the memory ceiling — which did not make the graph finished |
| `archive/improve/improve-fusions.md` | residuals, attention and its head merge, the glue, the narrow feed-forward folded into fewer passes; window attention in 2 KB; the staged loader's loads issued together; what was measured and dropped |
| `archive/improve/improve-shared-memory.md` | a Mesa quirk — the core's shared-memory partition sized from the declared bytes, each workgroup's share rounded up — that makes some smaller declarations slower and costs this frame nothing; the 128 KB cap that had the staged GEMM on half its threads, 10 % of a frame; and why window attention and the fused feed-forward, with no L1, fetched the same operands once per subgroup from L2 — and ran at 2x and 1.5x once they shared them |
| `archive/improve/improve-b.md` | the bottleneck's small-M GEMMs: why a direct kernel wins only on cached weights, why the weights' bytes are not the limit, that 320x320 has 64 tokens; the staged loop's 16-bit B loads and the bit-identical operand swap that was slower; other block shapes; the 32-row block that was kept |
| `archive/improve/improve-qkv-epilogue.md` | Q/K normalised in the QKV projection's own epilogue, 22 %; all fusions together 38 %; why joint QKV was slower; shared memory comes in powers of two; measure with empty swap |
| `phase21`, `phase22`, `phase23`, `phase31` | tiling, staging, integer weights, the accumulator — all measured, all closed (`phase33` OpenCL scalar conclusion was later **superseded** by `archive/topics/opencl-xe2-2d-block-dpas-20261213.md`) |
| `archive/phases/phase25-the-frame-rate-wall.md` | `17 ms + 488 ms per megapixel`, and what that forbids — `9 + 205` since the fusions and the shared-memory fix |
| `archive/phases/phase51-output-resolution-costs.md` | what costs the output extent rather than the network's, and a profile that was measuring swap |
| `archive/phases/phase50-what-the-model-computes-in.md` | 36 % of the shipped model's mma is already FP8; what FP4 would and would not change |
| `archive/phases/phase37-neural-upstream.md` | half the extent is 3x faster and keeps 62 % of the high band (against NVIDIA's own picture: `phase76`) |
| `archive/phases/phase46-cpu-share.md` | four busy E-cores cost the GPU 7 % for a theoretical +2 % |
| `archive/phases/phase14-npu-and-rounding.md` | the NPU is not worth using; the rounding point was |
| `archive/phases/phase13-torch-and-blas.md` | the system numpy is netlib; every early CPU baseline was 67x too slow |

## In a game

| note | what it settles |
| --- | --- |
| `archive/phases/phase17-integration-landscape.md` | why a Vulkan layer and not NGX |
| `archive/phases/phase19-photo-mode.md` | the loop closed on `vkcube` |
| `archive/phases/phase24-a-real-game.md` | the layer loads inside a Wine prefix |
| `archive/phases/phase34-doa5.md` | a face, from a real game |
| `archive/phases/phase42-doa5-fight-scene.md` | the pass measured on a live fight; the tone shift that fools the eye |
| `archive/phases/phase35-what-the-operator-does.md` | the interface-mask detector, on three real frames |
| `archive/phases/phase43-mask-mottling.md` | the mask making a worse artefact than it prevents, and both fixes |
| `archive/phases/phase44-profile-tradeoff.md` | profiles trade speculars for skin texture; one knob runs backwards |
| `archive/phases/phase41-doa6-and-vkd3d.md` | the layer under VKD3D-Proton; why DOA6LR will not start |
| `archive/phases/phase47-live-mode.md` | live mode, the control tool, 10.6 fps |
| `archive/phases/phase48-feature-inputs.md` | all sixteen feature channels, and two costs that were pure waste |
| `archive/phases/phase52-live-in-a-game.md` | live neural rendering inside a running game, measured |
| `archive/phases/phase53-why-it-flickers.md` | why a static pixel moves 3.3 levels: the network is global |
| `archive/phases/phase54-flicker-fix.md` | the temporal path in live mode; 3.7x less flicker for 3.7 % of the frame |
| `archive/phases/phase55-a-switch-on-a-key.md` | one key over a fullscreen game, and the compositor crash from binding it the wrong way |
| `archive/phases/phase56-the-panel-and-the-manual.md` | every knob on one screen, one table behind the tools and the README, three bugs in a terminal's input path |
| `archive/phases/phase57-native-host-passes.md` | the passes around the network in C, taken from the parallel tree; host 74 -> 28 ms, byte-identical |
| `archive/phases/phase58-before-publishing.md` | the licence, what a repository carries with it, and the four things the check found |
| `archive/phases/phase59-tekken7.md` | 64-bit D3D11 through DXVK, 10.5 fps at 640x360, and the highest history gate yet |
| `archive/phases/phase60-performance-mode.md` | the laptop's performance mode buys nothing: the GPU is frequency-capped at 1950 MHz, not power-capped |
| `archive/phases/phase61-the-parameter-count.md` | **145 755 123 parameters, not 73 841 889** — the published count was the byte count halved; GQA and 27 % subnormals fall with it |
| `archive/phases/phase62-mortal-kombat-1.md` | the first D3D12 title with a picture; full scale does not fit in memory; on MK1 the pass changes colour and removes fine detail rather than adding it |
| `archive/phases/phase63-a-discrete-gpu.md` | the first report from other hardware: an Arc B580 runs 50x slower than this iGPU because `memtype()` preferred host-cached memory, which on a discrete card is system RAM; and a benchmark that never checked its calls printed 495 TFLOP/s for a dispatch that failed |
| `archive/phases/phase64-auditing-the-readme.md` | seven wrong claims on the published page, including a pinned commit that never existed and a frame-time table a third too slow; the rates table and the file references are now generated and checked |
| `archive/phases/phase65-the-discrete-memory-path.md` | the graph's buffers no longer have to be addressable by the host, so a card without resizable BAR keeps its operands in its own memory; forced on this iGPU by `XMX_STAGING=1`, and the frame is bit-identical |
| `archive/improve/improve-present-fences.md` | **how the layer synchronises now**: one path — the present's own semaphores consumed once, copies finished on private fences, no queue drained — and the real MK1 check |
| `archive/improve/improve-doom-vulkan-20261005.md` | DOOM's own Vulkan renderer through Proton: 390 gameplay frames accepted, 20–23 FPS at 1280x720 with NR versus 59–60 without; process evidence distinguishes this from a native Linux executable |
| `archive/improve/improve-windows-integration-20261005.md` | Windows updates through `e616afc` integrated into improve: allocator and pipe overhead, x86 layer, packed staged loads, first-test guidance and pipe-handle cleanup; 44 Linux tests passed, with a Windows rerun still required |
| `archive/improve/improve-release-20261005.md` | PR #5 integrated with the Windows runtime: one checked release assembler, allocator included, portable Linux host passes, first-test settings and launchers; twelve release tests and an actual Linux package/model smoke pass |
| `archive/improve/improve-e4m3-probe-20261013.md` | E4M3 experiment: exact probes/heads and initial Linux gain; Windows follow-up is slower at 1080p/1440p, so the gate stays off; B580 remains unmeasured |
| `archive/phases/phase69-the-stand-that-discriminates.md` | the present test rebuilt so it can fail — frames in flight, a semaphore per image, a real stall, a present queue of another family — and what it found first: the old default waited on the presenting queue, not the drawing one. Its fix never shipped; `archive/improve/improve-present-fences.md` replaced both paths |
| `archive/phases/phase68-what-validation-settles.md` | the present test under the Khronos validation layer: both old sync modes clean, two real bugs in the harness fixed, and a negative control showing the test could not yet prove the wait load-bearing |
| `archive/phases/phase66-the-present-has-a-test.md` | the present's own semaphores instead of a queue idle, behind `NR_LAYER_SYNC`; a headless swapchain makes the layer's copy out and back testable without a game, and the first run found `present_now` calling itself |
| `archive/phases/phase30-control-atlas.md` | what each vendor slider does, and one that does nothing |

## Reviews

| note | what it settles |
| --- | --- |
| `archive/phases/phase39-layer-review.md` | eight findings in `src/layer`; one was a feature that never worked |
| `archive/phases/phase40-gpu-review.md` | four nits in `src/engine` (historically `src/gpu`), and why that area was already right |
| `archive/phases/phase49-from-the-other-tree.md` | seven layer guards and one real bug taken from `ProjectsCodex` |

## Withdrawn or superseded, kept deliberately

`archive/phases/phase5-no-softmax.md`, `archive/phases/phase18-fusion.md` and `archive/phases/phase36-the-bug-is-narrower.md` (both
superseded by `phase38`), the FP8 reading in the early part of `archive/phases/phase3-weight-format.md`,
the dense-FP16 decode behind `archive/phases/phase4-subnormal-flush.md`, and the shortcut-installing
recipe at the top of `archive/phases/phase55-a-switch-on-a-key.md`. Each says so at the top.
**A withdrawn finding lives on wherever it was written down** — `phase40` found five
places in the *code* still asserting the phase-18 bug as fact, months after the note
retired it.
