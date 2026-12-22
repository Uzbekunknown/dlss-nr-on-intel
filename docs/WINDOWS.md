# Windows — the port, and where it stands

For installation and a first game test, start with the
[Windows user quick start](WINDOWS-QUICKSTART.md). This file records the port's
status, driver findings and alternative build paths.

Release 0.0.1.2 added a same-Arc GPU image path, off by default; since 0.0.2 it is
on unless turned off. Full-model swapchain smoke passed on Intel 101.9150 with resize, effect
and scale changes, and synchronization validation. Since issue #17 the window's
option runs every frame in step (asynchronous mode and every Nth frame wait, kept
in the profile) and is no longer strict: where the shared path stands aside, as in
a game that asks for Vulkan 1.0 (DOOM 2016), NR takes its usual path, and the
layer writes why into `nr_daemon.log`, which status and Save report read.
`NR_GPU_ONLY=1`, set by hand, still keeps the original game image instead of
capturing pixels through the host. See [strict-path checks](archive/GPU-PRESENT-SMOKE.md).
Warm image-processing
measurements are recorded through full 1440p; actual game/desktop measurements
remain pending. This is not a released game-FPS claim.
See [the continuation evidence](../notes/archive/topics/gpu-frame-path-20261013.md) and
[the benchmark scopes](../notes/archive/topics/gpu-frame-stages-20261013.md).

Around the network that path spends four submits a frame since 2026-11-08, where it spent eight:
the letterbox check is a workgroup a line, the history's buffers trade places instead of being
copied, the passes the CPU decides nothing between share a submit, and the composition writes the
answer into the transport's shared output. The same bytes; at render scale 0.4, 5 to 9 % off a
whole frame at 1280x720 and 9 % at 1920x1080 (`notes/archive/handoff/`, 2026-11-08 and 2026-11-11).
`NR_HISTORY_SWAP=0` brings back the three history copies, to compare.

`change` in the daemon's frame lines, how far the answer moved the game's frame, is a figure for
the log alone, and on this path the composition writes a float32 copy of itself for it. It is off
by default since 2026-11-15: about 0.3 ms of a 1280x720 frame and 1 to 1.5 ms of a 1920x1080 one
at render scale 0.4 on Arc 140V, for a number only reports read, and the frame lines read `change
off`. The setup window's checkbox "Measure how much NR changes each frame" writes
`NR_CHANGE_METRIC=1` into `dlss-nr\nr-env.txt` (so does the daemon's environment) to collect it;
the answer and the history are the same bytes either way.

Arc A-series cards (A770, A750, A580, A380) run the network's matrix shape without offering it.
`XMX_PREFER_TILED=1` remains available as a low-level environment variable to route plain GEMMs
to the tiled kernel (same bytes either way, `tests/engine/test_prefer_tiled.py`), though it is
no longer exposed in the UI because measured performance is slower on both Arc A-series and Xe2.

In a DirectX 12 game the history follows the game's own word since 2026-11-15: its upscaler's
reset (XeSS's `resetHistory`, FSR's `reset`) drops it, and a frame the game did not reset keeps
the one its motion leads back to, where the daemon's cut test used to decide alone. The test is
still measured: a frame line ends in `game-reset` where the game started over and in `cut-over`
where its word kept a history the test would have dropped. In the Hogwarts Legacy recording of
2026-10-16 the test kept the history unmoved across the game's one reset (cut 0.114 against a
limit of 0.15) and was never past the limit elsewhere. `NR_DX12_CUT_TEST=1` decides by the test
alone, as before.

The setup window's "Faster, experimental: the network on every other frame (DirectX 12)" (0.0.7)
writes `cache=2` into the proxy's `nr-xess.txt`: the network answers every other frame, and on
the frame between the proxy carries its newest change along the game's motion and depth (the
passes after the upscaler in `src/dx12/nr_xess.hlsl`); a fast turn of the camera is answered on
every frame. In Hogwarts Legacy at 1920x1080 and render scale 0.4 on Arc 140V it took the game from
16.2 to 18.8 frames a second (2026-11-20). "Smooth in each new answer of the network" writes
`cache_fade=1`: each answer fades in over the frames until the next instead of replacing the last
at once, and that costs most of the gain (16.7). Both take effect in a running game. In the panel
the counter's NR rate counts the carried frames too.

An upscaler's output of 8 bits a channel (R8G8B8A8 or B8G8R8A8, UNORM, SRGB or TYPELESS: a game
that upscales after its tone map, as OptiScaler's XeSS did in issue #46) is taken as a display
picture since 0.0.7: NR is handed its bytes as they are, and the answer goes back with the game's
alpha. Such an output never takes the edit cache, whose passes work in scene light.

A wider output is the scene's light, which the game exposes after the upscaler: NR is shown it over
a white that the exposure divides, so that it sees the picture about as the game shows it. XeSS's
`exposureScale` always counted; since 2026-12-08 so does an exposure the game hands XeSS in a 1x1
texture (`XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE`), read back a frame or two late, the frames before
the first value going on without NR. Without it Marvel's Spider-Man Remastered, through
OptiScaler's XeSS, gave NR its light almost black, and its exposure after XeSS made NR's smallest
changes green speckle (issue #59). A game may also tell XeSS no exposure and leave it to find one
(`XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE`). Most such games' light is a picture's as it is, Hogwarts
Legacy's among them, and is taken at exposure 1. Dead or Alive 6 Last Round's is not, and its scale
differs from fight to fight: 114 to 176 times too dark in one, where NR was given black and changed
nothing, and 760 times too bright in another. Since 2026-12-22 the proxy reads 24 rows of the picture
back every eighth frame, and light so far from a picture's is shown to NR at the exposure that brings
its logarithmic mean to 0.045, Hogwarts Legacy's own. The proxy's log says when it does. FSR 3.1's
pre-exposure and exposure texture are not taken yet: its colour is taken at exposure 1, and the
proxy's log says what a game hands.

Below render scale 1 the proxy makes the upscaler's output smaller itself (`shrink`, since 0.0.7.5,
on unless `nr-xess.txt` says `shrink=0`): the daemon gets the very frame it would make of the output
at its render scale, and the change is laid on the whole output as the daemon lays it, so the
picture is the same and the passes around the network work on the smaller frame (on Arc 140V 4.7
ms less a frame at 1440p and 15 at 4K, 2026-11-22). The proxy reads the render scale from the
daemon's settings and the panel once a second, so the panel's slider works as before. Not with the
edit cache or an 8-bit output. `mode=deferred`, which setup does not offer, lets a second XeSS
context of the proxy's own enlarge NR's answer to the render-size colour; it leaves halos at edges,
as `mode=before` does. An XeSS output in `R16G16B16A16_FLOAT` is read and updated in place through
a typed UAV (`shrink_texture=0` keeps the two full-size copies of before); the game's motion
vectors are followed in `R16G16_FLOAT` and `R16G16B16A16_FLOAT`, and in those formats' typeless
ones, read as floats. A session's first frame goes to the daemon without the game's queue waiting
for it (`prime`, on unless `prime=0`): the daemon prepares for the frame's size in 0.3-1.5 s, and
the game goes on without NR until it is done.

**Experimental; first run on Windows on 2026-09-29/30** (Arc 140V, Intel's driver 101.8991,
then 101.9033). The compute side builds and runs there, and since PR #3 joined (2026-10-02) the
layer and the daemon do too, from an MSVC build (`docs/archive/WINDOWS-PORT.md`). What
the machine said is `notes/archive/phases/phase71-intel-windows-driver.md`. The plan below was written on Linux
before that session, and it is corrected where the machine disagreed.

## What is meant to run

| | Linux | Windows, first milestone |
| --- | --- | --- |
| the runtime, `libxmx` | yes | `work/libxmx.dll` |
| the native host passes, `libnr_image` | yes | `work/libnr_image.dll` |
| `coopmat_probe`, the GPU tests | yes | yes |
| photo mode on a still, `src/ref/nr_frame.py` | yes | yes |
| the game layer and live mode | yes | the MSVC build, on a named pipe (`docs/archive/WINDOWS-PORT.md`) |
| `nr-photo`, `nr-toggle` (bash) | yes | no |

The runtime is plain C and Vulkan and the native passes plain C with OpenMP, so the compute side
needs no porting — only a build. The Python side loads `work/lib<name>.dll` there, with its
search path set as Python 3.8+ requires (`src/engine/xmx.py`, `native_library`).

## The one unknown that decides everything

Every kernel here is written for `VK_KHR_cooperative_matrix` with an `fp16 x fp16 -> fp32`
configuration of **M=8, N=16, K=16** at subgroup scope — what Mesa's ANV offers on Xe2
(`notes/archive/topics/hw-coopmat.md`: six configurations). **Whether Intel's own Windows driver offers the
same is not known here.** `coopmat_probe` answers it in a second, and it is the first thing to
run. If the configuration is missing, nothing else in this file matters until it is solved.

And every speed figure in this repository was measured on Mesa: the shared-memory partitions,
the subgroup width, the specialisation constants and the kernels' shapes were all tuned against
ANV's compiler. Intel's compiler is another one. Expect correct results if the configuration is
there — the tests compare bytes — and expect to measure the speed rather than assume it.

**Answered on 2026-09-29: the configuration is there.** Intel's driver offers four configs, the
fp16 one among them. The compiler turned out to be the difference: it folds
`unpackHalf2x16(packHalf2x16(x))`, which `half_round` relied on, so libxmx now picks the spelling
per driver. The graph runs 1.2-1.4x Mesa's time. The picture was 47-49 dB from Linux's until
libxmx declared `DenormPreserve 16`. Left undeclared, Mesa flushes float16 subnormals in the
GEMMs and Intel's driver keeps them. With the mode declared, the two compute the same network
output bit for bit (phase71).

## Before building

1. **An Intel Xe2 GPU** — Lunar Lake 130V/140V, Battlemage B570/B580 — with Intel's current
   driver.
2. **The Vulkan SDK** (LunarG): the headers, `vulkan-1.lib`, `glslangValidator`. It sets
   `VULKAN_SDK`, which CMake reads.
3. **Visual Studio's C++ tools** (MSVC) with its "C++ CMake tools for Windows" component, which
   brings CMake and Ninja to the developer prompt; a CMake 3.21 or newer of your own on `PATH`
   does as well. A release is built this way. CMake's configure needs a 64-bit Python 3 with
   NumPy, which CTest runs the checks with: `build_win.bat` hands it the one `NR_PYTHON` names,
   and without it CMake looks in the registry and on `PATH`.
4. Optionally **MSYS2**, in its UCRT64 shell, for the same build with gcc:
   `pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,python,python-numpy}`, GCC 12 or newer
   (the native passes' `_Float16`; MSVC converts halves through F16C instead). OpenMP comes as
   `libgomp-1.dll`; with a python.org Python instead of MSYS2's, set `NR_DLL_PATH` to the UCRT64
   `bin` folder, so `libnr_image.dll` finds `libgomp-1.dll` and `libwinpthread-1.dll`.
5. **ImageMagick**, with `magick` on the `PATH`, for the still-frame tools.
6. The same checkouts as on Linux — `work/vulkan-headers` is optional with the SDK,
   `work/mlx-dlss` at `06a3e11` is not — and the weights, extracted from your own DLL by the same
   two Python commands as in docs/DEVS.md.
7. **A checkout on a path of ASCII characters only**, such as `C:\dlss-nr`. Python hands the
   runtime its shader paths as UTF-8 and the runtime opens them with `fopen`, which reads a path
   in the ANSI code page: a folder named in Cyrillic, as a user profile may be, fails to open.
8. **`PYTHONUTF8=1`** in the environment for anything run by hand. Windows' Python opens text in
   the ANSI code page, and the notes, the README and the knob table are UTF-8; CTest sets it for
   its own tests.

## Git on Windows

The repository's `.gitattributes` keeps every file LF in the checkout and batch files CRLF, so
`core.autocrlf` cannot turn a one-line change into a whole-file rewrite, as it once did. Write
commit messages from a file, or from Git Bash: PowerShell's defaults put a byte-order mark in
front of them.

## Build

```bat
packaging\windows\build_win.bat
work\coopmat_probe
ctest --test-dir work\cmake-msvc --output-on-failure
```

`build_win.bat` finds MSVC and runs `CMakeLists.txt` with it, the one build description there is
(Linux's `make` runs the same file): x64 into `work\cmake-msvc`, and the 32-bit layer and Vulkan
proxy with the x86 tools into `work\cmake-msvc32`. Every artifact lands in `work\`. CTest
registers the compute tests and the tree's own checks; the layer's harness, which is Linux's,
only with `-DNR_BUILD_LAYER=ON`. With MSYS2's gcc instead, `cmake -G Ninja -S . -B work/cmake`
and `cmake --build work/cmake` build the same into the same `work/`, so keep one build per
checkout; both give the same heads.

Both builds make `work/libnr_alloc.dll`, the daemon's NumPy allocator on Windows. Windows'
heap gives a freed block of about a megabyte or more straight back to the system, so every
frame's full-frame arrays started on fresh pages and paid a page fault for each 4 KB: 12 700 a
1280x720 frame, 30 000 at 1080p. The daemon now keeps those blocks from one frame to the next,
and gives back whatever a whole frame did not take again. That is 7-8 ms off a 1280x720 frame
and 12-21 ms off a 1080p one. `NR_KEEP_BLOCKS=0` turns it off, and without the library the
daemon runs as before. Linux does not build it.

The staged GEMM uses raw 128-bit operand copies on Intel's Windows driver. On Arc 140V
with driver 101.9033 this reduced warm graph time by about 6% at 320x320 and 9% at 720p,
with the same output bytes (`notes/archive/improve/improve-shared-memory.md`). Set `XMX_STAGED_PACKED=0`
before starting the daemon to compare the old loader; `=1` forces the new one. Since
2026-10-07 Mesa takes it too: about 2 % at 720p and 1080p, nothing at 320x320, the same
output bytes. Intel's Windows driver also starts a dispatch's workgroups with Y fastest, where
Mesa starts them with X, so on it the staged GEMM reads which block to compute column first
from that walk, and a row block's operand comes from memory once instead of once per column
block. On Arc 140V with driver 101.9150 that took 9-19 % off the network at 1920x1152 and
2560x1472, network B at 2560x1472 from 303-312 to 259-260 ms, with the same output bytes.
`XMX_STAGED_WALK_Y=0` keeps the old order, `=1` takes the new one on any driver. On Intel's
Windows driver the bottleneck also keeps its weights as their E4M3 bytes, one byte a value
where half takes two: NVIDIA's weights are E4M3 values to the last one, and the staged loader
decodes each byte to the same half, so the output bytes are the same (`test_gemm_e4m3.py`).
Its GEMMs wait on those bytes: on Arc 140V the network takes 0.3-0.5 ms less at 1280x720 and
render scale 0.4, the bottleneck 1.4 ms less at 1920x1080 and 0.4, and the device holds 96 MiB
less. The decode needs float16 subnormals kept, and each runtime first checks that this driver
decodes all 254 values exactly, or keeps the weights as half. `XMX_E4M3_WEIGHTS=0` keeps them
as half, `=1` takes the bytes on any driver that keeps float16 subnormals. Since 2026-11-12
the same driver also keeps by column, N x K, every weight matrix wider than 32 columns that
only GEMMs read: the staged GEMM then reads a column's K as consecutive bytes, where by row
each K row of a block's 32 columns was a cache line of its own. The values and the order of
every sum are the same, so the output bytes are (`test_gemm_by_column.py`), and each runtime
first checks that this driver reads a matrix both ways to the same bytes, or keeps its weights
by row. On Arc 140V with driver 101.9150 a frame at render scale 0.4 went from 19.1-19.4 to
15.7-16.1 ms at 1280x720 with network B and from 32.7-33.8 to 27.7-28.8 ms with A, and at
1920x1080 from 34.0-34.2 to 31.3 ms and from 62.1-62.5 to 55.0-55.3 ms.
`XMX_WEIGHTS_BY_COLUMN=0` keeps them by row, `=1` takes them by column on any driver. Since
2026-11-16 the 32-channel blocks' fused kernels (`ffn_fused.comp`, `window_block.comp`) keep their
weights by column in shared memory on the same driver, and every B fragment there loads
column-major: B's network at a 1024x576 field took 4 % less here, and 7-10 % more on Mesa, which
keeps them by row. The same bytes either way; `XMX_FUSED_BY_COLUMN=0|1` sets it on any driver.
Rebuild both
`libxmx` and the three staged shaders
in the checkout named by the game's `NR_ROOT`; changing another checkout does not update
an already running daemon or a separate MSVC build.

Since 2026-12-01 the window blocks and the fused feed-forwards hand their matrix steps on through
registers instead of shared memory on the same driver, where a start-up probe finds that the
driver keeps an accumulator's elements and an A operand's in one order; the same bytes either way,
and B's network 1-4 % faster here. `XMX_WINDOW_IN_REGS`, `XMX_WINDOW_SLM_MODE`,
`XMX_WINDOW_BITS16` and `XMX_FFN_IN_REGS` set them on any driver whose probe agrees
(`XMX_WINDOW_SLM_MODE` 0, 1 or 2: 16, 12 or 8 KB of shared memory; the others 0 or 1). Mesa's
does not: it keeps an A operand's halves in pairs along K, and forced past the probe the
hand-offs made B's network 8-15 % slower there.

Since 2026-12-03 more of the network runs in fewer, wider passes on the same driver: the 64- and
128-channel window blocks in one pass each (`window_block_wide.comp`, where the hand-offs run;
`NR_FUSE_WIDE_WINDOW_BLOCK=0` turns it off), the branched blocks' feed-forward in one pass (where
the hand-offs and the weights by column run; `NR_FUSE_BRANCHED_FFN=0|1`), a 128x64 staged build
for wide, deep-K GEMMs (`XMX_STAGED_WIDE`), the staged GEMM's window gather on its packed loads
(`XMX_STAGED_WINDOW_PACKED`) and float32 outputs stored 16 bytes at a time (`XMX_VEC4_STORES`).
The same bytes either way; here B's network took 115 ms instead of 151 at a 1152x1920 field and
A's 63 instead of 78 at 576x1024. Mesa has timed them since (2026-12-04): the window gather on
its packed loads takes 1-3 % off a network there too, so it is on for both drivers; the 128x64
build spills there (a network 12-44 % slower), the branched feed-forward in one pass without the
hand-offs is 3-13 % slower, and the 16-byte stores read level, so those stay on this driver
alone. Each variable (0 or 1) turns its path on on any driver.

**Which GPU runs the network.** libxmx no longer takes the first Vulkan device the loader
lists: it takes one with the cooperative-matrix shape the kernels are written for (float16
8x16 by 16x16 into float32, Xe2's) and `VK_KHR_workgroup_memory_explicit_layout`, a discrete
card before an integrated one. A desktop's older Intel iGPU, a card of another vendor or a
virtual device is passed over, and since frames reach the daemon through host memory, a game
on another card can have its network on the Arc. With more than one device, the daemon's log
lists them, what each lacks, and the one chosen. `XMX_DEVICE` names another: its index in
that list, or part of its name (`B580`). `tests/engine/test_device_pick.py` checks the choice on
machines this one is not, and this machine's own devices through `xmx_init`.

**Its queue.** `XMX_QUEUE_PRIORITY=low|medium|high|realtime` asks for that global priority on
the daemon's queue (`VK_KHR_global_priority`; Intel's driver takes all four, Linux may refuse
above medium without `CAP_SYS_NICE`, and the daemon then says so and runs at the default).
`XMX_QUEUE_FAMILY=compute` puts the queue on a family without graphics, Intel's compute engine,
instead of the one the game draws on; a number names a family. Neither is set by default: in
Mortal Kombat 11 on the Arc 140V (1280x720, render scale 0.4, driver 101.9033) each
combination averaged 19.1-19.8 processed frames a second over two runs, in step and
asynchronous alike, inside the spread of single runs (19.05-20.12). The network's own 33 ms
are most of the frame there, and in step the game waits rather than competes. They are left
for a discrete card.

CTest runs whole on Intel's driver since 2026-10-15. `gpu_window_attention` hung the engine
from 32 windows up until then: the unmerged window attention stored its float32 context straight
from the cooperative-matrix accumulators, and with the bias loaded as a float32 matrix the next
dispatch lost the device. It stores through shared memory now, the same bytes (phase71).
Everything passes, now that libxmx declares `DenormPreserve 16` as well; before it, a zero's sign
in two GEMMs and 378 values of the ViT attention's unfused reference differed here.

## The first session, in order

1. **`coopmat_probe`**: the configurations, against `notes/archive/topics/hw-coopmat.md`.
2. **CTest**: every GPU test compares against a reference — bit for bit where the path is meant
   to be exact. A failure here is a driver difference to understand before anything is timed.
3. **Photo mode** on a frame both systems have: `python src/ref/nr_frame.py IN.png OUT.png
   --resident`. The picture should be the Linux one; `tools/bench/frame_replay.py` prints the
   head's hash and the warm graph time, the same numbers on both.
4. **Timing** with `tools/bench/frame_replay.py --size 320 320` and `--size 720 1280`: the live
   extent and a 720p frame (on its 1344x768 field), against the same commands on Linux. `live_rates.py` speaks `AF_UNIX`,
   which Python has not here; the daemon itself listens on a named pipe.

## The second milestone: live mode in a game

- **Games on Windows present through D3D11 and D3D12, not Vulkan**, and the layer sees only
  Vulkan presents. For D3D9-11 titles — Tekken 7, Dead or Alive 5 — DXVK's DLLs in the game's
  folder put the game on Vulkan, as Proton does, and the layer attaches as it does on Linux. For
  D3D12, and for motion vectors and a frame before the interface, the planned OptiScaler route
  (`STATE.md` / `notes/archive/handoff/`) is the one.
- **The layer's POSIX parts**, all in `src/layer/nr_layer.c`: a pthread mutex (`pthread_mutex_*`,
  twenty-one uses — an `SRWLOCK`), the Unix socket to the daemon (`socket`, `connect`, `send` with
  `MSG_NOSIGNAL`, `recv`, `close` — TCP on `127.0.0.1` through Winsock, or a named pipe),
  `access` on the trigger file (`_access`), and one `open`/`read`/`write` pair. Then a Windows
  layer manifest, found through `VK_ADD_LAYER_PATH` or the registry
  (`HKCU\Software\Khronos\Vulkan\ImplicitLayers`), and `VK_LAYER_EXPORT` on the entry points.
- **The daemon**: Python has no `AF_UNIX` on Windows, so the same TCP or pipe transport on its
  side. `nr-ctl` and `nr-panel` talk through the settings file, the trigger and the daemon's
  log, and are portable once their paths leave `/tmp`.
- **The launchers** — `nr-photo`, `nr-toggle` — are bash; a Python or PowerShell one replaces
  them.

PR #3, an outside contributor's port of exactly this part — the layer's threads and transport, a
named pipe for the daemon, an MSVC build, deploy scripts — run on a B580, joined the main line on
2026-10-02.

**The first game on this machine is Mortal Kombat 11** (2026-10-02). It is 64-bit D3D11 and ran
through DXVK 3.1.1 with the layer from `build_win.bat` in live mode. At 1280x720 the daemon
answered every frame in 60 ms at render scale 0.35 and in 80 ms at 0.5. The game's own counter
showed 10 fps at 0.5. **Dead or Alive 5 Last Round** followed the same evening. It is 32-bit
D3D9, and ran with `work\nr_layer32.dll`, which `build_win.bat` now builds beside the 64-bit
layer. The daemon stays 64-bit, on the same kind of pipe.

To run a game with nothing installed or registered, as those tests did:

- put DXVK's DLLs for the game's API beside its executable: `x64\d3d11.dll` and `x64\dxgi.dll`
  for a 64-bit D3D11 game, `x32\d3d9.dll` for a 32-bit D3D9 one;
- put a copy of `src\layer\VkLayer_dlss_nr.json` in a folder of its own, its `library_path` the
  absolute path of `work\nr_layer.dll`. For a 32-bit game it is `work\nr_layer32.dll`, and
  `library_arch` is `"32"`;
- start the game from a shell with these set:
  - `VK_ADD_IMPLICIT_LAYER_PATH`: that folder;
  - `ENABLE_NR_LAYER=1`;
  - `NR_LAYER_LIVE=1`;
  - `NR_LAYER_SPAWN=1`;
  - `NR_LAYER_SOCKET=\\.\pipe\<name>`;
  - `NR_ROOT`: the checkout;
  - `NR_PYTHON`: the interpreter with NumPy.

**A Steam game that calls `SteamAPI_RestartAppIfNecessary` restarts itself through Steam when it
is started this way, and loses the environment.** The call need not be in the executable:
Dead or Alive 5's imports only `SteamAPI_Init`, and the Steam API library beside it restarted
the game all the same. The sign is DXVK's log, which then lands beside the game rather than in
`DXVK_LOG_PATH`. A `steam_appid.txt` holding the game's app id, beside the executable, keeps it
in place. The daemon the layer starts ends with the game, whose process id the layer hands it.
And a game in a Steam library that Proton also runs gets its folder back as it was: a DLL left
beside the executable is found there before Proton's own.

**A release's setup needs none of that: it puts a `vulkan-1.dll` beside the game**
(`src/layer/nr_vulkan_proxy.c`). Windows looks for `vulkan-1.dll` in the executable's folder
before System32, for a game's own import and for DXVK's `LoadLibrary` alike. The proxy reads
`dlss-nr\nr-env.txt`, and in the process of the executable named there, compared as a file and
not by its spelling, it sets those variables, records the launch for setup's status and lists
the folder the game was started in. All 265 of the loader's exports go on to System32's loader,
or to the game's own copy, set aside. `DISABLE_NR_PROXY=1` turns it off. On 2026-10-09 these
ran with NR, with nothing set in Steam: Mortal Kombat 11 and Dead or Alive 5 from Steam's Play
button, Mortal Kombat Komplete Edition from its own executable, and DOOM through Steam's
`DOOMx64.exe`, which starts `DOOMx64vk.exe`. Three things they showed:

- DXVK opens its first log before it loads `vulkan-1.dll`, so before `DXVK_LOG_PATH` is set,
  and in the folder the game was started in: Steam starts Mortal Kombat 11 in its root, above
  the executable. Remove NR deletes the DXVK logs written there since the installation.
- Once DXVK frees its first instance the proxy can be unloaded, and a later
  `LoadLibrary("vulkan-1.dll")` gets the loader of that name already in the process, System32's.
  So everything the proxy does, it does at its first load.
- A game that loads System32's loader by its path, or keeps its DLL search to System32, never
  loads the proxy. Setup's **Launch game** still starts such a game with the variables.

**Launch game passes the game's Steam launch options, because it starts the executable itself.**
The proxy gives the game NR's environment however it is started, but it cannot change which
graphics API the game picks, and some games choose that with a launch option. Aperture Desk Job
has `-VULKAN` in Steam's LaunchOptions for app 1902490; started without it, it opens in Direct3D
11 and loads `rendersystemdx11.dll`, so the layer — which hooks Vulkan — is never loaded and NR
does nothing, while the setup window still reports a successful launch. Setup therefore reads
the app's LaunchOptions from Steam's `localconfig.vdf` and appends the switches, after the
arguments Steam would pass and before the ones typed in the window. Only ordinary switches
(`-flag`, `+set x y`) are taken: a `%command%` wrapper is an earlier setup's own launch options
and is left alone. Anything unreadable means no arguments, never a refused launch, and the
launch record keeps what was added in `steam_arguments`.

**A game that runs as administrator gets the proxy and never the layer.** Windows' Vulkan
loader reads `VK_LAYER_PATH` and `VK_ADD_LAYER_PATH` through `loader_secure_getenv`, which in a
process at High integrity or above returns nothing (Vulkan-Loader's `is_high_integrity`); it
skips HKCU's layer keys then too, and reads `VK_INSTANCE_LAYERS` still, so the layer is asked for
and not found. That is every program with UAC off, and every game a launcher running as
administrator starts. The proxy records the game's integrity level in its launch record, and the
setup window says when the game runs elevated. vkcube through the proxy, from one folder: as the
user 437 frames in 20 s, the record at integrity 8192; as administrator the record at 12288, and
no daemon started. A tester's report from an Arc B580 (issue #12) fits it, the proxy's record and
no daemon log at all, though the cause is not confirmed there.

## Shipping it to someone without a compiler

Two scripts, and the split between them is the point:

- **`packaging\windows\deploy.bat --release <folder>`** runs here, on a machine with MSVC and the Vulkan
  SDK. It builds and assembles a distributable in a new or empty folder. The shared
  assembler requires the layer, `libxmx.dll`, `libnr_image.dll`, **`libnr_alloc.dll`**,
  the runtime shaders, startup probe and MLX-DLSS modules/tools before copying.
  The output contains neither the model weights nor NVIDIA's DLL. A build that already
  has the MLX-DLSS modules can use `--skip-weights`; users extract their own weights later.
- **`packaging\windows\setup.bat`** runs on the *other* machine, from inside that folder, with
  Python but no compiler. It finds the user's own `nvngx_dlssnr.dll` (beside the script, a
  `--dll` path, or a prompt), extracts the 649 tensors from it, installs the layer into the
  game folder under a name they choose, writes the manifest with an absolute `library_path`,
  and writes a launcher that sets `VK_LAYER_PATH`, `NR_LAYER_SPAWN`, the pipe name and
  `NR_ROOT`.

    packaging\windows\deploy.bat --release dist\dlss-nr-windows --dll X:\path\nvngx_dlssnr.dll

  then the user unpacks `dist\dlss-nr-windows` anywhere and runs `setup.bat`.

The weights stay in the release folder on the user's machine; the launcher points `NR_ROOT`
at it rather than copying 278 MB into the game. Nothing NVIDIA's is redistributed by either
script — the DLL is the user's, and the weights are derived from it locally.

The folder includes [a release quick start](RELEASE-QUICKSTART.md), licenses and
initial settings at render scale 0.4. Setup writes a launcher with release-local
settings, log and trigger paths; the effect starts off until the trigger is created.
This first release route is x64. The source setup above remains the route for x86 games.
