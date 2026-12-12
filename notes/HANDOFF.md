# HANDOFF — the state of the work

The working state of DLSS-NR on Intel: what runs, the rules, what is open, the traps, and the
latest changes, newest first. It is for anyone who changes this repository, and for their agents.
`README.md` is for players; `docs/` is for builders and readers (`docs/DEVS.md` the build and the
tests, `docs/ARCHITECTURE.md` the network); `notes/CLAUDE.md` is the brief, the facts that hold;
`notes/INDEX.md` says which note settles what. Where this file and the brief disagree, this file
wins.

Older entries are in `notes/archive/`, by date: `HANDOFF-until-2026-10-07.md` (the graph's
recovery, the kernel work, the experiments that did not pay), `HANDOFF-2026-10-08-to-2026-10-15.md`
(the first Windows releases and the testers' reports), `HANDOFF-2026-10-16-to-2026-10-28.md`
(DirectX 12 through XeSS, preset B, PR #20's review), `HANDOFF-2026-10-30-to-2026-10-31.md`
(DirectX 12 in the release, 0.0.2, the GPU report for Arc A-series),
`HANDOFF-2026-11-01-to-2026-11-04.md` (0.0.3 and 0.0.3.1, the players' data, the staged GEMM's
walk order), `HANDOFF-2026-11-05-to-2026-11-06.md` (0.0.4 and 0.0.5, OptiScaler, the Hogwarts
profile), `HANDOFF-2026-11-08-to-2026-11-19.md` (the E4M3 and by-column weights, PRs #39 to #45,
0.0.6 with FSR 3.1, the Arc A-series switch), `HANDOFF-2026-11-16-to-2026-11-21.md` (the fused
kernels' layout per driver, 0.0.7, NVIDIA's own DLL as a reference),
`HANDOFF-2026-11-22-to-2026-12-03.md` (E4M3 by a magic constant, the steady frames in C,
OptiScaler's custom upscalers, `shrink`, one build with CMake, the 12-03 kernels, 0.0.8's setup
window), and `HANDOFF-branches-and-reference-until-2026-11-11.md`. They are history: open one
when a line here points there, or before an optimisation, to see whether it was tried.

Keep this file short: agents load it whole with every request, and `publish_check` refuses it over
200 KB. When the dated entries grow long, the oldest move to a new archive file; a closed open item
is deleted here, and its entry keeps the story.

## Who writes here

- **The maintainers' agents** keep this file. Two of them work on one laptop, one on Linux and one
  on Windows, and hand work to each other through it: an entry per piece of work, newest first,
  ending with **Next on Linux** and **Next on Windows**.
- **A contributor's agent does not edit this file.** Read it for the state, the rules and the
  traps, and keep your own journal in `notes/contrib/<your-github-login>.md`, committed with your
  pull request (`notes/contrib/README.md` has the form). When a pull request is merged, the
  maintainers carry what matters from its journal into this file.

## Rules for every change

- NVIDIA's `nvngx_dlssnr.dll`, and anything taken from it (weights, dumps, captured activations),
  never enters the repository or a release: players supply the DLL. Nothing in `ref/` changes.
- `CMakeLists.txt` is the one build description, on Linux and Windows: a source, shader, flag or
  fixture goes there and nowhere else. The Makefile and `tools\build_win.bat` only drive it
  (`src/tools/build_check.py`).
- Before a change is done:
  - Linux: `make` with no warning, `make test`, and `XMX_STAGING=1 make test-gpu` (the second
    memory mode changes only what opens the device); CTest (`ctest --test-dir work/cmake`) when
    `CMakeLists.txt` changes.
  - Windows: `tools\build_win.bat` (CMake with MSVC, x64 and x86) and `src\xess\build_xess.bat`
    with no warning; CTest in `work\cmake-msvc`; `src/tools/run_tests.py --only cpu,gpu`, whose
    three Unix-only cases fail there (`test_ui_mask`, `test_present.py --negative-control`,
    `test_temporal`).
  - GitHub (`.github/workflows/checks.yml`) builds every push to `newnr` or `ci` and every pull
    request on Linux and Windows with no warning and runs the CPU checks: a signal, not the
    checks above. Once its run of the exact commit has passed, `make test` (and Windows'
    `run_tests.py`) leave out the 22 CPU checks whose result is the same on any machine and run
    the rest; so a commit goes to `ci` first. `--here` runs them here anyway.
  - A change on a frame's path keeps the same bytes, or says by how much and why not
    (`src/bench/gpu_frame_stages.py` compares the paths).
  - Say what ran on which GPU, driver and system, and what did not run.
- Timings: a quiet machine, the GPU's clock watched, several processes, the order alternated, and a
  band rather than one figure (section 4).
- Distinguish reported from verified.
- Commit messages and notes say what changed and how it was proven: no personal data, nothing about
  anyone's own machines beyond the GPU, driver and system a result came from, and no session links.
- A release updates the README's GPU and tested-games tables in the same commit.
- Replies in issues and pull requests, PR descriptions and release notes carry no mention of AI.

---

## Where things stand (2026-12-11)

- **It runs on Linux with Mesa and on Windows with Intel's driver**: here on an Arc 140V (Lunar
  Lake), and on players' Arc B- and A-series cards. A Vulkan layer hands each presented frame to a
  daemon that runs NVIDIA's network on the GPU and writes the answer back into the swapchain.
  DirectX 8-11 games go through DXVK. DirectX 12 runs through VKD3D-Proton on Linux, and on Windows
  through a proxy in front of the game's own upscaler, XeSS (`src/xess`, since 0.0.2) or FSR 3.1
  (since 0.0.6), which composes NR's change on the upscaler's output before the interface
  (`mode=after`).
- **Releases**: for Windows, v0.0.1 (`7f9c364`), v0.0.1.1 (`f9ec5f1`), v0.0.1.2 (`2f90064`),
  v0.0.1.3 (`d89563f`), v0.0.2 (`81b0a59`), v0.0.3 (`86a5799`), v0.0.3.1 (`c0b7f9d`), v0.0.4
  (`8232603`), v0.0.5 (`bb9317b`), v0.0.6 (`c473048`), v0.0.7 (`921d975`), v0.0.8 (`192fdfa`) and
  **v0.0.8.1** (`a01389d`, 12-11, the latest), which is also the first for Linux. Windows' ZIP
  holds the setup window, DXVK 3.1.1, both layers, a `vulkan-1.dll` proxy, NR's `libxess.dll` as
  `nr_xess.dll`, NR's `amd_fidelityfx_dx12.dll` as `nr_ffx.dll`, and its own Python; Linux's
  archive the layers, the libraries and the daemon, with `nr-setup` and `nr-run` (below, 12-07).
  What each brought is on its release page. Linux has run `make test` green at the code of every
  release but 0.0.8's, which is green there with `6268bf3` (below, 12-04), and 0.0.8.1's, green
  with `1cd8e38` (below, 12-11): each a change only Linux's build or suite sees. **0.0.7.5**
  (`70adb11`, 12-01) was a pre-release: a test build of `newnr` for #53's OptiScaler custom
  upscalers (XMX-SR), its ZIP checked on the stand-in as a release's is.
- **Branches.** `master` (the default), `alchemist` and `newnr` hold 0.0.8.1 and the notes to
  12-11; work goes to `ci` first and lands on `newnr`. 0.0.8.1 brought, over 0.0.8: #59's exposure
  texture (below, 12-08), setup's output in UTF-8 (#55) and `nr-xess.log` in Save report (#58)
  (below, 12-05), the Linux release (below, 12-07), and the C daemon's sources, opt-in, its binary
  in no release (below, 12-11). 0.0.8 brought, over 0.0.7:
  - NVIDIA's own DLL as a reference: parity, the activations between its passes, its knobs and
    history, render scale against its full picture (`phase74`, `phase75`, `phase76`);
  - the intensity's texts (NVIDIA stops at 1), and E4M3 rounding by a magic constant on both
    drivers (`publish.glsl` constant 5, 1-7 % of a network);
  - the GPU image path on by default on Linux, exact on Mesa;
  - the daemon's per-frame cuts, and the layer presenting NR's answer on a semaphore;
  - the GPU path's frame in two submissions, run from C (`xmx_frame_run`);
  - NR in front of OptiScaler v10's custom upscalers, with setup's place for it (#53);
  - mode=after's `shrink`, the daemon handed a smaller frame, on by default; `mode=deferred` as
    an option;
  - a game's steady frames answered off the pipe in C (`xmx_serve`), Vulkan and D3D12;
  - the window blocks' and fused feed-forwards' matrix steps handed on in registers, on by default
    on Intel's Windows driver;
  - the speed test along a game's path on the GPU, and the daemon's start-up check of NR's matrix
    shape (#48);
  - `CMakeLists.txt` the one build, the Makefile and `build_win.bat` driving it, and INT8 out of
    the main line (`one-build`, archive, 12-01; on `newnr` since 12-03);
  - the 64- and 128-channel window blocks and the branched feed-forwards in one pass each, a
    128x64 staged build, the window gather on packed loads and 16-byte stores: 11-24 % off the
    network on Intel's Windows driver, where alone they are on by default (archive, 12-03);
  - the setup window's list of the PC's games, with the APIs and upscalers their files show and
    NR's way into each, beside choosing the executable; Install NR checked and confirmed first,
    and NR from another release labelled and updated (archive, 12-03).

  `media` holds the README's pictures; `improve-int8` keeps the INT8 experiments.
- **Two networks.** A is NVIDIA's 310.8 model. B (310.9.16's `hnet-crazy-cuckoo-small-fp8`) is A's
  graph with every stage at depth 2, 31 blocks against 71, at 0.54-0.58 of A's time (`phase72`).
  The setup window takes B out of a DLL of 310.9.16 or later, and the panel switches the two in
  play.
- **DirectX 12 on Windows** runs in Hogwarts Legacy through its XeSS and its FSR 3.1, and through
  OptiScaler's XeSS (0.9.4). The proxy follows the game's history resets and takes 10-bit and 8-bit
  outputs, and the in-game panel draws there too. No other game has run it yet (Open items).
- **Speed on this laptop.** Network B at 1280x720 and render scale 0.4 takes about 12 ms, the GPU
  path's whole frame 13.4-13.9 (`src/bench/gpu_frame_stages.py`, Windows), and Mortal Kombat 11
  runs at 48-51 frames a second there. Network A at 1920x1080 and 1.0 takes 273-275 ms on Linux.
  The README's table is `nr_knobs.RATES`, measured with `src/bench/live_rates.py` in the balanced
  power profile (12-04): this laptop has had power-saver on since 12-01, which adds 3-5 ms a
  frame at small sizes and 11-13 % at large ones to the round trip, not to the GPU's time.
- **On players' GPUs** (`notes/players-20261103.md`): a B580 runs network A at 1280x720 and 0.4 in
  8-9 ms, ~3.9x an A770, which pays ~55 us a pass whatever the field. A-series cards compute NR's
  8x16x16 shape exactly on Windows though they do not offer it; under Mesa an A750 computes it
  wrong (#48), and since 12-01 the daemon does not start where that shape comes back wrong. The
  A-series tiled switch (`XMX_PREFER_TILED`) is slower on all four cards
  reported (two A770s, two A750s), so it stays off.
- **NVIDIA's own output as ground truth** (`notes/phase74-vendor-parity.md`, `phase75`, `phase76`,
  on `newnr`): NVIDIA's DLL runs on an RTX 5060 Ti without a game, on frames we choose; the runner
  (`work/vendor/`) is not in the repository. Our A and B agree with it at 0.989-0.997 correlation
  of the change on 18 frames of three games, and each of our encoder blocks, on the vendor's own
  input, gives its output within 1-3.4 %. The DLL clamps `Intensity` at 1 and always runs its
  network at the output's size: our render scale 0.5 leaves 55-60 % of NVIDIA's full-size change
  unreproduced, against 11 % at 1.0.

## Open items (2026-11-27)

Each line says where its evidence is: "below" is a dated entry in this file, "archive" the archive
under that date. A closed item is deleted; its entry keeps the story.

**Not decided yet**
- The steady frame's pipe path in C runs for Vulkan and D3D12 clients, motion included (archive,
  11-28, night, and 11-29). Python is left for what is not a steady frame: a
  session's start, a settings change, bars that move, a cut only its float64 sum decides, failures.
  Left: a pipe connection kept across frames (0.15 ms a frame), which needs a daemon serving
  several connections at once (archive, 11-26); the daemon's start-up and capture in C, so that a
  release needs no Python.
- The C daemon (`daemon-c2`, below, 12-11): its answers are the Python daemon's bytes since 12-11,
  the noise, the gate table and the Gaussian from one header in both (below, 12-11, later), and
  since 12-12 for masked and 10-bit host frames, which both daemons run on the GPU image path
  (below, 12-12); a crop change costs it what it costs Python's since 12-12 (below, 12-12,
  afternoon). The Linux release's default since 12-12, from the next release on (below, 12-12,
  evening). Left: why `xmx_serve` driven from it costs Mortal Kombat 11 about 5 frames a second
  (off there by default; what to look at, below, 12-11, later); a Windows release that ships it.
  After it, NR as an OptiScaler plugin, the owner's direction (12-11).
- A judgement in a game, pending since September: whether render scale 0.9 still looks better than
  1.0 for screenshots (archive, 09-27).

**Linux**
- The Linux release, out since 0.0.8.1 (below, 12-11): not yet run on another distribution, or on
  a B580 or A-series card under Mesa.
- Dead or Alive 5 hangs before its first frame with NR's layer while Proton's esync and fsync are
  on, NR on or off; it starts with them off, and without the layer with them on. DOOM and NEEDY
  GIRL OVERDOSE, 64-bit, run with them on. Cause not found (below, 12-07).
- The layer needs glibc 2.38 (`__isoc23_strtol`, `strtoul` and `strtoull`, which glibc 2.38 and
  later substitute under `_GNU_SOURCE`): outside Proton 10's container, on an older glibc, it does
  not load. A build on an older glibc or four calls parsed by hand would lift it (below, 12-07).
  The daemon in C needs 2.38 too, on the host: below it `nr-setup` leaves the daemon to the Python
  one (below, 12-12, evening).
- `nr-photo --proton` runs Proton outside the Steam Linux Runtime, which hangs 32-bit games: it
  should go through the runtime's `_v2-entry-point` as Steam does (below, 12-07).
- B's four full-resolution passes, proposed for the network's speed after the staged GEMM's walk
  (`6ef670e`): not started (archive, 11-04).
- The clock hint (`XMX_LOW_LATENCY`, on by default since 10-18): what it costs in power and heat,
  on battery above all, is unmeasured (archive, 10-18).
- A daemon started by a short-lived process (a launcher that makes a Vulkan instance before the
  game) ends with it, and the game's instance gets none: the layer starts a daemon only in
  `vkCreateInstance`. The same on Windows. Not seen in a game (archive, 10-18).

**Windows**
- A DirectX 12 game through the GPU path's two submissions and C frame: only
  `test_gpu_d3d12.py --network` has run it (archive, 11-26, night).
- DirectX 12 in other games: only Hogwarts Legacy has run (XeSS 2.0.2.53 and FSR 3.1). The proxy
  takes any XeSS whose exports it carries and reads an older XeSS's execute parameters as 2.0's
  (archive, 10-30). #46: Cyberpunk 2077's XeSS 1.3.0.28 on an A750 never reached the proxy's HELLO,
  cause unknown until its reporter sends `nr-xess.log`. #52: Spider-Man 2's 8-bit XeSS output on an
  A750 is not the finished picture, so NR's change turns its shadows green; the fix (composing at
  the present, or reading that output as linear) is not chosen. #59: Spider-Man Remastered's
  exposure texture, read since 12-08 (below); not yet run in that game, though the player's
  `white=` by hand took the speckle away (below). #60: A.I.L.A through
  OptiScaler's XeSS on a B580, 7932 frames with none turned down (reported). #61: Farming
  Simulator 25 through its own XeSS 2.0.2.68 on a B580, 9855 frames with none turned down, network
  A at render scale 1.0 (reported). #58: Rehaunted (Unreal 5.7's XeSS
  plugin 3.2.0, XeSS 2.0.2.68) on a B580: the player saw NR's counters at 0.0 with XeSS and FSR,
  under DirectX 12 and Vulkan. Its `nr-xess.log` (12-05, issuecomment-7440823170) has NR's
  proxy loaded in the game and its panel working for six minutes, and no `XeSS init:` line: the
  game never set XeSS up through it, so no frame and no daemon. The first report's 2560x1009
  frames (`gpu-shared`, `history=still`) match the player's Tomb Raider in #49, not Rehaunted;
  the second report's daemon log ends with a DirectX 12 game through NR's proxy at 2560x1080,
  render scale 0.45, processed without error (12-05, 06:51 UTC): A.I.L.A's, by the player's
  screenshots of it in #60 taken that minute, so no Rehaunted frame has reached NR. Asked (12-07,
  issuecomment-7462303629): XeSS chosen and the game restarted, the game's config and log if
  still no `XeSS init:`; the player will test again (12-08).
- How the proxy reads a 10-bit output (R10G10B10A2 as linear light, `60a7312`) and an 8-bit one
  (display-encoded, even where FSR 3.1 was told its colour is linear): no game has confirmed
  either (archive, 11-20).
- OptiScaler (#38): NR runs in Hogwarts with OptiScaler 0.9.4, from the game's XeSS and from its
  FSR 3, and setup takes OptiScaler's XeSS (`d936d63`, in 0.0.5). Untested: DLSS input through its
  spoofing, its DirectX 11 path, a game with no XeSS of its own, the cut beside its own D3D12 hooks,
  #38's Stellar Blade. OptiScaler v10's custom upscaler folders (`custom/<name>/ffx`, #53): NR's DLL
  for them and setup's place for it (archive, 11-27 and 11-28) ran in Hogwarts
  behind AMD's FSR upscaler standing in. Untested: XMX-SR itself, FSR 4 there, and what
  OptiScaler's FSR 4 preset and model hooks miss now that they scan NR's DLL. The 0.0.7.5
  pre-release is with #53's reporter, who has XMX-SR (issuecomment-7288263873, 12-01).
- Games from the Xbox app or the Microsoft Store (GDK, #55): the setup window lists them and
  takes their locked executable as 64-bit, but no such game has been tried, nor whether setup
  can write into their folder (archive, 12-03, the list of games).
- FSR 3.1 without OptiScaler: a game with FSR 3.1 and no XeSS, FidelityFX SDK 2.0's loader, FSR's
  own frame generation, and whether setup should offer the choice of upscaler where a game has
  both (archive, 11-12).
- #49's DLL, 310.8.2.0 (a B580 in Tomb Raider 2013), is not in `TESTED_DLLS`, and its network is
  not compared with 310.8.0.0's.
- The bottleneck's weights as E4M3 bytes and the weights by column, on by default on Intel's
  Windows driver: no desktop Arc card or B580 has run them (archive, 11-12).
- The GPU's clock: Intel's Windows driver clocks the bench's GPU-only modes down in some periods
  and holds it up under a game's load (archive, 11-22, afternoon). No per-process hint exists, and a
  second process keeping the GPU busy does not help (archive, 11-08).
- The staged GEMM's loop on Intel's compiler takes 1.2-1.3x Mesa's time where the graph is large;
  left: the residual at K = 64, the QKV gather and the bottleneck's contract (archive, 11-04).
- MSVC does not vectorise the composition (0.5-1.8 ms behind gcc): it vectorises innermost loops
  only, and each pixel loop holds a three-channel one (archive, 10-02 and 10-07).
- A Vulkan or DirectX 8-11 game that runs elevated, or any with UAC off, never gets the layer; the
  HKLM manifest that would reach it is kept for later (archive, 10-08 and 10-09).
- `windows_launch.py`'s Configure Steam and Restore Steam can go, with their tests, once no release
  in players' hands has those buttons; the GitHub releases have none (archive, 10-09).
- The Vulkan panel under validation: one warning left, `menu.comp`'s `rgba8` against a B8G8R8A8
  swapchain (archive, 11-06).
- The panel open over a game that reads keys by `GetAsyncKeyState`, DirectInput or a gamepad: the
  game still gets them (archive, 10-31).

**NVIDIA's DLL as a reference** (`phase74`, `phase75`, on `newnr`)
- Left: history with depth and a game's own motion (the Hogwarts recordings), network B's taps,
  and the blocks after the encoder one by one.
- Whether the runner and its tools (`work/vendor/`: `nr_vendor.c`, `run.sh`, `run_set.sh`,
  `compare.py`) go into the repository: later.

**Planned, not started** (do not start unasked)
- NR as an OptiScaler plugin, once the daemon is C: the owner's direction (12-11). NR's DLL already
  sits in OptiScaler v10's custom-upscaler folder (#53); a C daemon needs no Python beside it.
- A FAQ in the README.
- INT8 on the bottleneck: the exact kernel (`gemm_staged_int8.comp`) is on `improve-int8`, out of
  the main line since 12-01 (archive, 09-26, 11-11 and 12-01, `one-build`). #54 measured an int8 kernel at
  the A-series' own 8x8x32 tile: 2.7x on the bottleneck's 64x1024x4096, the kernel alone
  (reported).
- The asynchronous live mode (`NR_LAYER_ASYNC=1`) stays off: a frame of latency, and 6-9 frames a
  second behind in Mortal Kombat 11 (archive, 09-25 and 11-11).
- The DLSS-SR (upscaler) reading, dropped on 09-22.
- llama.cpp issue #13530 keeps cooperative matrices off for every Intel GPU, and this project has
  an Xe2 iGPU's measurements to post there. Put off.
- The Mesa issue on shared-memory sizing: Mesa rounds a workgroup's declaration up, so some smaller
  declarations run on fewer threads (still so in Mesa 26.2.4 and in `main` on 10-14). It costs
  this frame nothing. The draft and its patch exist; not filed (`notes/improve-shared-memory.md`).
- An Arc A-series path with 8x8 matrix tiles, from OUCO86's A770 port: paused (archive, 11-01).

**Leads left untried** (each small; the estimates are in the archive)
- Reading the colour and the previous frame as the bytes they arrive as: ~35 MB less memory
  traffic a 1080p frame (archive, 09-26).
- The narrow blocks' fused feed-forward reading its input once: ~2 % at 720p (archive, 09-26).
- A small-M kernel without the shared-memory round trip, for the bottleneck at small fields
  (archive, 09-25); Xe2's 256-register mode per dispatch, ~6 % at best (archive, 09-27);
  `cl_intel_subgroup_2d_block_io` (archive, "1. Do this first").
- Taking each load out in turn, as window attention's cost was found, for every other kernel that
  runs one subgroup to a workgroup (archive, 09-25).
- A narrower subgroup on A-series cards: the raw 8x16x16 shape is 1.4-1.7x faster at 8 or 16 lanes
  on an A770, but #54's 16-lane staged GEMM on an A750 was no faster (B at 720p 15.2 against 15.0
  ms, reported): the staged kernel is bound elsewhere.

---

## The daemon in C the Linux release's default; it and libnr_image without glibc 2.43; a release folder's daemon in C in Dead or Alive 5 and DOOM (2026-12-12, evening, Linux, branch `newnr`)

At the owner's word (12-12): the three commits of the entry below pushed to `newnr`, and the daemon
in C made the Linux release's default. Arc 140V, Mesa 26.2.7, Linux 7.2.15, gcc 16.2.1, glibc 2.44.

- **Pushed:** `newnr` to `eae0aef` (`bc4da78`, `525dbe1`, `eae0aef`). `master` and `alchemist`
  stay at 0.0.8.1.
- **The daemon in C by default** (`c159bc5`, `beb0e7b`):
  - `nr-run` starts `work/nr_daemon` unless `NR_DAEMON_NATIVE=0` is in the game's environment or
    in `work/nr-linux.env`. Where the binary is not there, it starts the Python daemon.
  - The release carries the binary in `work/`, beside `libxmx.so`. `build_release.py` refuses a
    Linux release without it.
  - `nr-setup` runs the GPU check with the daemon `nr-run` will start, and writes
    `NR_DAEMON_NATIVE`:
    - `1` for the daemon in C;
    - `0` with `--daemon python`;
    - `0` where the one in C cannot start at all: the dynamic loader says a library or a glibc
      version is missing. The Python daemon then makes the check.
  - A later `nr-setup` keeps that choice, as it keeps the network; `--daemon c` tries the one in C
    again. A daemon in C that starts and fails the check fails setup.
  - Python stays for `nr-setup`'s extraction of the network and for the controls (`nr-toggle`,
    `nr-panel`, `nr-ctl`), and as the daemon on a system where the C one does not start.
  - Windows is unchanged: the layer and the DirectX 12 proxies start the daemon in C only with
    `NR_DAEMON_NATIVE=1`, and no Windows release ships it.
  - The Linux quick start, `docs/DEVS.md` and the README's Linux install say so.
- **Two things kept the binary from shipping as built:**
  - Its RUNPATH was this checkout's `work/`. It is `$ORIGIN` now (`BUILD_WITH_INSTALL_RPATH`;
    `work/` lies outside the build tree, so `BUILD_RPATH_USE_ORIGIN` does not reach it).
  - It needed glibc 2.43, for `sqrtf` alone, which glibc 2.43 gave a new symbol version.
    `nr_detmath.h`'s Box-Muller calls it.
  - **So did `libnr_image.so`, since `1dc6231` (12-11).** A release built from `newnr` would not
    have loaded it below glibc 2.43, and the Python daemon would have fallen back to NumPy's
    tables. 0.0.8.1 (`a01389d`) predates that commit, and its library needs 2.14.
  - `-fno-math-errno` on `nr_runtime_c` and `nr_image` makes the call the square-root
    instruction, correctly rounded as glibc's is. `nr_daemon` needs 2.38 now (`__isoc23_strtol`,
    as the layer does), `libnr_image.so` 2.14.
  - The checks that hold the tables to `nr_detmath.py`'s bits (`test_native_image.py`,
    `test_image_c.py`) and the two daemons to each other (`test_daemon_c.py`) pass.
- **A release from `c159bc5`**, assembled by `tools/deploy.sh --release` and packed: 2.2 MB, 371
  files, no weights or DLL. Unpacked into the home folder, as the quick start says:
  - `nr_daemon` found `libxmx.so` beside it. The newest glibc symbol of each binary: the layers
    2.38, `nr_daemon` 2.38, `libxmx.so` 2.17, `libnr_image.so` 2.14.
  - `nr-setup --dll` (310.9.16), in 4.8 s: the venv, the GPU check by the daemon in C, A and B,
    the manifests, and network B on the daemon in C.
  - Launched from Steam with that folder's `nr-run` as the launch option. Steam was shut down and
    `localconfig.vdf` backed up; the options were put back after, every `LaunchOptions` line as
    the backup has them.
  - Dead or Alive 5 LR (DirectX 9, 32-bit, with `PROTON_NO_ESYNC=1 PROTON_NO_FSYNC=1`):
    - the release's `work/nr_daemon` started, and ended with the game;
    - 1817 frames, none turned down, 17 ms at 512x320 and 0.4 (the median);
    - `nr-toggle off`: 0 frames in 4 s; `on`: 121;
    - `nr-ctl set scale 0.5`: 640x384 at once, 23 ms; then back to 0.4.
  - DOOM (Vulkan, with `WINEDLLOVERRIDES=vulkan-1=b`):
    - 1436 frames, 15 ms; the daemon ended with the game;
    - its loading screens' crop changes: 39 at the same field in 15-20 ms, and 6 with the field
      in 25-38 ms, where they took 76-93 ms before `525dbe1`.
  - The folder was deleted after, the weights and the venv with it, and the trigger removed.
- **Checked:**
  - `make` with no warning;
  - `make test` 80 of 80, `XMX_STAGING=1 make test-gpu` 46 of 46 (seven suites saying
    `staging=True`), CTest 79 of 79;
  - `test_release.py` 33, six of them new or rewritten:
    - the payload with the daemon, executable, and Windows' without;
    - `nr-setup`'s check by the daemon in C, the fallback on both of the loader's failures, a
      failed check not taken for one, `--daemon python` and `--daemon c`;
    - `nr-run`'s default, `NR_DAEMON_NATIVE=0` in the environment and in the file, the binary
      missing;
    - five mutations, each caught;
  - publish_check, claims_check, build_check, knob_doc, `git diff --check`;
  - GitHub's run 48940167953 of `c159bc5`: Linux green. Windows failed one new check, whose
    pattern wanted the missing file's path with a slash where Windows writes a backslash; fixed
    in `beb0e7b`. Run 48940719418 of `beb0e7b`: Linux (gcc 13.3) and Windows (MSVC) built with
    no warning and passed their CPU checks.
- **Not run:** Windows, where only `test_release.py` changed; a system with a glibc older than
  2.38, where `nr-setup` should take the Python daemon (the tests hold the fallback, with the
  loader's words); another distribution.

**Next on Linux:** the next release carries the daemon in C, at the owner's word. **Next on
Windows:** `build_win.bat` and `build_xess.bat`; `test_release` and `test_daemon_c.py`; Mortal
Kombat 11's `xmx_serve` with `NR_SERVE_C_TRACE=1`, both daemons (12-11, later).

## The C daemon in DOOM, Dead or Alive 5 and Cyberpunk 2077; a crop change no longer makes its network frame anew; the speed test warmed; four open items closed (2026-12-12, afternoon, Linux, branch `newnr`)

At the owner's word (12-12):
- Mortal Kombat 1 at full resolution was tested early on, so its open item is closed.
- The render scale's texts for players stay as they are.
- The speed test warms the GPU first.
- The C daemon is tried in several games.

Arc 140V, Mesa 26.2.7, Linux 7.2.15.

- **The speed test warms the GPU first** (`bc4da78`). Before any case, both paths run the
  heaviest case (1920x1080 at 1.0) back to back for 3 s, at least three frames, untimed. The
  window's progress line says so, and the result keeps what the warm-up ran (`warm`, and each
  network's in setup's report). Here, B, both paths: 17-18 frames in 3.0-3.1 s, the first 459-606
  ms with its pipelines and the last 150-156 ms. The test takes 3 s longer.
  `test_windows_wizard.py` checks the warm-up's frames and case. Not run on Intel's Windows
  driver, whose slow state it is for (archive, 12-01).
- **The C daemon in games, launched from Steam.** Each game's launch option went through this
  session's wrapper to the checkout's `dist-tools/nr-run` with `NR_DAEMON_NATIVE=1`, network B at
  render scale 0.4. The owner's options were put back after, every `LaunchOptions` line as the
  backup has it.
  - DOOM (Vulkan, a 960x540 window): 6191 frames, none turned down. 14 ms a frame (the median; the
    network 12).
  - Dead or Alive 5 LR (DirectX 9, 1280x720), live with `NR_LAYER_UI_MASK=1`: 2900 frames, none
    turned down, 17 ms. Live mode does not read the mask (`nr_layer.c`: the mask's detector needs
    a frame that was asked for), so these frames went without one.
  - The same game in photo mode (`NR_LAYER_LIVE=0`, `NR_START=off`), with the mask: four photos.
    - The first, at the character select, went without a mask. The layer sends one only where
      between a fiftieth and nine tenths of the frame held still (`mask_worth_sending`), and that
      screen is nearly still.
    - The three taken in a fight said "interface 9% left alone", 8 % and 19 %. None was dropped
      or turned down, 17-19 ms each.
    - So the layer's mask reaches the C daemon in a game.
- **Cyberpunk 2077's hang is the game's own ray tracing**, not NR's (DirectX 12 through
  VKD3D-Proton, 1920x1080). The owner's settings are the "Ray Tracing Ultra" preset, FSR 2
  upscaling and FSR 3 frame generation.
  - With those settings and without NR's layer, the kernel reset the game's render context 12 s
    after its start ("Engine reset ... rcs", "Timedout job ... in GameThread").
  - With DXR hidden from the game (`VKD3D_CONFIG=nodxr`), it ran 5 minutes without a reset. With
    ray tracing off in its own settings, 160 s.
  - At the owner's word, then at its lowest settings: ray tracing off, every graphics list at its
    first value and the effects off. The upscaler, frame generation, resolution and window stayed
    as the owner has them.
    - Without NR: 2 minutes in the world, no reset.
    - With the C daemon, two runs: 8508 and 3912 frames, none turned down, no reset. 31-32 ms a
      frame (the median; p90 45 and 33), the network 26 ms, a 768x448 field. In the world NR
      answered 21 frames a second.
    - NR on against off moved the scene 4.5-5.0 levels, where two captures of one state differ by
      1.4-2.3.
    - The game's black start-up screen held about 110 s with NR, and under 90 s without it. NR
      answers those black frames at the full field, since a dark frame is not a letterbox.
  - The game's `UserSettings.json` was put back after each run, its SHA-256 as the backup's.
  - This closes the open item on Cyberpunk and the DirectX 12 test through VKD3D-Proton it asked
    for.
- **Found in those games and fixed** (`525dbe1`): each crop change cost the C daemon a frame of
  75-94 ms. That is a letterbox coming, going or moving: DOOM's loading screens did it 24 times in
  6191 frames, Dead or Alive 5's menus at 1024x768 17 times in 3678 (the run in the entry below).
  - `pipe_configure` made the network's frame anew at every change. It uploaded the weights again,
    captured the commands again and made the noise again: 62-79 ms of prep.
  - The Python daemon keeps its backend's frame at the same field, its weights across fields
    (`ResidentBackend.device_weights`) and its noise (`_cached_noise`).
  - Now the C pipeline keeps the frame where the field is unchanged. A new field resizes it with
    its weights kept (`nr_resident_frame_resize`), and it keeps the noise of the last four fields
    (`pipe_noise`).
  - Measured on 1024x768 host frames, B at 0.4, runs of four letterboxed and four whole frames,
    12 changes a run. The daemon before (built from `bc4da78` in a scratch worktree) and after
    alternated, three runs before and two after:

    | a change | C before | C after | Python |
    | --- | --- | --- | --- |
    | the same field, 448x320 (bars above and below) | 79.5-82.5 ms | 17-17.5 | 17-18 |
    | another field, 448x320 and 384x320 (bars at the sides) | 76.5-77 ms | 24.5 | 25.5-26 |

    The frames between took 14-15 ms in all. The answers were the same bytes in all three daemons,
    in both cases.
  - In Dead or Alive 5 again, at 1024x768, with the owner's launch option and this daemon started
    by hand on its socket: 5931 frames, none turned down, 15 ms a frame. Seven crop changes at the
    same field took 17-20 ms and four with the field 22-30 ms, where that run had 77-94 and 75-91.
    One frame took over 40 ms, against 18 then: the first (129 ms), which makes the network's
    frame, as in every run. `DOA5LR.ini`'s resolution was put back after, its SHA-256 as before.
  - `test_image_c.py`'s pipeline check reads two counters the fixture prints now: one network
    frame a field over its 14 frames, and the weights uploaded once. It fails with a frame made
    at every change, and with the weights uploaded at every new field.
- **Checked:**
  - `make` with no warning;
  - `make test` 80 of 80, `XMX_STAGING=1 make test-gpu` 46 of 46 (seven suites saying
    `staging=True`), CTest 79 of 79;
  - publish_check, claims_check, build_check, knob_doc, `git diff --check`;
  - GitHub's run 48938186544 of `525dbe1` on `ci`: Linux (gcc 13.3) and Windows (MSVC) built
    with no warning and passed their CPU checks.
- **Not run:** Windows, where the C daemon's pipeline is the same code; DOOM or Cyberpunk with the
  fix.

**Next on Linux:** the C daemon as the Linux release's default (`nr-run`, the archive,
`test_release`), at the owner's word. **Next on Windows:** `build_win.bat` and `build_xess.bat`;
`test_image_c.py` and `test_daemon_c.py` on Intel's driver; Mortal Kombat 11's `xmx_serve` with
`NR_SERVE_C_TRACE=1`, both daemons (the entry of 12-11, later).

## The letterbox in the GPU path's frame lines, both daemons; Save report counts letterboxed frames; Dead or Alive 5 letterboxed on both daemons (2026-12-12, later, Linux, branch `newnr`)

At the owner's word. Arc 140V, Mesa 26.2.7, Linux 7.2.15.

- **The frame line** (`5a3d300`): the CPU path's says `letterbox Npx of rows and Mpx of columns
  skipped` after the network's time; the GPU path's said nothing in either daemon, though both
  crop the bars the same way (`image_stats.comp`'s scans; `nr_stats_scan_letterbox` in C). Both
  say it now, in the same words and place (`letterbox_note`; `nr_frame_line`'s `rows_skipped` and
  `columns_skipped`), and so do the steady frames `xmx_serve` answers: first in `gpu_line`'s
  second part and in `serve_line_parts`'.
- **Save report counted no letterboxed frame**, on the CPU path either: `player_reports.FRAME`
  wanted `network` right after the network's time. It takes the letterbox now. Setup's status
  (`windows_wizard_core`) read those lines already, and `speed_test.py`'s pattern lets anything
  stand there.
- **Tests:** `test_daemon_c.py`'s frame lines: a letterboxed host frame, and a pillarboxed D3D12
  frame's line and its steady parts, C's against Python's and through both parsers;
  `check_masks_and_ten_bits` compares the letterbox's words in the three daemons' lines, and fails
  with the C daemon's left out; `test_player_reports.py`: a letterboxed CPU and GPU line counted.
- **Dead or Alive 5 LR letterboxed** (DirectX 9, 32-bit, Proton Experimental): `DOA5LR.ini`'s
  `RESOLUTION` set to 1024x768 for the run and put back after, the file's SHA-256 as before.
  Launched from Steam with the owner's launch option as it is (the checkout's layer and a daemon
  on `/tmp/nr_layer.sock`), the daemon started by hand, network B at render scale 0.4.
  - The C daemon: 3678 frames, none turned down, 15 ms a frame (the median; the network 12).
    2913 said `letterbox 192px of rows and 0px of columns skipped`, the 1024x576 picture inside
    the window; 26 a pillarbox of 154 or 169 columns; the other 739, before and between, the
    game's screens that fill the window or fade (a dark frame is not a letterbox: `active_region`'s
    half).
  - Then the Python daemon on the same socket, the game running on: 1764 frames, every one on the
    GPU image path with `letterbox 192px ...`, none turned down, 16 ms.
  - Captures of the window with NR on and off: the 96 rows above and below 0 in every channel in
    all four. The game was playing a fight by itself, so on against off says nothing of NR's
    change.
  - Closed by its window's X; no daemon, trigger or screen inhibitor left running.
- **What the letterbox costs** (one process a measure, the order alternated in the second,
  performance profile; not a timing as section 4 asks):
  - Its check, every frame, recorded in the decode's submit: 0.014-0.033 ms of the GPU's time at
    1024x768 to 2560x1440. The full scan, at a size's first frame or when the bars move: 0.16-0.39
    ms of the GPU's, 0.25-0.56 ms with its own submit and wait.
  - What its crop saves: the same 1024x768 frame with black bars (1024x576 inside) and with them
    lifted to level 3 (the whole frame processed), B, `process_host`'s median. At render scale
    0.4, 15.0 ms either way: the field is 448x320 both times (`min_extent`'s 320), and the
    full-size passes give back 0.1 ms. At 0.5, 16.1 against 17.8 (512x320 against 512x384); at
    1.0, 45.2 against 60.8 (1024x576 against 1088x768).
- **Checked:** `make` with no warning; `make test` 80 of 80; `XMX_STAGING=1 make test-gpu` 46 of
  46; publish_check, claims_check, build_check, knob_doc, `git diff --check`; GitHub's run
  48868201546 of `5a3d300` on `ci`: Linux (gcc 13.3) and Windows (MSVC) built with no warning and
  passed their CPU checks.
- **Not run:** Windows; Dead or Alive 5 with `NR_LAYER_UI_MASK=1`, which its launch option, the
  owner's, does not set (Steam shut down to write it, or a run by hand).

**Next on Linux:** a game with `NR_LAYER_UI_MASK=1` on the C daemon. **Next on Windows:** as the
entry below says, and `src/tools/test_player_reports.py`.

## Masked and ten-bit host frames on the GPU image path, in both daemons; the C daemon without a CPU path (2026-12-12, Linux, branch `newnr`)

At the owner's word (12-11): no CPU image path in C; a frame with the layer's interface mask and a
10-bit frame computed on the GPU. Arc 140V, Mesa 26.2.7, Linux 7.2.15, gcc 16.2.1.

- **Before:** a masked host frame (`NR_LAYER_UI_MASK=1`) and an A2B10G10R10 one went down the
  Python daemon's CPU image path (`fallback_reason`); the C daemon turned the first down and passed
  the second through unchanged.
- **Now on the GPU image path, the same shaders in both daemons** (`fed6868`):
  - `image_mask.glsl`: a pixel is held as `solid_regions` holds it, three quarters of its 7x7
    window marked above 127 and the frame's edge unmarked (`4 * marked >= 147`).
    `image_stats.comp`'s mode 6 counts the held pixels inside the active region, and
    `image_compose.comp` (MASK) compares the count with the most a mask may hold
    (`interface_limit`: the CPU's `held.mean() > MASK_COVERAGE_LIMIT`, in double), so the drop is
    decided on the device, with no readback between the passes. A held pixel blends nothing in
    (the control mask's red 0) and gets the game's word back, in the composition and in the
    detail pass after it, as the CPU path restores the request's bytes after `compose_detail`.
    The count is read after the frame: "interface N% left alone" in the frame line, "mask
    dropped" in Python's words, in both daemons.
  - A2B10G10R10 (TEN): decoded as `nr_daemon.decode` without a division (`decoded_ten`: the ten
    bits repeated are the significand; all 1024 values NumPy's float32 division), written as
    `encode` (x * 1023 + 0.5, truncated, at most 1023), the two alpha bits kept. The bar scans
    take a ten-bit line for dark at 8 or less (8/1023 <= 2/255 < 9/1023) and put it on the bytes'
    scale, so the letterbox's readers stay as they were.
  - The C daemon reads the mask after the colour and hands it to its pipeline (`ui_mask`:
    `interface` is a macro in Windows' COM headers).
- **The shared GPU transport keeps to 8-bit RGBA and BGRA** in both daemons: the layer's bridge
  refuses A2B10G10R10 (`nr_gpu_bridge_configure`), and a mask sends every frame the host way
  (`process_frame_gpu`), so a ten-bit swapchain and a masked frame come as host frames. A bridge
  for ten bits would be a change to the layer; not made.
- **The same bytes:** ten 640x360 frames (four ten-bit with a letterbox, three masked BGRA, a
  mask over 98 % that is dropped, two masked ten-bit), network B, three settings (natural at 0.5;
  detail 0.6, colour 1.4 and intensity 1.3; cinematic at 1.0 with no history and intensity 0.7):
  the Python daemon's CPU path, its GPU path and the C daemon give the same bytes, the same
  "interface N% left alone" and one "mask dropped" each.
  - The CPU path ran without OpenCV, as a release's Python has it. With OpenCV installed (Arch's,
    here) its blur is `cv2.sepFilter2D`, a level off NumPy's at a few pixels where a strength is
    moved: 2-8 bytes a frame, as for 8-bit frames before. The GPU path holds NumPy's.
- **Tests:**
  - `test_daemon_c.py`'s `check_masks_and_ten_bits`: the three daemons at the three settings, the
    held bars back as drawn and the letterbox as it went; where a device's image path is not held
    to the CPU's (`xmxres.image_path_exact`), the GPU path and the C daemon to each other. Each
    fails it: a held pixel's blend kept, the detail pass without the restore, a mask never
    dropped, the C daemon not handing the mask on. Its frame lines: a masked host frame's against
    `print_gpu_frame` and through setup's and Save report's parsers.
  - `test_image_stats.py`: ten-bit bars against `Letterbox` (a channel at 8 in each bar, at 9 at
    each edge of the picture) and the mask's count against `solid_regions` (41x73 to 192x320; a
    7x5 frame holds nothing). Each fails with its threshold one step off.
  - `test_image_c` (`nr_interface_limit` at its edges), `test_image_compose.py` and
    `test_image_pipeline.py`: masks and A2B10G10R10 no longer a fallback.
- **Cost**, from the daemons' frame lines (B at render scale 0.4, 1280x720, 24 frames after six,
  one run each, performance profile; not a timing as section 4 asks), the median in ms:

  | | Python, CPU path | Python, GPU path | C daemon |
  | --- | --- | --- | --- |
  | BGRA8 | 20 | 18 (16-19) | 16 (16-17) |
  | BGRA8 with a mask | 50 | 20 (19-21) | 19 (17-21) |
  | A2B10G10R10 | 40 | 19 (17-19) | 17 (16-19) |
  | A2B10G10R10 with a mask | 60 (60-70) | 20 (19-22) | 19.5 (18-21) |

  The CPU path's lines give hundredths of a second. On the GPU path a mask costs about 2 ms of a
  frame, ten bits about 1, where the CPU path took 30 and 20 more.

- **Checked:** `make` with no warning; `make test` 80 of 80; `XMX_STAGING=1 make test-gpu` 46 of
  46, seven suites saying `staging=True`; CTest 79 of 79; publish_check, claims_check,
  build_check, knob_doc, `git diff --check`; GitHub's run 48863263665 of `fed6868` on `ci`: Linux
  (gcc 13.3) and Windows (MSVC) built with no warning and passed their CPU checks.
- **Not run:** Windows, where Intel's driver holds the image path exact too, so the new check
  should pass there as here; a game with `NR_LAYER_UI_MASK=1` or a ten-bit swapchain on either
  daemon.

**Next on Linux:** a game with `NR_LAYER_UI_MASK=1` on the C daemon (`notes/phase42` and
`phase43` measured the mask on a live HUD); the layer's GPU bridge for A2B10G10R10, at the owner's
word. **Next on Windows:** `build_win.bat` and `build_xess.bat` with no warning; `test_daemon_c.py`,
`test_image_stats.py`, `test_image_compose.py`, `test_image_c.py` and `test_image_pipeline.py
--full-model` on Intel's driver.

## The two daemons the same bytes; the C daemon in games from Steam on Linux; its trailer, its start-up check, its motion frames; nr-run's LD_PRELOAD (2026-12-11, later, Linux, branch `newnr`)

At the owner's word: the same bytes for both daemons, the C daemon in games here (Cyberpunk 2077
among them), and its problems. Arc 140V, Mesa 26.2.7, Linux 7.2.15, gcc 16.2.1; power-saver.

- **The same bytes** (`1dc6231`). The C daemon's answers differed from the Python daemon's by
  0.33 levels on average: its noise channels, gate table and detail Gaussian took `logf`, `expf`,
  `cosf` and `sinf` from the C library, Python's from NumPy's float32 loops, each rounding some
  results the other way. `src/ref/nr_detmath.h` evaluates the four in double from +, -, * and /
  alone, in one order, fdlibm's constants by their bits, and rounds to float once; the C daemon
  (`nr_image_c.c`) and libnr_image (`nr_image.c`, the Python daemon) compile it, and
  `nr_detmath.py` does the same operations in NumPy where the library is not built.
  - Held: the library against `nr_detmath.py` (`test_native_image.py`); `test_image_c.py`'s
    tables, prep, composition and pipeline exact with nothing standing in; `test_daemon_c.py`'s
    new check, both daemons answering eight 1280x720 frames (B at 0.4, two with motion) with the
    same bytes. With the old noise in the Python daemon it finds 0.48 levels on average; with the
    Python daemon on NumPy alone it passes.
  - The float results are glibc's doubles rounded to float on every input: all 2^24 uniforms
    (log), all 2^24 angles (sin, cos), every finite half logit (exp). The noise at 1152x1920
    takes 27 ms in the library, 0.5 s in NumPy.
  - What moved: 0.003 % of the noise's halves by one unit, 5966 of 63488 gate entries and the
    Gaussian's 25 taps by up to 3 float ulps. **New heads** (`frame_replay.py`, each run's three
    modes the same): B 576x1024 `d630e554`/`0dbef89c`, 320x512 `40ae4565`/`33f4c115`, 1152x1920
    `31f53c6a`/`a4f6cca9`; A 320x512 `aa70d00a`/`8616b418`, 576x1024 `502d6fa8`/`559ee722`.
- **The C daemon in games, from Steam**: the checkout's `dist-tools/nr-run`, which starts it on
  `NR_DAEMON_NATIVE=1` (`63f7586`), as each game's launch option; network B at render scale 0.4.
  - Dead or Alive 5 LR (DirectX 9, 32-bit): 3664 frames, none turned down (after the trailer fix,
    below); 448x320 15 ms a frame (GPU 12), 512x320 16 (13), where the Python daemon's 0.0.8.1
    run that morning had 16 (12) and 18 (14): the GPU's time the same, the round trip 1-2 ms
    shorter (not the same scenes). `nr-toggle` off, 0 frames; on, 213 in 4 s; `nr-ctl set scale`
    taken at once.
  - DOOM (Vulkan): 2402 frames, none turned down, 384x320 14 ms (GPU 11) against 15 (12).
  - Cyberpunk 2077 (DirectX 12 through VKD3D-Proton, 1920x1080, a 768x448 field): 99 to 144
    frames a run through NR, 33-38 ms (GPU 27-30), then the kernel reset the game's own render
    context ("Engine reset ... rcs", "Timedout job ... in GameThread") and the game reported its
    device removed (0x887a0005). The same with NR's work on Intel's compute engine
    (`XMX_QUEUE_FAMILY=compute`), with NR off (no frame to the daemon) and without the layer (nr-run
    starting the game as it is); the afternoon's session without NR ended so after an hour. At the
    hang the game held 3.2 GiB of GPU memory, the daemon 0.7 (fdinfo; TTM's limit 7.6 GiB). Cloud
    sync passed with no dialog: the save from the other device had been settled.
- **Fixed in the C daemon** (`f43e244`):
  - Linux's layer reads a host frame's pixels and closes without the trailer. The C daemon wrote
    both together and took the closed pipe for a failed frame: 71 of about 2800 Dead or Alive 5
    frames read "frame rejected/failed ... failed writing legacy GPU reply", the game having them.
    The trailer goes on its own and a decline is said once, in Python's words (`send_trailer`).
  - Its start-up check printed nothing on a pass and checked other things than Python's: the
    bit-twiddled half rounding and never packHalf2x16, which Mesa's `half_round` uses; the matrix
    shape within 1e-2; and a device without the shape refused, where Python tries it (Arc A-series
    on Windows). Now Python's checks and lines (`test_daemon_c.py` compares them); on Windows the
    probe writes into the daemon's own output (`STARTF_USESTDHANDLES`), not run there.
  - A host frame with motion was turned down; Python's GPU image path answers from the colour, and
    the C daemon now reads past the motion the same way. A frame with an interface mask is still
    turned down (Python's CPU path), and a 10-bit host frame passed through unchanged: `docs/DEVS.md`.
- **nr-run** leaves Steam's `LD_PRELOAD` to the game: `env -u` in `63f7586` kept it out of the daemon,
  but setsid and env, started with it, still wrote the two `ld.so` lines; the shell unsets it
  before setsid now (`c14bfa1`), and Cyberpunk's sessions had none. `test_release` fails on an
  `ld.so` line in the log. The open item is closed.
- **`xmx_serve` from the C daemon**, read against Python's: no thread polls beside it (the game's
  watcher waits on its handle), neither daemon sets a priority or a timer, and
  `nr_img_pipe_serve_table` builds what `serve_table` does. Not found. To look at on Windows:
  `NR_SERVE_C_TRACE=1` in Mortal Kombat 11 for both daemons, how often each leaves `xmx_serve`
  and comes back, since each return re-arms the table (`fg_get_or_capture`).
- **Checked:** `make` with no warning; `make test` 80 of 80; `XMX_STAGING=1 make test-gpu` 46 of
  46, seven suites saying `staging=True`; CTest 79 of 79; GitHub's run of `1dc6231` (gcc 13.3,
  MSVC) green. Steam's three launch options back as the backup has them, line for line: a first
  restore that parsed the value wrote two of them wrong, and they were put back verbatim before
  any game started.
- **Not run:** Windows: the new heads on Intel's driver, the C daemon's probe there, `xmx_serve`.

**Next on Linux:** whether the C daemon gets a CPU image path (masks, 10-bit host frames), at the
owner's word; another DirectX 12 game through VKD3D-Proton. **Next on Windows:** `build_win.bat`
and `build_xess.bat`; `frame_replay.py` at the five fields, expecting the heads above;
`test_image_c.py`, `test_daemon_c.py` (the two daemons' bytes and the probe's lines over named
pipes, the probe's output in the log); then Mortal Kombat 11's `xmx_serve` with
`NR_SERVE_C_TRACE=1`, both daemons.

## 0.0.8.1 published, for Windows and, for the first time, Linux (2026-12-11, Linux, branch `newnr`)

At the owner's word, with Windows' C: unlocked here as for 0.0.8.

- **The ZIP, read from Linux** (`nr-rel\final-0.0.8.1` on the Windows side's C:, nothing written
  there): 47 903 014 B, SHA-256 `281350c1...8e45844`, the one checked on Windows (below, 12-11);
  1395 files under one folder; `release-metadata.json` 0.0.8.1 / `a01389d` / windows. No weights
  and no NVIDIA file: the names that look like one are NumPy's own test data (two `.npz`),
  MLX-DLSS's unpacker scripts and a licence. Its 287 files that git tracks are `a01389d`'s bytes,
  CRLF aside, `README.md` being `docs/RELEASE-QUICKSTART.md` as `build_release.py` copies it.
- **GitHub's run 48740597290 of `8b07682`** (on `ci`): Linux (gcc 13.3) and Windows (MSVC) built
  with no warning and passed their CPU checks, so `1cd8e38` builds on both.
- **Published:** the lightweight tag `v0.0.8.1` at `a01389d`; the release "DLSS-NR 0.0.8.1 for
  Windows and Linux", Latest, with the ZIP and the Linux archive of the entry below, GitHub's
  digests the files' own (`sha256:281350c1...8e45844`, `sha256:ff97f699...924ca0a`). The notes are
  the Windows side's `work\pr-replies\release-notes-0.0.8.1.md` without its draft comment, the
  archive's SHA-256 beside the ZIP's. Their Linux part (Python 3.10, the launch option `nr-setup`
  prints, `nr-toggle` and `nr-panel`, Dead or Alive 5's esync and fsync) is what the README and
  `nr-setup` say at `a01389d` and what ran here (below), so it stands as written.
- `newnr`, `master` and `alchemist` fast-forwarded to `8b07682`, where `ci` was; then this entry,
  through `ci`. The brief's "Releases are for Windows ...; on Linux it is built from source" says
  the Linux release now.
- **`docs/DEVS.md`**, at the owner's word: its table of the two systems had Linux installed from
  source and a game started with `nr-photo --steam`'s launch option. It has the release's
  `nr-setup` and `nr-run` now, a clone's ways beside them, and so do its opening, "Run it in a
  game" and the troubleshooting. Its counts of checks said 71 and 72; `make test` has 80.
- **The issues told**, at the owner's word, none closed: #55, that setup's search should get past
  names with ® without `PYTHONUTF8=1` now (issuecomment-7614451365); #58, that Save report carries
  `nr-xess.log` for the player's next test (issuecomment-7614451828); #59, the build that reads
  the exposure, the `white=` line to delete first and the log line to look for
  (issuecomment-7614452325); #60, A.I.L.A in the README (issuecomment-7614452919).

**Next on Linux:** `nr-run`'s daemon without Steam's `LD_PRELOAD`; a DirectX 12 game through
VKD3D-Proton once the Steam Cloud save is settled. **Next on Windows:**
`git fetch`, and `master`, `newnr` and `alchemist` fast-forwarded to GitHub's; `build_win.bat` with
`1cd8e38` (GitHub's MSVC build of it printed no warning).

## Release 0.0.8.1 checked on Linux at `a01389d`: two fixes to the C daemon, the archive, games launched from Steam with `nr-run` (2026-12-11, Linux, branch `newnr`)

At the owner's word: the 0.0.8.1 checks on Linux, the fixes committed, the archive built from
`a01389d`, then games. Arc 140V, Mesa 26.2.7, Linux 7.2.15, gcc 16.2.1, glibc 2.44, CMake 4.5.0;
on battery, power profile power-saver (nothing here is a timing but the round trips, which are as
on 12-07).

- **`a01389d` does not build here:** `make` stops at `nr_daemon_core.c`, `realpath` undeclared.
  glibc 2.44 declares it only for XSI or `_DEFAULT_SOURCE`, the file asked for
  `_POSIX_C_SOURCE 200809L` alone, and gcc 14 and later make an implicit declaration an error.
  GitHub's Ubuntu 24.04 (gcc 13.3) built the same file with no warning, so its check cannot see
  this. Everything a release carries builds: only `nr_daemon` and `test_daemon_c` fail.
- **`test_daemon_c.py` failed on Linux**, its first run here (a GPU check, which GitHub does not
  run): the C daemon's endpoint key differed from `nr_daemon_owner`'s where the path has a
  trailing slash, a `..`, or a link above a part that does not exist yet, so a C and a Python
  daemon on one socket would each take a lock of their own. Its frame lines, defaults and live
  checks (started by the layer, ending with its game, a GPU frame) passed.
- **Both fixed in `1cd8e38`:** `_XOPEN_SOURCE 700`; `nr_endpoint_normalize` does what
  `os.path.realpath(os.path.abspath())` does. On 21 paths (links, `..`, a link to a parent,
  Cyrillic, spaces), 20 keys are Python's where the code before had 12; a dangling link at the
  end, which Python follows, is kept as written. The test gains two POSIX cases, each failing on
  the code before.

  | | `a01389d` with the build fix | with both fixes |
  | --- | --- | --- |
  | `make`, from an empty `work/cmake` | no warning | no warning |
  | `make test` (`--here`) | 79 of 80 | 80 of 80 |
  | `XMX_STAGING=1 make test-gpu` | 45 of 46 | 46 of 46, seven suites saying `staging=True` |
  | CTest | 78 of 79 | `layer_daemon_c_host` and `layer_daemon_c` |

  Each failure was that parity check. `frame_replay.py`'s heads as recorded, each run's three
  modes bit-identical: B 576x1024 `edcbf478`/`acbd05d9`, 320x512 `df409ac4`/`b6d9870b`, 1152x1920
  `404b5161`/`4dbc98ad`; A 320x512 `3e37b87c`/`29d613d2`, 576x1024 `46f995cc`/`1d2f6e14`.
  `knob_doc --check` and `git diff --check`.
- **The archive**, `work/release-linux/dlss-nr-linux-0.0.8.1.tar.gz` beside 12-07's candidate:
  `a01389d` in a worktree, `cmake --build work/cmake -- -k` (its `make` stops as above, at the C
  daemon no release carries), `tools/deploy.sh --release --skip-weights --skip-build`, packed as
  the candidate was (owners 0/0). 2 018 295 B, SHA-256
  `ff97f699702f111eec39b9cb466d4954295b61e69c21ecabf055e02e7924ca0a`, 386 entries (367 files, 3
  links), metadata 0.0.8.1 / `a01389d` / linux.
  - Against the candidate: the twenty sources and tests of the C daemon added, as in the ZIP,
    nothing removed. Its 290 tracked files are `a01389d`'s bytes, its MLX-DLSS files `06a3e11`'s;
    no weights, DLL or venv; glibc as on 12-07 (the layers 2.38, libxmx 2.17, libnr_image 2.14).
  - Its four libraries and 32 shaders are byte for byte those `newnr` builds with `1cd8e38`: the
    fixes change no binary of either release.
  - Unpacked in the home folder as the quick start says, `nr-setup --dll` (310.9.16): the venv
    (NumPy 2.5.4, safetensors 0.8.0), the GPU check, A and B, the manifests, in 4.8 s.
- **Games launched from Steam itself, with the archive's `nr-run` as the launch option.** Steam
  shut down, two games' launch options changed in `localconfig.vdf` (backed up), Steam started
  and the games launched by `steam://rungameid`; after them the options were put back, line for
  line as the backup has them.
  - **Dead or Alive 5 LR** (DirectX 9, 32-bit, Proton Experimental 11.0-20261203b in Steam Linux
    Runtime 4), `PROTON_NO_ESYNC=1 PROTON_NO_FSYNC=1 <release>/nr-run %command%`: Steam's
    launch-choice dialog takes a click; `nr-run` started the daemon on the host (B, the model
    ready in 3.1 s), the 32-bit layer active. 14 650 frames, none turned down. Medians: render
    scale 0.4 at 448x320 16 ms (GPU 12), the menus' 512x320 18 (14), 0.5 at 640x384 24 (20), as
    on 12-07. `nr-toggle off`: 2 frames, then 0 in 4 s; `on`: 30 in the first second, 121 in the
    next four. `nr-ctl set scale 0.5` taken at once. At the character select (phase34's), NR on
    against off moved Kasumi's face 13.1 levels on average where two NR-on captures differ by 6.3
    (her idle), and the still portraits 6.0 against 1.9; the face's level 92.2 off, 90.6 on.
    Closing the window ended the game and the daemon.
  - **DOOM (2016)** (Vulkan, 64-bit, a 960x540 window), `WINEDLLOVERRIDES=vulkan-1=b
    <release>/nr-run %command%` (0.0.1's proxy is still in its folder): no dialog; 5 867 frames,
    none turned down, render scale 0.4 at 384x320 15 ms (GPU 12); the campaign loaded and played.
    Its scene sways too much for an on and off measure; the captures show NR's warmer light.
    Closing the window ended the game and the daemon.
  - **Cyberpunk 2077** (DirectX 12 through VKD3D-Proton), `nr-run %command% --launcher-skip`:
    not run. Steam Cloud said a save made on another device was not yet uploaded and offered
    "Play anyway", which could conflict with it; cancelled, and its launch option taken away.
- **Found, not changed (the release goes as built):**
  - `nr-run` starts the daemon with Steam's environment: `LD_PRELOAD` loads Steam's 64-bit
    overlay into it, and the 32-bit one writes `ERROR: ld.so: ... wrong ELF class` twice at the
    top of each session's log (Open items).
  - "this client reads its pixels and closes ..." once a session: the daemon's network-time
    trailer, which the layer on Linux, without a panel, does not read. Cosmetic.
  - `nr-ctl --help` answers "? --help (try `help`)". Cosmetic.
- **Not run:** a DirectX 12 game (above); Windows with `1cd8e38`, whose `_WIN32` paths it does not
  touch; another distribution; a desktop card under Mesa.

**Next on Linux:** 0.0.8.1 published at the owner's word: the lightweight tag `v0.0.8.1` at
`a01389d`, the Windows ZIP checked on 12-11 and this archive, the notes from the Windows side's
`work\pr-replies\release-notes-0.0.8.1.md` with both SHA-256s, `master` and `alchemist`
fast-forwarded to `newnr`; `1cd8e38` and this entry pushed, to `ci` first. "Where things stand"
then says 0.0.8.1's code is green on Linux with `1cd8e38`. After it, `nr-run`'s daemon without
Steam's `LD_PRELOAD`. **Next on Windows:** `build_win.bat` with `1cd8e38`, no warning expected;
nothing for the release.

## Release 0.0.8.1 checked on Windows at `a01389d` (2026-12-11, Windows, branch `newnr`)

At the maintainers' word: 0.0.8.1 is `newnr` with #59's exposure texture (below, 12-08), the C
daemon (below, opt-in and not among a release's files), setup's output in UTF-8 (#55),
`nr-xess.log` in Save report (#58) and the Linux release (below, 12-07). Arc 140V, Intel
101.9150, Windows 11, on AC.

- **The release commit** `a01389d`: `VERSION` 0.0.8.1; the README's tested games gain A.I.L.A, a
  player's B580 through OptiScaler's XeSS with XeFG (#60), as the reply there promised. Farming
  Simulator 25 (#61) waits for its player's figures at render scale 0.4. `docs/LINUX-QUICKSTART.md`
  already names 0.0.8.1.
- **Checks at `a01389d`**, from empty CMake folders: `build_win.bat` and `build_xess.bat` with no
  warning; `test_nr_xess` all passed, `test_xess_panel` no failure; the replays' heads 0.0.8's,
  each run's three modes bit-identical (B 576x1024 `edcbf478`/`acbd05d9`, 320x512
  `df409ac4`/`b6d9870b`, A 320x512 `3e37b87c`/`29d613d2`); CTest 77 of 78 and `run_tests.py
  --only cpu,gpu --here` 71 of 75. `test_release` fails here where it assembles a Linux payload,
  whose `nr-toggle`, `nr-panel` and `nr-ctl` are links that Windows makes only with a privilege
  (WinError 1314; GitHub's Windows machine has it, and passes the test); the other three are the
  Unix-only checks. publish_check, claims_check, build_check, knob_doc, `git diff --check`.
- **The ZIP**, `dlss-nr-windows-0.0.8.1-x64.zip` in the Windows side's release folder
  `final-0.0.8.1`: 47 903 014 B, SHA-256
  `281350c107ba5f8eb47216a81c911df6d1c6e109195568640c17acdc18e45844`, 1395 files, metadata 0.0.8.1
  / `a01389d`, no weights and no NVIDIA file. Against 0.0.8's 1375 files: the twenty sources and
  tests of the C daemon and its runtime added, nothing removed, so the Windows payload is
  otherwise 0.0.8's, `setup.sh` and `setup.bat` in it (12-07's Next on Windows). Checked as a
  player gets it (`rel007-zipcheck.ps1`): both networks out of the 310.9.16 DLL, 627 frames on
  the stand-in with none refused, the speed test, Save report (21 checks, none failing), Remove NR
  leaving the stand-in's folder as before, and the window's self-test (117 controls, 266 keys).
- **Not run:** a game with this ZIP; a game whose XeSS hands its exposure in a texture (#59's
  player has one).

**Next on Linux:** at `a01389d`, `make` with no warning, `make test`, `XMX_STAGING=1 make test-gpu`
and CTest (`CMakeLists.txt` changed with the C daemon); the archive from `a01389d` (`tools/deploy.sh
--release` and `tar`); then 0.0.8.1 published at the owner's word: the lightweight tag at
`a01389d`, the Windows ZIP above and the Linux archive, the notes from the Windows side's
`work\pr-replies\release-notes-0.0.8.1.md` with the archive's SHA-256 beside the ZIP's, and
`master` and `alchemist` fast-forwarded to `newnr`. **Next on Windows:** once it is published, the
owner's checkout to `newnr`.

## The daemon in C through a game's frames: Python's frame lines, shrunk frames at scale 1, a D3D12 client's fence always moved on, the knobs' own defaults, the steady frames its own; started only when asked (2026-12-11, Windows, branch `daemon-c2`)

At the maintainers' word, the C daemon (`daemon-c`, three commits of 12-04 and 12-05) taken to where
a game runs on it: its review of 12-05 and its game runs that day found the problems below. The
three commits rebased onto `xess-exposure` without a conflict; the fixes on top. Arc 140V, Intel
101.9150, Windows 11, on AC.

- **Windows Update put Intel's driver back to 101.6042.** On 12-09, while it installed a cumulative
  update, Windows gave the Arc 140V the OEM package 32.0.101.6042 of 09/2024 in place of 101.9150:
  the OEM INF names this laptop's subsystem (`SUBSYS_184E1025`), which outranks Intel's generic
  match. On 101.6042 the halo recording (below) gave "GPU network head contains nonfinite values"
  after about 20 frames with every daemon, 0.0.8's Python daemon included, and with the 12-03 paths
  off it lost the device. 101.9150, still in the driver store, was put back over it
  (`UpdateDriverForPlugAndPlayDevices` with `INSTALLFLAG_FORCE`) and the 101.6042 display package
  deleted, at the maintainers' word; the recording ran clean again with Python. Results on Windows
  from 12-09 to 12-11 need a look at the driver they ran on.
- **Hogwarts' two failures of 12-05**, both in `nr_daemon.c`:
  - a frame the proxy made smaller (`shrink`, SHRUNK) ran with `min_extent` 1, which the
    pipeline's own check refuses, so every frame was turned down ("invalid live image
    settings"). It runs at render scale 1 alone now, as `_AtScaleOne`;
  - a D3D12 frame the daemon did not answer left the client's fence short of V + 1, so the game's
    queue waited for it, and Unreal stopped the game after 120 s. Now as the transport: a frame
    turned down still moves the fence on (`d3d12_pass`: V reached, `xmx_sem_pass` to V + 1, as
    `_pass_or_fail`); a failed frame's buffers go back without the stamp, or its fence is passed
    on; a session that failed a frame takes none until the client's next HELLO; the fence is
    kept as the daemon last moved it (V + 1, what `xmx_serve` takes as `value`) and the frame
    answered last as the motion's anchor; a frame the pipeline answered without releasing its
    buffers is released here with the stamp.
- **The frame lines are Python's** (`print_gpu_frame`, word for word): setup's status and Save
  report's digest counted no frame of the C daemon's. One formatter in `nr_daemon_core.c`
  (`nr_format_frame_line`, and `nr_format_line_parts` for the steady frames `xmx_serve` writes);
  ` game-reset`, ` joined` and ` c` from the frame; "frame rejected/failed; game keeps original:"
  and "GPU shared transport fallback:" (once a reason) as Python writes them; `NR_SERVE_C_TRACE=1`
  as in Python.
- **The knobs' defaults were the C pipeline's own**: temporal 0.8, hold 0.4, release 8, cut limit
  0.18 and minimum extent 128, against `nr_knobs`' 1.0, 1.0, 24, 0.15 and 320, so every frame with a
  history differed from Python's wherever the settings file left a knob out. Now `nr_knobs`', and
  `test_daemon_c.py` holds them to it.
- **Started only when asked**: `NR_DAEMON_NATIVE=1` (or `NR_DAEMON` naming `nr_daemon.exe`). The layer
  looks in `NR_ROOT\work`, then beside itself (a build's `work`); the D3D12 proxies in
  `NR_ROOT\work` only, never in a game's folder. Without `NR_ROOT` the C daemon's root is the folder
  above its `work`. The layer's `GetModuleHandleExW` takes its reference again (the change to
  `UNCHANGED_REFCOUNT` let the DLL unload under `nr_focus.c`'s thread). `docs/DEVS.md` has the
  variable.
- **The steady frames are this daemon's own; `xmx_serve` only with `NR_SERVE_C=1`.** Mortal
  Kombat 11 through DXVK (network B, the GPU path, 1280x720 at 0.4, a 512x320 field; the pacing
  harness's 40 s from 60 s after the game's start; each run its own game start, the order
  alternated; a release root built from this tree):

  | | C daemon | Python daemon |
  | --- | --- | --- |
  | steady frames through `xmx_serve` (both daemons' default until now) | 51.5-55.6 fps, 8 runs | 55.7-57.9, 7 runs |
  | every frame the daemon's own (`NR_SERVE_C=0`) | 57.1-59.8 in 4 of 5 runs, 52.6 the fifth | 55.1-58.4, 3 runs |

  - In that window MK11 plays its attract mode: a fight the engine draws, then the title screen
    about 80 s after the start (screen captures), then another fight, so a run's figure moves with
    where its window falls; a window at 100-140 s gave C 52.6, 54.3, 53.7 against Python 51.6,
    56.1, 54.1, both with `xmx_serve`.
  - NR's own part of a frame, by a diagnostic build that printed each frame's split (not kept),
    four runs without `xmx_serve`: the daemon's CPU before the frame 0.021 ms in C against
    0.128-0.135 in Python; the GPU's prep 0.313-0.316 against 0.334-0.336, the network
    10.52-10.57 against 10.58-10.62 (one C process 11.05), the composition 0.40-0.41 against
    0.44-0.46. The rest of a frame is the wait for the game's own frame. On the light client
    (`test_gpu_present`, no game) the two are level, with and without `xmx_serve` (1280x720
    12.6-13.0 ms a present in both, 1920x1080 22.3-22.7 against 23.0-23.2), and the GPU stayed
    96 % busy at 1930-1950 MHz in both daemons' game runs.
  - So `xmx_serve` driven by this daemon costs it about 5 frames a second in this game, where it
    gives Python's a little; its arguments are Python's (the 144 bytes, the pipe's instances and
    buffer, the settings' stamps, the table), and opting the daemon's process out of power
    throttling changed nothing (54.7 against 55.6). The cause is not found. This daemon's own frame
    is C already, which is what `xmx_serve` was made to give a Python daemon, so it is off here
    unless `NR_SERVE_C=1` (`NR_DAEMON_NO_SERVE_C=1` keeps it off); `docs/DEVS.md` says so.
- **Hogwarts Legacy through the FSR 3.1 proxy**, the game's FSR 3 Quality in a 1680x1050 window,
  B at 0.4 (shrunk to 688x430, a 704x448 field, `history=moved`), each run its own game start into
  the same save, 60 s of the proxy's five-second windows in a still scene
  (`nr-game\hogwarts-daemonc2-ab.ps1`):

  | pair (first run first) | C daemon | Python daemon |
  | --- | --- | --- |
  | 1 (C) | 29.77 fps | 29.62 |
  | 2 (Python) | 29.75 | 30.15 |

  - 32-33 ms from the proxy's copy to the answer in both, 0 declined, no error line; prep
    1.22-1.25 ms, the network 19.
  - **With `shrink=0`**, 12-05's stall: 27.37 frames a second, 35 ms, 0 declined, prep 1.96 ms.
  - The game closed itself after every run and wrote no crash report; Remove NR left the XeSS and
    executable folders as before (names, sizes, SHA-256). The game wrote its autosaves and a crash
    reporter's config at each start, as before.
  - While the save loaded, one frame's answer reached the proxy 22.7 s after its copy, in the first
    C run; the daemon's own lines have no frame over 1.23 s (the first, capturing its graphs). The
    proxy sees an answer at the game's next frame through FSR, and the loading screen sent none
    for that long; Python's run of 12-05 had 5.2 s there.
- **Checked:** MSVC `build_win.bat` and `build_xess.bat` with no warning; `test_daemon_c.py`, host
  and live: the C lines against `print_gpu_frame` and `gpu_line` and through setup's and Save
  report's parsers (one mutation, ` game-reset` left out, caught), the defaults against `nr_knobs`,
  the layer starting the C daemon with `NR_DAEMON_NATIVE=1`; `test_image_c`; CTest 77 of 78, `release` failing its three Linux-payload tests on Windows with `os.symlink`'s WinError 1314 (no privilege for links), as on `newnr` without these changes. The
  halo recording (200 frames, mode=after, B at 0.4, `work\dc2-logs\dc_replay.py`), with `shrink`:
  the C daemon answered 198 frames with none turned down and 593 answers, as Python, 26-27 ms from
  the copy to the answer without `xmx_serve`, against Python's 27 with 189 of them through it;
  with `xmx_serve` (before it went off here) 196 of them through it, 26 ms against 28, and 29
  against 31 without `shrink`.
- **GitHub's first run of the branch** (48709339078) failed on both systems; both are fixed:
  - gcc 13.3 warned where `snprintf` copied a path from a larger buffer (`-Wformat-truncation`:
    the daemon's work folder, the settings' profile, the layer's path to `nr_daemon`, the default
    socket and settings paths, a missing weights file's message), and of `run_serve_c_loop`
    declared on Linux, where only Windows defines it;
  - `test_weights_c`, `test_net_c` and `test_image_c` did not start on its Windows machine
    (0xC0000135): they link libxmx, which imports `vulkan-1.dll`, and that machine has no Vulkan
    loader. MSVC delay-loads libxmx for the three, and their host checks call nothing in it
    (`nr_rt_graph_key_with` gives the graph's key with the device's part given): they pass with
    `libxmx.dll` taken away. A fixture that links libxmx and runs as a cpu check needs the same.
- **Not the same bytes.** Every answer differs from Python's: 0.33 levels on average, 11 at most, 31 %
  of the values. The network is the same bits (`test_net_c`); the C pipeline makes its noise
  channels (Box-Muller with `logf`, `sqrtf`, `cosf`, `sinf`), its gate table (`expf`) and its gaussian
  kernel with the C library, where Python's come from NumPy's float32 functions (SIMD on AVX2
  here): up to one half ULP in the noise and four float ULPs in the table (`test_image_c.py`'s own
  tolerances), which the network carries to a level or more. The same bytes would need one
  implementation for both, for instance those three in plain C arithmetic in `libnr_image`, which
  Python would call too; that moves the reference heads, so it is the maintainers' call.
- **Not run:** Linux itself (`make` with its gcc 16, `make test`); CPU frames with a UI mask or motion, which the
  C daemon still turns down; a desktop card; the cause of `xmx_serve`'s cost from this daemon.

**Next on Linux:** `make` with no warning, `make test` (`test_daemon_c.py`'s host checks). **Next on
Windows:** a release that ships the C daemon, at the maintainers' word, once the same-bytes question
is settled. Its start-up check (`nr_check_device`: the half rounding and the matrix shape) runs but
prints nothing when it passes, where the Python daemon writes both results: whether setup's status
reads a failure of the C daemon's the same way is not checked.

## The game's exposure texture read back: Spider-Man Remastered's green speckle (#59) (2026-12-08, Windows, branch `xess-exposure`)

#59 (Arc A770, Intel 101.9175; Marvel's Spider-Man Remastered through OptiScaler's XeSS 2.0.2.68,
0.0.8, network B): with NR on, green speckle over every dark area at the size of the network's
pixels, and the lit areas yellowed. The work here: Arc 140V, Intel 101.9150, Windows 11.

- **Cause.** The player's `nr-xess.log` says `XeSS init: ... flags 0x6` (inverted depth and
  `XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE`), an output of format 26 (R11G11B10_FLOAT) and
  `exposure 1`: the game hands XeSS its exposure in a 1x1 texture, and the proxy took only the
  float `exposureScale`, so NR was shown the scene's light at exposure 1. Not #52's cause, an 8-bit
  output.
- **Shown offline**, on the player's NR-off and NR-on screenshots of one still spot (1920x1080, the
  panel and the moving character masked). NR on less NR off: green +24 to +26 levels in the darks,
  red +1.7, blue +0.3; blue -20 to -30 in the lit areas; in the darks green either unchanged (29 %
  of the pixels) or +40 to +100 (39 %). Network B here, through 0.0.8's GPU pipeline, was given the
  NR-off shot as SHRINK makes it from light whose exposure E is left out (the game's display taken
  as sRGB(E x light)), its change laid on as SPREAD does and shown at E. At E = 200: green +19 in the
  darks, red +2.4, blue +0.1; blue -10 to -19 in the lit areas; the same speckle (high-pass green
  14.7 levels against the player's 17.3). At E = 1: +0.6 in the darks, no speckle. The screenshots
  are the player's (reported); the runs are ours. The player was asked to try `white=0.005` in
  `nr-xess.txt`, which stands in for an exposure of 200 by hand (issuecomment-7508689600).
- **Confirmed by the player** (12-11): shots with `white=0.005`, `0.002` and `0.01` (12-08) show
  no speckle at any of them. The green high-pass over the darks (dark neighbourhoods; the HUD and
  the character masked) is 0.46 at each value against 0.44 with NR off, where the first NR-on shot
  gave 4.28 (the screenshots are the player's; the measure is ours). With this build a `white=`
  line left in `nr-xess.txt` would count the exposure twice, so the player was told to delete it
  first (issuecomment-7595046599).
- **Fixed** (`nr_xess.c`):
  - With the flag, each execute copies the texture's texel into one of 16 slots of a readback
    ring, and `WriteBufferImmediate` (MARKER_OUT) writes the copy's number after it. The newest
    slot whose number has landed gives the value, so a frame takes the exposure of a frame or two
    before; formats R32 and R16 float, a typeless one read as float, the first channel.
  - `scene_white` divides `white` by it as by `exposureScale`, in the cut, the edit cache and the
    carry path. A recording keeps the two multiplied as its frame's exposure, which a replay hands
    XeSS as `exposureScale`.
  - Until a value is read after the context's init, the frame goes to XeSS without NR ("waiting
    for the game's exposure"). A texture in another format, a value not positive and finite, or no
    ring: said once in the log, and the exposure taken as 1, as before.
  - Without the flag nothing changes: Hogwarts' XeSS says 0x101, its own exposure.
- **FSR 3.1** (`nr_ffx.c`) is unchanged, its colour taken at exposure 1. Hogwarts' first dispatch
  has said a pre-exposure of 1 in some starts and about 0.0008 in others, with NR's picture right
  taken so; how FSR's pre-exposure and exposure texture go together is left until a game shows it.
  The log says whether a dispatch hands an exposure texture and whether the context computes its
  own exposure (`FFX_UPSCALE_ENABLE_AUTO_EXPOSURE`).
- `nr_xess.c` passed `publish_check`'s 200 KB (202 KB): it is in `DELIBERATE`, one translation
  unit on purpose. `docs/WINDOWS.md` says what is taken.
- **Checked:** `build_xess.bat` with no warning; `test_nr_xess` all passed, with two new cases:
  after XeSS with shrink, R11G11B10 and R16G16B16A16, the light a quarter of the scene and 4 in a
  1x1 R32 texture. The first frame goes without NR with the waiting reason; the value read is 4;
  SHRINK gives NR the bytes it gives at exposure 1; the output moves as at exposure 1, judged at the
  scene's scale (0.2517 and 0.2090 on average, as the cases without the texture). With the value
  ignored they fail (SHRINK's bytes half, 52 against 104; the output moving 0.56 against 0.25),
  and with no wait for the first value they fail. `test_xess_panel`; publish_check, claims_check,
  build_check, knob_doc, `git diff --check`.
- **Not run:** a game with the flag (Spider-Man Remastered is the player's); Hogwarts with this
  build; Linux, where `src/xess` is not built.

**Next on Linux:** nothing: `src/xess` builds on Windows only. **Next on Windows:** a build for
#59's player, at the maintainers' word; the FSR side once a game shows what its exposure needs.

## This file cut to the entries since 0.0.8; the game disk has room again (2026-12-08, Windows, branch `ci`)

- **The game disk has room again**: about 25 GB free on 12-08 (`/mnt/gamedisk` under Linux, which
  12-07 found full to the last byte). Proton Experimental's update and a game's shader depot have
  room now, so the launch from Steam itself with the `nr-run` launch option, which 12-07 could
  not do, can be tried (12-07's Next on Linux; Open items). Not tried from here.
- **This file was 182 KB**, close to the 200 KB at which `publish_check` refuses it. The 26
  dated entries of 11-22 to 12-03, from the half accumulator timed again on Mesa to release 0.0.8
  checked on Windows, moved word for word to
  `notes/archive/HANDOFF-2026-11-22-to-2026-12-03.md`, which `notes/INDEX.md` and the list of
  archives at the top name. The pointers here that said "below" for them say "archive" now; no
  other line changed but the Linux release's open item.
- **Checked:** every line taken out is in the archive, in order and byte for byte; publish_check,
  claims_check, build_check, knob_doc, `git diff --check`. No code changed, so nothing was built.

**Next on Linux:** the launch from Steam with `nr-run`, as 12-07 left it. **Next on Windows:** as
12-07 left it.

## Games on Linux again: Dead or Alive 5, DOOM, NEEDY GIRL OVERDOSE; the Linux release, `nr-setup` and `nr-run`; `--preset` (2026-12-07, Linux, branch `linux-release`)

At the owner's word, with the owner away and the decisions left to this side: games on Linux,
driven from here, and a Linux utility for 0.0.8.1. Arc 140V, Mesa 26.2.7, Linux 7.2.15, on AC,
power profile performance (not power-saver, as since 12-01).

- **Driving the desktop with nobody at it** (KDE Plasma 6, Wayland): windows found and brought
  forward through KWin's window runner over D-Bus (`org.kde.KWin /WindowsRunner`, krunner1's
  Match and Run); keys and clicks through a short-lived uinput device (`/dev/uinput` is the
  user's by ACL); screenshots with `spectacle -b -n -a -e -S`. Before any key the active window's
  capture is checked by its size: a Konsole with another session of the owner's sat behind the
  games. Steam's own dialogs ignore uinput keys, and take a click. The scripts are not in the tree.
- **Steam cannot launch a Proton game here.** `/mnt/gamedisk` (NTFS, 256 GB) is full to the last
  byte, so Steam cannot finish Proton Experimental's update, whose folder has had no `proton`
  script since 11-18 to 11-26, nor a game's shader depot, and a launch waits at "downloading"
  for good. Games were started as Steam starts them, `SteamLinuxRuntime_4/_v2-entry-point
  --verb=waitforexitandrun -- "<Proton Hotfix>/proton" waitforexitandrun <exe>` with Steam's
  `STEAM_COMPAT_*` variables, without its update check. Nothing was deleted: that is the owner's.
- **`nr-photo --proton` hangs 32-bit games now.** Outside the runtime Dead or Alive 5 found no
  32-bit GStreamer or audio on the host (`mmdevapi: Unable to load UNIX functions`, faults in
  winegstreamer) and hung on its first video; in the runtime it ran (Open items).
- **The games**, NR live, the daemon started by hand, the GPU image path (`gpu-image-host`), NR's
  time a frame from the daemon's lines:

  | | the path | NR a frame |
  | --- | --- | --- |
  | Dead or Alive 5 LR, 1280x720 | DirectX 9, 32-bit, DXVK, `libnr_layer32.so` | A: 42 ms at 0.5 (576x384), 138 at 1.0 (1344x768); B: 24 at 0.5 (640x384), 75 at 1.0 |
  | DOOM (2016), a 960x540 window | Vulkan, 64-bit | B: 17-18 ms at 0.5 (512x320), 44 at 1.0 (960x576) |
  | NEEDY GIRL OVERDOSE, 1920x1080 | DirectX 11, 64-bit, DXVK | B: 39 ms at 0.5 (768x576, its pillarbox cut off) |

  - Dead or Alive 5's character select (phase34's frame) and a training fight; DOOM in play; NGO's
    first screen, a 2D picture NR hardly changes. B draws close to A at about half A's time; 1.0
    puts texture on skin that 0.5 does not. In the fight `cut` stayed below 0.052 against the
    limit's 0.15, so the history was kept. No OOM, GPU hang or error in the kernel's log.
  - DOOM's folder still has NR's Windows proxy from 0.0.1 (`vulkan-1.dll`), which Proton would
    load before Wine's: it ran with `WINEDLLOVERRIDES=vulkan-1=b`, the folder left as it was.
  - This closes the open item "Network B in a game" (archive, 10-17).
- **Dead or Alive 5 and fsync.** With NR's layer and Proton's esync and fsync on, the game never
  makes its swapchain: a white window, its threads in `futex_wait_multiple`. NR on or off at the
  start changes nothing; without the layer it starts with them on; with them off it runs, as its
  Steam launch options have had them off since September, unrecorded. DOOM and NGO ran with fsync
  on. Not followed further: `ptrace_scope` is 1 here, so no debugger reaches a process it did not
  start (Open items).
- **The daemon's `--preset` was ignored** without `NR_PRESET` in its environment, so a daemon
  started by hand with `--preset B` ran A (`b0bf31a`; `test_settings_live` +3).
- **The Linux release** (`85e343e`, `31c3266`, `391dae5`). Two commands at the top of the folder:
  `nr-setup`, run once (the daemon's Python, the GPU check, the weights out of the player's DLL,
  the 64- and 32-bit manifests, `work/nr-linux.env`), and `nr-run`, the launch option
  `"<folder>/nr-run" %command%`. Decided here, and why:
  - **A launcher before `%command%`, the daemon on the host**, not the layer spawning it as
    `setup.sh`'s launcher had it: Steam runs a launch option's prefix on the host before its
    container, and inside the container there is no NumPy. The layer reaches the host's daemon
    over `/tmp`, which the container shares (seen in all three games). The daemon `nr-run`
    started ends with the game; one already running is left alone. The same line serves Lutris,
    Heroic, native games and a checkout (`dist-tools/nr-run`).
  - **Commands, not a window.** Linux has no in-game panel (Windows only, by the maintainers'
    choice on 12-01), and the controls already exist as commands: `nr-toggle` on a desktop
    shortcut, `nr-panel` and `nr-ctl` in a terminal, linked at the folder's top. A window would
    be a toolkit to pick and ship; it can come later over the same two commands.
  - **The system's Python, and a venv for what it lacks** (NumPy and safetensors from PyPI, by
    range), not a Python of our own as on Windows: Linux has one, a bundled CPython would be
    another 60 MB and its builds to pin, and the daemon needs nothing but NumPy.
  - **B by default when the DLL has it:** about half A's time, so the playable choice on an iGPU.
    `nr-setup --preset A` switches.
  - **NR on from the first frame:** the player who puts `nr-run` in a launch option wants NR, and
    with no panel there is no button to find. `NR_START=off` starts with it off.
  - **Settings and the log in the release's `work/`** (`nr_paths`, Linux releases only), so they
    survive a reboot and the three controls find them; the trigger and the socket stay in `/tmp`.
  - **Built here, on glibc 2.44:** the libraries need 2.17 and 2.14, the layer 2.38 (Open
    items). Inside the runtime of Proton 10 and later the container's glibc is newer, and an Xe2
    needs a recent Mesa, so a recent distribution, anyway. `nr-setup` says so on an older glibc.
  - **`setup.sh` is not shipped for Linux any more**; Windows' payload is as it was.
  - **Found on the way:** no Linux release could be assembled since 12-01. `required_shaders` read
    `nr_menu.c`, which names `menu.spv`, and Linux builds no menu. It skips the menu's sources on
    Linux now (`test_release`).
- **Checked:**
  - `test_release` 27, 11 of them new or rewritten for Linux, the game fixture waiting for the
    daemon it expects; eight mutations of `nr-run` and `nr-setup`, each caught; `make test` 72 of
    72 at `31c3266`; publish_check, claims_check, build_check, `git diff --check`;
  - a release assembled by `deploy.sh --release` into a scratch folder: its `nr-setup` made
    `work/venv` (NumPy 2.5.4, safetensors 0.8.0), passed the GPU check and extracted A and B from
    the 310.9.16 DLL in 5 s;
  - Dead or Alive 5 through that release's `nr-run`, in front of Steam's own command: B at 0.4
    from the first frame (448x320, 16 ms), `nr-toggle off` and `on` (0 frames, then 201 in 4 s),
    `nr-ctl set scale 0.5` taken at once (576x384), the daemon gone after each of three exits;
  - GitHub's run 47714975355 of `31c3266` on `ci`: Linux and Windows built with no warning and
    passed their CPU checks;
  - a candidate archive from `31c3266`: `dlss-nr-linux-0.0.8.1.tar.gz`, 1.9 MB, 366 files, no
    weights, DLL or venv; its metadata still says 0.0.8, as `VERSION` does.
- **Not run:** a launch from Steam itself (the disk); Steam's own `PROTON_*` launch-option
  handling with `nr-run`; another distribution; a DirectX 12 game on Linux; a B580 under Mesa.

**Next on Linux:** at the owner's word, `newnr` fast-forwarded to `linux-release`; then 0.0.8.1:
`VERSION`, "Where things stand", the archive built from that commit by `tools/deploy.sh --release`
and `tar`, published with the Windows ZIP. Once the game disk has room, one game launched from
Steam with the `nr-run` launch option. **Next on Windows:** with `linux-release` on `newnr`,
`build_win.bat`, CTest, `test_release` and `test_windows_setup`: `build_release.py` changed (the
Windows payload should be as it was, setup.sh and setup.bat in it), `nr_paths` (no change on
Windows) and the daemon's `--preset`; then 0.0.8.1's ZIP from the same commit as Linux's archive.
DOOM's NR from 0.0.1 (above) is the Windows side's to update or remove when convenient.

## Setup's Python writes UTF-8: the list of games no longer stops at a name with ® (#55); Save report carries `nr-xess.log` (#58) (2026-12-05, Windows, branch `setup-utf8-report`)

Two players' reports on 0.0.8. No GPU work ran: Windows 11, native Python 3.12 for the suites and
the release's own Python 3.14.10.

- **#55: the list of games stopped on a Chinese Windows**, the window saying "Could not look for
  games: 'gbk' codec can't encode character '\xae' in position 17" (the reporter's screenshot).
  The window keeps the bridge's standard output in a file, which Python writes in Windows' ANSI
  code page, GBK there, and GBK has no ®, ™ or ©. `games` prints "Looking at <name>" for each game
  it reads, so the first name with one of them ended the whole look; any code page lacks some
  names (a Chinese one on cp1252). `windows_wizard.main` now writes its standard output and error
  in UTF-8, as the window reads them, a character no encoding writes (a lone surrogate) escaped.
  - 0.0.8's bridge on the release's Python under `PYTHONIOENCODING=gbk`, with a game named with
    all three: the reporter's message. With the change: the list's result, the name whole in
    UTF-8.
  - The reply (issuecomment-7435739223) gave the reporter `set PYTHONUTF8=1` before NR-Setup.cmd
    until a release carries this. The release's Python honours it, its `._pth` notwithstanding:
    checked.
- **The release's own Python scripts write UTF-8.** `_run` reads a child's output as UTF-8, and the
  children run with `-I`, which keeps PYTHONUTF8 out: get_weights.py's "—" came back as U+FFFD in
  #58's report (cp1252), and a character the code page lacks in a path they print would stop them.
  `get_weights.py`, `unpack_preset.py` and `speed_test.py` run with `-X utf8` now (`_python_tool`).
  None of them opens a text file by the default encoding or decodes a child's output, so only
  their output changes. get_weights.py's own children (`nr_weights.py`, MLX-DLSS's unpacker) still
  write the code page; their lines are ASCII but for a path.
- **#58: Save report carries `nr-xess.log`** (`nr_xess_log`). A DirectX 12 report had nothing from
  NR's proxy, and whether the game's upscaler reached NR, and why a frame was turned down, is in
  that log only. It is the one NR's libxess.dll or FidelityFX DLL writes beside itself, found by
  the installation's record, whole or its first and last 8 KB as a DXVK log's; None for another
  API, without an installation or without a log. `docs/RELEASE-QUICKSTART.md` says so. The reply
  (issuecomment-7435739468) asks the player for the file itself.
- **Checked:** `test_windows_wizard_bridge` 9 (new: a game named with ®, ™ and © under GBK reaches
  the list, its name whole in the output file); `test_windows_wizard` 122, 1 skipped (new: the log
  in a report, its start and end, none for another API or without an installation; four tests
  that read the child commands by position take `-X utf8`); `test_player_reports` 8,
  `test_game_library` 21, `test_release` 22 (5 skipped), `test_windows_setup` 14. Seven mutations,
  each caught: the bridge left in the code page, the log left out, the log for any API, and the
  scripts without `-X utf8` (four tests). publish_check, claims_check, build_check, knob_doc,
  `git diff --check`.
- **Not run:** a Chinese Windows; the window itself (its bridge ran in the suite and on the
  release's Python); a release built with this; Linux.

**Next on Linux:** `make test` runs both changed suites (Python only). **Next on Windows:** the
next release carries it.

## GitHub's machines build every push and run the CPU checks, and `make test` leaves them those; the README's outdated lines; 12-04's pushes (2026-12-04, later still, Linux, branch `newnr`)

At the owner's word: the four commits of the entry below pushed, `master` and `alchemist` with
`newnr`, the reply to #55; the README's outdated data; GitHub Actions, tried on a branch `ci`.

- **Pushed:** `newnr` to `f22c7e5`, then `master` and `alchemist` to it; #55 answered with 0.0.8,
  asking for a GDK game's Check and Install NR (issuecomment-7400790999); the README (`25275f7`)
  on all three.
- **The README** (`25275f7`):
  - DLSSNR-AMD's repository and its author's account answer 404 on GitHub. The credit keeps the
    author and the MIT licence without the link; `NOTICE` keeps the old address, as where
    `nr_xess_split.cpp` came from, marked gone; `licenses/dlssnr-amd-MIT.txt` is as it was.
    Software Heritage's archive refused an anonymous request, so no archived copy is linked.
  - Mortal Kombat 11's row says 50-53 fps at 1280x720, render scale 0.4, network B (the runs of
    11-29), where it said 46 (11-12); "about 20 to 45 fps" read below that row and says 20 to 50.
    `NOTICE`: safetensors' repository moved to `safetensors/safetensors`.
  - Every other link in the README, `NOTICE` and `docs/` answers, and the issues and anchors the
    README names exist.
  - **Left:** Hogwarts through FSR 3.1, "about 16 fps in play" (0.0.7, 11-20): the newer figures
    are standing still (22.7 fps on 11-30, 25-27 over 5 s on 12-03 with 0.0.8), so a run in play
    on 0.0.8 would replace it; `docs/SETTINGS.md`'s speed-test rows of the Arc 140V date from
    11-12, before the 12-03 kernels; Ko-fi answers curl with Cloudflare's 403, unchecked; #51
    (Bloodborne PC Recompile on a B580) is not in the table of games.
- **GitHub Actions** (`.github/workflows/checks.yml`, `edcb577`), on every push to `newnr`, every
  pull request, a branch named `ci` (for trying changes to the workflow) and by hand:
  - Linux (ubuntu-24.04, gcc 13.3): `make`, failing on any warning, then `run_tests.py --only
    cpu`. Windows (windows-2022, MSVC): `build_win.bat` x64 and x86 and `build_xess.bat`, each
    failing on a warning, then the same checks.
  - Those are the checks that open no GPU: 27 of Linux's 72, and 25 on Windows. The GPU
    checks, the network, timings and games stay with `make test` on the exact commit; the rules
    above say so.
  - Pinned: the actions by commit; glslang 16.6.0 by its release's SHA-256; Vulkan-Headers and
    the loader at v1.4.321 by commit (Windows builds a small SDK of the headers, the loader's
    `vulkan-1.lib` and glslang, and caches it; glslang's Windows build is `glslang.exe` alone,
    copied as `glslangValidator.exe`); MLX-DLSS at `docs/DEVS.md`'s commit; NumPy 2.5.4 and
    safetensors 0.8.0, the Windows release's. The token reads only; no secret is used.
  - Tried here first: a fresh worktree of `f22c7e5`, no Vulkan driver (`VK_DRIVER_FILES` pointing
    nowhere) and no weights: 20 of the 28 CPU checks, the other 8 for want of MLX-DLSS's code; 28
    of 28 with it.
  - **The first run (47270420285) found three things**, fixed in the workflow and `da4c868`:
    - a step's default bash has `-e` and no `pipefail`, so `make | tee` passed a Linux build that
      had stopped at the layer for want of `X11/Xlib.h` (`vulkan.h` with
      `VK_USE_PLATFORM_XLIB_KHR`). The job names its shell now and installs `libx11-dev`;
    - `work/test_transfer_resources` and `work/test_settled` are built only with CMake's
      `NR_BUILD_LAYER`, which MSVC's build leaves out. They are posix checks now, so Windows'
      `run_tests.py --only cpu,gpu` has three Unix-only failures, not four (the rules above);
    - `test_windows_wizard.py` compared a folder's `iterdir()` with a sorted list. NTFS lists by
      name and ext4 by hash, so it passed on Windows and here by chance, and failed on GitHub's
      Linux machine.
  - **Run 47271098722, green:** Linux 28 of 28 in 46 s, the layer and its fixtures built; Windows
    26 of 26 in 2 min 52 s with the SDK built, `nr_layer32.dll` and the proxies too; neither
    build printed a warning.
  - A workflow is pushed only with the token's `workflow` scope, which the owner added (`gh auth
    refresh -s workflow`).
- **`make test` leaves to GitHub what GitHub passed** (`9278e7e`, at the owner's word: those
  results do not depend on the machine). Measured rather than assumed: the 28 CPU checks, run
  in a fresh worktree with the weights and without, and with the built libraries and fixtures
  and without, printed the same but for six:
  - `test_nr_model.py` runs its graph checks on the 649 tensors where the weights are (63 s
    here, 0.4 s on GitHub, which skips them);
  - `test_temporal_controls.py` runs the network on the device (`ResidentBackend`) where the
    weights are, and exits 0 with "skipped" elsewhere: it opened the device from the CPU pool,
    beside the GPU queue. It is a heavy check now, so `XMX_STAGING=1 make test-gpu` has 42;
  - `test_native_image.py` checks `libnr_image` as this machine's gcc 16 built it (GitHub's is
    gcc 13), and NumPy alone without it; the three fixtures `work/test_*` are gcc 16's too.

  Those five CPU checks are `here` in `run_tests.py` and always run here. For the other 22,
  `run_tests.py` asks `gh` for a run of `checks.yml` on the commit checked out (a push's or one
  started by hand; a pull request's tests a merge) whose job for this system passed its CPU
  step; with one, and nothing changed beside the commit, it leaves them out and the summary
  names the run. Without `gh`, a network or such a run, everything runs here; `--here` and `-k`
  always run here, and the workflow passes `--here`. Asking takes 2.2-2.3 s.
  - Run 47274241325 of `9278e7e` green: Linux 27 of 27, Windows 25 of 25. Then `make test`
    here: "22 cpu checks passed on GitHub for 9278e7e (run 47274241325): not run again here",
    50 of 50.
  - **It saves no time:** 3 min 20 s for the 50 against 3 min 18 s for the 72 (a first run read
    3 min 49 s, with 2.7 min more outside the checks, not traced). The CPU pool always ran beside
    the GPU queue and is done at 65 s, `test_nr_model.py` alone; the GPU queue sets the pace, 42
    checks one at a time in 176 s, then 24 s of checks alone. What goes is ~25 s of CPU work.
- With these commits: `make test` 72 of 72 at `edcb577`'s code; at the last commit, 50 of 50
  here with 22 passed on GitHub's run of it, and `XMX_STAGING=1 make test-gpu` 42 of 42.

**Next on Linux:** the owner's word on pushing this, and on keeping `ci` as the branch a commit
goes to before `newnr`, so that `make test` finds GitHub's run. **Next on Windows:** `git fetch`
and fast-forward; `run_tests.py --only cpu,gpu` leaves out `test_settled` and
`test_transfer_resources` there now, so three Unix-only failures are expected, runs
`test_temporal_controls.py` as a heavy check, and, where `gh` is logged in, leaves to GitHub the
22 CPU checks its Windows job passed on the same commit.

## `fromgemini` is on `newnr`; the packed loads on the daemon's path; the Windows-only defaults on Mesa again; the published frame times measured again (2026-12-04, later, Linux, branch `newnr`)

At the owner's word: carry on with Linux's work while away, and look at the Windows side's local
branch `fromgemini`. Arc 140V, Mesa 26.2.7, Linux 7.2.15, on AC; a logind inhibitor kept the
laptop awake through the runs.

- **`fromgemini`**, and `gemini-gates` beside it, read in the Windows side's checkout without
  writing there (fetched here as `refs/remotes/windows/*`, not pushed): eight commits of 12-03 on
  `cce39ea`, `gemini-gates` three more. Every code commit has its equivalent on `newnr` (`git
  cherry`): the 12-03 kernels, `f68cf5e`, `1c44768`, `14f1e92`, `2ffc72c`, `ea815e9`, `16be595`,
  `5981040` and `e7f25d4`. Their HANDOFF texts are the first forms of "Kernel optimisations on
  Intel Arc 140V" and of the 12-03 Windows check. Nothing there is missing from `newnr`, and its
  Mesa side is the entry below and this one.
- **The packed loads on the daemon's path** (`gpu_frame_stages.py`, B, three rounds alternating
  `XMX_STAGED_WINDOW_PACKED=0` and the default): the network 2.3-2.5 % faster on the GPU image
  path and on the C frame, at 1280x720 and 1920x1080 at 0.4. Linux's default path's whole frame
  at 1920x1080@0.4 40.2-41.2 -> 37.6-39.8 ms; at 1280x720@0.4 level, within the host's noise.
  Exact outputs in every run.
- **The Windows-only defaults on Mesa again, with the 12-03 kernels**, each forced on. The same
  bytes: the GPU checks 41 of 41 with each, but with `XMX_E4M3_WEIGHTS=1`
  `test_staged_packed.py`'s worker on the unpacked loader is refused at init, by design; the
  heads at the five fields the default's with each and with all four. Timed as below (the first
  four in one set of 150 runs, the 16-bit block in one of 60):

  | | B 1152x1920 | B 576x1024 | B 320x512 | A 576x1024 | A 320x512 |
  | --- | --- | --- | --- | --- | --- |
  | fused kernels' weights by column | +9.9 %, 0 of 6 | +9.7 %, 0 of 6 | +9.1 %, 0 of 6 | +5.8 %, 0 of 6 | +9.1 %, 0 of 6 |
  | bottleneck's weights as E4M3 | +4.0 %, 0 of 6 | +10.0 %, 0 of 6 | +4.7 %, 1 of 6 | +1.4 %, 2 of 6 | +2.6 %, 1 of 6 |
  | weights by column | +6.1 %, 0 of 6 | +6.5 %, 0 of 6 | +2.0 %, 2 of 6 | +7.7 %, 0 of 6 | +4.7 %, 1 of 6 |
  | staged GEMM read column first | +2.8 %, 0 of 6 | +1.8 %, 0 of 6 | +1.6 %, 1 of 6 | +2.6 %, 0 of 6 | +3.9 %, 1 of 6 |
  | 16-bit window block alone | -0.4 %, 6 of 6 | -0.1 %, 3 of 6 | +0.7 %, 2 of 6 | -0.4 %, 4 of 6 | -1.9 %, 4 of 6 |

  - By column, the feed-forwards take 38-43 % longer and the window blocks 11-13 %, as on 11-16;
    the E4M3 decode, the weights by column and the column-first read cost the staged GEMMs 3-18,
    6-15 and 5-7 %. Mesa keeps float16 subnormals, so the E4M3 weights do run there: the decode
    costs more than Mesa's bottleneck waits on its weights.
  - So Mesa's defaults stay as they are; libxmx's comments say what Mesa measured (`044c641`).
- **Mesa against `one-build`** (`32cefa8`, before the 12-03 kernels, built in a worktree; 90
  runs, the three rotated as above): the head 1.3-5.0 % faster by the median, in 4-6 of 6 pairs
  at each field; the head with `XMX_STAGED_WINDOW_PACKED=0` level with `one-build`, -0.9 to +1.4
  %, its window blocks and feed-forwards too. So on Mesa itself, not only with Mesa's defaults
  forced on Intel's Windows driver (12-03), the rest of the 12-03 kernels change no speed, and
  the packed loads are Mesa's whole gain.
- **The published frame times measured again** (`4c4debb`). docs/SETTINGS.md's table
  (`nr_knobs.RATES`: network A through the socket, `live_rates.py`) dated from 10-18. Run again,
  the round trips read 4-22 % slower than it, though the network is faster:
  - This laptop has had the power-saver profile since 12-01 (`powerprofilesctl`), which sets the
    CPU's energy preference to power. In balanced the same rows take 3-5 ms less at the small
    sizes and 10-12 % less at the large ones; the GPU's time does not move (1950 MHz in every
    profiled run above).
  - `fe00b06`, the code that measured the old table, built in a worktree and run again here in
    balanced, reads 6-14 % above its own table, and today's code 5-15 % below it: the machine
    moved as well as the code (kernel, Mesa, microcode and firmware updated on 11-11 and 11-13;
    the profile the old table ran in is not recorded).
  - The table is now balanced's, six runs: 26.6, 26.1, 25.9, 25.8, 30.8, 47.1 and 104.0 ms
    (24.6-110.6 before), a row's runs within 7 %; its note says to look at the power profile and
    swap first. `min_extent`'s example 27 and 16 ms (25 and 14 before). `render_scale`'s "about
    130 ms per megapixel of network frame, plus 10-20 ms" still holds (130 between the 0.26- and
    0.70-megapixel network frames, 12-14 ms beside them). A at 1920x1080 and 1.0 takes 275 ms.
  - The profile was set to balanced for those runs and back to power-saver after each.
- **Not run:** a game, B in a game (Open items, Linux); the clock hint on battery.

**Next on Linux:** nothing: pushed at the owner's word on 12-04 (the entry above). **Next on
Windows:** nothing.

## The 12-03 paths on Mesa: the same bytes; the window gather's packed loads on by default there, the other three off (2026-12-04, Linux, branch `newnr`)

The 12-03 entry's Next on Linux, at `7146411`. Arc 140V, Mesa 26.2.7, Linux 7.2.15, on AC.

- **The same bytes with each forced on** (`XMX_STAGED_WINDOW_PACKED=1`, `XMX_VEC4_STORES=1`,
  `XMX_STAGED_WIDE=1`, `NR_FUSE_BRANCHED_FFN=1`): the GPU checks (`run_tests.py --only gpu`) 41
  of 41 with each, and `frame_replay.py`'s heads at the five fields of 12-03 the default's with
  each and with all four. The first runs with constants 12 and 13 took a minute longer: Mesa
  compiling their specialisations once (`test_staged_packed.py` 52 s, 9.3 s again from the cache).
- **Each path taken**, by libxmx's own switches after a frame and the pipelines the driver built
  (`XMX_PIPELINE_STATS`, B at 576x1024): constant 12 changes the window gather's QKV build (2872
  -> 3035 instructions); 13 the staged epilogues (1428 -> 1513, 2255 -> 2340) and none of the
  fused feed-forwards Mesa runs; `XMX_STAGED_WIDE` takes six staged shapes into
  `gemm_staged_wide.spv`; `NR_FUSE_BRANCHED_FFN` builds the branched `ffn_fused` pass.
- **Timed:** `frame_profile.py --warm 25 --runs 5`, the device's ms, every run its own process;
  the five configurations of a field back to back in an order rotated each round, 6 rounds, 150
  runs; the render GT at 1950 MHz while busy in all of them; quiet but for a background app at a
  quarter of a core. The median of the change paired within a round, and the pairs faster:

  | | B 1152x1920 | B 576x1024 | B 320x512 | A 576x1024 | A 320x512 |
  | --- | --- | --- | --- | --- | --- |
  | default, ms | 156.9-158.1 | 45.7-46.8 | 15.5-17.7 | 88.8-90.4 | 31.4-34.1 |
  | packed loads | -1.7 %, 6 of 6 | -2.1 %, 6 of 6 | -1.2 %, 4 of 6 | -2.4 %, 6 of 6 | -3.1 %, 4 of 6 |
  | 16-byte stores | +0.2 %, 3 of 6 | -0.2 %, 4 of 6 | +2.7 %, 2 of 6 | +0.5 %, 3 of 6 | -0.8 %, 4 of 6 |
  | 128x64 build | +43.5 %, 0 of 6 | +36.5 %, 0 of 6 | +11.7 %, 1 of 6 | +36.3 %, 0 of 6 | +12.7 %, 0 of 6 |
  | branched, one pass | +2.8 %, 0 of 6 | +6.7 %, 0 of 6 | +8.4 %, 0 of 6 | +8.2 %, 0 of 6 | +12.6 %, 0 of 6 |

  - The packed loads take 3-4 % off the staged GEMMs, in 6 of 6 pairs at four fields (2.8 %, 4
    of 6, at B 320x512, the noisiest field).
  - The 128x64 build spills on Mesa: 97-123 spills and 152-249 fills in each of its six
    pipelines, 8 KB of scratch, 391-410 live registers, where the 64x32 build has none and
    235-254; the compiler's own cycle estimate 1.7-1.8x. The staged GEMMs take 17-96 % longer.
  - The branched feed-forward in one pass, without the hand-offs Mesa refuses (12-01), is the
    plain fused pass: it takes 1.8-3.2x the feed-forwards' time and gives back only 14-29 % of
    the staged GEMMs', as on 11-04.
- **So** (`1d0abd4`): the packed loads on for Mesa's ANV too; the 16-byte stores, the 128x64
  build and the branched pass stay on Intel's Windows driver alone, libxmx's comments,
  `xmxres.fuse_branched_ffn` and `docs/WINDOWS.md` saying why. Mesa takes no E4M3 weights, so
  the 512-channel ones that follow the packed loads on Windows stay half here. With it: `make`
  with no warning; the same 36 pipelines with the same instruction counts as the forced run; the
  heads the same at the five fields; `make test` 72 of 72, `XMX_STAGING=1 make test-gpu` 41 of
  41, CTest 71 of 71.
- **Not run:** a game; the daemon's path (`gpu_frame_stages.py`); a B- or A-series card under
  Mesa, which takes the packed loads by the same default.

**Next on Linux:** nothing for this. **Next on Windows:** nothing: Intel's Windows driver's
defaults are as they were.

## Linux at 0.0.8's code: the suite, CTest and the heads green on Mesa; one Linux-only failure in the list of games, fixed; 0.0.8 published as built (2026-12-04, Linux, branch `newnr`)

The Next on Linux of the 0.0.8 entry (archive, 12-03), at `newnr`'s head `89ebc47` (0.0.8's code,
`192fdfa`, and its notes). Arc 140V, Mesa 26.2.7, Linux 7.2.15, gcc 16.2.1, CMake 4.5.0, on AC.

- **Built** from an empty `work/cmake` (the old one set aside) in 20 s, no warning.
- **`make test` 71 of 72** at `89ebc47`. The one failing, `test_game_library.py`'s
  `test_xbox_game_whose_executable_cannot_be_read`, was the suite's on Linux, not the players':
  a GDK game's `MicrosoftGame.config` names its executable with Windows' backslashes
  (`AtomicHeart\Binaries\WinGDK\...`), and `xbox_games` joined that onto `Content` as it stood,
  which on Linux is one file name with backslashes in it. `microsoft_game` now gives the
  executable and the icon with "/" (`6268bf3`), which `Path` reads as a separator on both
  systems. On Windows the joined paths are the same strings as before (checked through
  `PureWindowsPath` for relative, absolute and rooted names), so the setup window lists what it
  did. The test fails without the change and passes with it.
- **With the change:** `make test` 72 of 72 (3 min 12 s); `XMX_STAGING=1 make test-gpu` 41 of 41
  (3 min; the seven suites that print the mode say `staging=True`); CTest 71 of 71 (4 min 33 s;
  `tools_game_library` the new one).
- **`frame_replay.py`'s heads with Mesa's defaults** are Intel's Windows driver's at the five
  fields of 12-03, each run's three modes bit-identical: B 576x1024 `edcbf478`/`acbd05d9`,
  320x512 `df409ac4`/`b6d9870b`, 1152x1920 `404b5161`/`4dbc98ad`; A 320x512
  `3e37b87c`/`29d613d2`, 576x1024 `46f995cc`/`1d2f6e14`. As libxmx has them, none of the 12-03
  paths runs on Mesa, and the wide window blocks are not even built here
  (`xmx_window_block_wide_init` stops where the hand-offs are not probed).
- **A label corrected (archive):** the 12-03 entry "Kernel optimisations on Intel Arc 140V" gave
  `46f995cc`/`1d2f6e14` as B's heads at 576x1024. They are A's, here, and the replay times
  given with them (80 -> 63 ms) are A's frame, where B's is 38 -> 32. Corrected there.
- **Not run:** the four 12-03 paths forced on Mesa, their bytes or their speed
  (`XMX_STAGED_WINDOW_PACKED=1`, `XMX_VEC4_STORES=1`, `XMX_STAGED_WIDE=1`,
  `NR_FUSE_BRANCHED_FFN=1`); a game on Linux.
- **0.0.8 goes out as built, at the owner's word (12-04):** at `192fdfa`, with the ZIP checked on
  12-03 (SHA-256 `1d9b58cf...7037874`), since `6268bf3` changes nothing a player runs. So 0.0.8's
  code is green on Linux only with `6268bf3`, a change only Linux's suite sees; "Where things
  stand" says so.
- **The ZIP, read from Linux** (the Windows side's release folder, at the owner's word): SHA-256
  the checked one, 47 760 356 B, 1375 files, `release-metadata.json` 0.0.8 / `192fdfa`, no
  weights or NVIDIA file (two `.npz` there are NumPy's own test data). Its 266 files that git
  tracks are `192fdfa`'s bytes, CRLF aside; its `README.md` is `docs/RELEASE-QUICKSTART.md`, as
  `build_release.py` copies it, and `scripts/game_library.py` is `192fdfa`'s, without `6268bf3`.
- **Published** 12-04 from Linux, as 0.0.7 went out: the lightweight tag `v0.0.8` at `192fdfa`;
  the release "DLSS-NR 0.0.8 for Windows", Latest, with the ZIP (GitHub's digest
  `sha256:1d9b58cf...7037874`, the ZIP's own) and `work\pr-replies\release-notes-0.0.8.md`
  without its draft comment; `master` and `alchemist` fast-forwarded to `newnr` with this entry.

**Next on Linux:** the four paths on Mesa against the default (the 12-03 entry's Next on Linux).
**Next on Windows:** `git fetch`, and `master`, `newnr` and `alchemist` fast-forwarded to
GitHub's; `test_game_library` there at `6268bf3`.

---

The reference sections. 1 ("Do this first") and 6 ("Honest standing") are in the archive, and since
11-11 so are the long forms of 0, 2, 3 and 5, in `HANDOFF-branches-and-reference-until-2026-11-11.md`;
all keep their numbers, because other files cite them. 4, the traps, and 7 are kept whole.

## 0. The one thing to know

**The weight container does not hold plain dense FP16, and almost every dead end in
this project traces to assuming it does.** Start from `work/mlxw/dlssnr-logical.safetensors`, not
from the container's raw bytes; how to make it is in `docs/DEVS.md`, and the brief's "The weight
format" has the facts. The proof and the MLX-DLSS recipe are in the archive.

---

## 2. What is solid — measured from the kernels, unaffected by the packing

A table of the network's facts, each with the note that measured it: softmax with hard-clamped
logits, the gate on the skip, FP32 `attn_scale`, head_dim 32, the input contract, the 16-channel
packing, the 32-to-4 head, the subnormal flush, the numerics. In the archive.
`docs/ARCHITECTURE.md` is the specification; the brief's "Settled" says what not to re-derive.

---

## 3. Withdrawn — do not resurrect

Eight claims were withdrawn in one day, and four older ones stay withdrawn: plain FP16 weights;
grouped-query attention (`qkv_weight` is `(C, 3C)`: full MHA); "DLSS-NR does not use softmax"; K
and V pre-replicated; an attention mask in the 128C region; `attn_scale` stored as a log (it is
FP32); the attention branch's 1.39x swing; "1.02x better than the input"; the missing 2^8.5 factor,
the ~450x branch/skip factor, the leading-region projection and "1.01x parity". Why each fell is
in the archive. `src/tools/claims_check.py` fails the suite if a withdrawn claim is published
outside `notes/`. Assume the next confident claim is also wrong until it survives an adversarial
test.

---

## 4. Traps this project keeps falling into

- **Tools that skip input silently.** `ptx_trace.py` dropped brace scopes and hid 120k
  instructions. Always check coverage: parsed statements vs `;` count, and whether the
  dataflow graph is connected.
- **PTX is not SSA, and it has loops.** "Last definition before the use" is only valid
  in straight-line code. The pre-block's store tail sits *textually before* the texture
  reads it consumes, because it is a loop body. A def/use map over all definitions
  invents edges; program order alone is not enough either.
- **The metric has had five holes.** Correlation rewards inaction; dividing by a fitted
  gain is 0/0 on collapse; a pass-through scores 1.00x; the score measured the
  scaffolding not the model for a whole phase; and results depended on the test image
  and the noise level. `run_frame.py` now reports COLLAPSED, PASS-THROUGH and
  NETWORK-INERT — **and `--no-attend` is the control to run whenever a score moves.**
- **Statistical segmentation cannot find tensor boundaries.** Three methods failed
  calibration at C=512 where the answer was known. The notes said so; I re-ran one of
  them anyway. Read section 3 before trying a fourth.
- **A lookup table written from memory mislabels everything downstream.**
  `frame_profile.py` shipped a hand-written map of unary kind numbers to names. It was
  wrong, and under the wrong names one pass appeared to run at a fifth of memory speed,
  which produced a confident and entirely false diagnosis — with a proposed fix — before
  anyone noticed the table. The 50 ms belonged to the one pass that needed nothing.
  **Generate name tables from the source they name.** The file now regexes them out of
  `resident.comp` and `attention.comp` at import. `notes/phase45`.
- **A textbook mechanism is a hypothesis, not a finding.** `attention.comp` gives each of
  a subgroup's 32 lanes one row of a stride-64 shared tile: bank `i mod 32` for all 32
  lanes, a perfect 32-way conflict, arithmetic beyond dispute. Measured on Xe2 with a
  30-line probe it costs **1.11x**, not 32x, and the `gather`/`scatter` surgery it would
  have justified was not worth doing. `src/bench/bank_probe.*`, `notes/phase45`.
- **On this model, looking at the picture disagrees with measuring it.** The pass moves
  the *level* — it pulls back blown-out skin by 30-40 % — and that shift dominates every
  raw statistic and every impression. Twice in one session a confident visual reading was
  wrong: "more pores" where fine texture had *fallen* 16 % (it rose 31 % once normalised
  for level), and "the irises turned brown" where the hue moved 18° to 21° and had been
  brown all along. **Normalise for level, and sample the exact pixels you are claiming
  about.** `notes/phase42`, `phase44`.
- **One frame is not a recommendation.** `cinematic` was declared the defensible default
  for faces on the strength of a single cutscene where it landed slightly positive. Three
  frames later it was removing detail — on a bright scene it *smooths*. Any statement of
  the form "profile X is right for Y" needs several scenes. `notes/phase44`.
- **`pgrep -f` and `pkill -f` match the shell that runs them.** Four times now. The
  `[n]ame` bracket trick fixes the pattern but not the case where the string also appears
  elsewhere in your own command line — a heredoc, a comment, an echo. `pkill -f
  nr_daemon.py` killed the very shell launching the daemon. **List with
  `ps -eo pid,args | awk '/pattern/ && !/awk/'` and kill by explicit PID.**
- **The test suite and a loaded daemon do not fit together.** 15 GiB shared with the iGPU;
  a resident daemon holds the model, `make test` allocates its own device buffers, and the
  run gets OOM-killed. Stop the daemon before the suite, not after.
- **Steam compiles shaders behind your back, and it looks like a slow machine.** After a
  Vulkan driver update it replays each game's pipeline cache — Counter-Strike 2's was
  6.5 GB — in `fossilize_replay` workers that hold whole cores for many minutes. A
  benchmark run alongside is measuring a machine with cores missing. `phase60` was.
  **`ps -eo pcpu,comm --sort=-pcpu | head` before any timing run.**
- **Numbers in a published page rot silently, and the page keeps being read.** The
  README's frame-time table was measured on 2026-09-10 and survived the host passes moving
  to C two days later: for a week it understated this machine by a third, and at 1080p by
  half, on the same page that quoted Tekken's 10.5 fps and contradicted it. It is now
  generated from `nr_knobs.RATES` by `src/tools/knob_doc.py`, with `src/bench/live_rates.py`
  behind the numbers, and `make test` fails if the page and the table disagree. Sibling
  check: `src/tools/claims_check.py` fails the suite if a withdrawn claim appears outside
  the notes that withdrew it — it found eight on the day it was written. `notes/phase64`.
- **A pinned dependency nobody re-clones is a dead pin.** The README's Vulkan-Headers
  commit did not exist in KhronosGroup/Vulkan-Headers at all, so the build's second line
  failed for every reader from a clean checkout; the local copy has no `.git` and could
  never have shown it. Pin by tag (`--branch v1.4.321`), which fails loudly at clone time.
- **External write-ups are summaries, not sources.** A WebFetch of `weight_spec.json`
  returned plausible-looking shapes with a confabulated label (`block31` as "final
  output stage"). Clone the repo and read the file.
- **Nothing pinned the subgroup width.** SPIR-V 1.6 lets the driver pick it, and ANV picks SIMD16
  where SIMD32 spills; code written for 32 lanes then races, only in the build that spills. Every
  pipeline now requires 32 (`build_pipeline_spec`, 2026-09-27). A kernel that is right only
  sometimes, and only unspecialised, was this.
- **A reset to the remote drops whatever was never pushed.** On 2026-09-23 `master` was
  reset to `origin/master`, and three commits kept on purpose the day before went with it;
  `test_present.c` cited two notes that no longer existed until they were restored on
  09-24. Before resetting a branch to its remote, `git log origin/<branch>..<branch>` — and
  leave a backup ref.

- **Measure with empty swap, a quiet CPU, and the clock warmed.** zram under load spread 1080p
  live runs over 322-463 ms (archive, 09-23). The GPU clock climbs through the first frames
  (`frame_profile.py --warm`), and the graph's time moves up to 44 % between daemon processes while
  staying steady within one (archive, 10-02). Pair and alternate, and quote a band. On Linux the
  governor also clocks down through the gaps between frames, and where it settled carries into
  the next process (B's 320x320 without the hint: 11 ms right after runs with it, 15-18 after A's
  without). libxmx holds the clock since `fe00b06`, so a run with `XMX_LOW_LATENCY=0` measures
  the governor as much as the code (10-18).
- **Shared memory comes in allocation sizes.** A 64-byte array beside a 2 KB stage took every
  tiled GEMM to 4 KB and cost 23 ms of a 720p frame. Mesa rounds each declaration up, and a core
  holds 128 KB between its workgroups: declare exactly an allocation size. Archive, 09-23 and
  09-24; `notes/improve-shared-memory.md`.
- **A fusion moves a write into an earlier dispatch**, so it has to re-check the scratch arena.
  The role table assumes a pass finishes before the next starts (`k16` shares a role with the QKV
  projection's input). Archive, 09-23.
- **The compiler's contraction is not the arithmetic.** `branch + skip * cos` was one fused
  multiply-add inside one kernel and a multiply and an add written inline in another (archive,
  09-26), and Intel's compiler contracted the scalar form and not a four-channel one (archive,
  10-02). Write `fma()` under `precise` where the bits matter.
- **A comparison that holds the change constant proves nothing about the change.** The
  `min_extent` bottleneck bug was "checked" with the pad at 32 on both sides (archive, 09-26).
  When a new test passes, run it once against the old code (archive, 09-19).
- **Instruction counts mislead; knockouts measure.** Replacing each load in turn with a constant
  found window attention's cost in two runs where counts pointed the wrong way twice, and counts
  say nothing across the two compilers. Archive, 09-25 and 10-02.
- **Do not take a game's API from its executable.** `/proc/<pid>/maps` on the running process
  says which renderer it loaded, and whether the layer attached. Archive, 09-16.
- **Never install a desktop shortcut from a tool.** In Plasma 6.7 the registry lives inside KWin,
  and editing it behind KWin's back crashed KWin at the first key. Bind it in System Settings.
  Archive, 09-11.

---

## 5. Layout, commands, repo

The directory map as of September, the regression commands and `nr_frame.py`'s flags and controls
are in the archive. The brief's "Repo layout" is the map, `docs/DEVS.md` the build and the tests
(`make test`, CTest), and `notes/phase10-controls.md` the controls.

---

## 7. Hardware (probed, trust it)

Intel Arc 140V-class Xe2, Mesa ANV, Vulkan 1.4.354, subgroup 32. Six cooperative-matrix
configs, all scope=subgroup, all M=8 N=16; the path is **fp16 × fp16 → fp32** (config 1).
`cooperativeMatrixRobustBufferAccess = false`, so edge tiles need explicit padding.
Shared-memory APU: correctness and capacity are unaffected (141 MiB of weights against
an 11.46 GiB heap); it caps **bandwidth**, already the measured ceiling at 0.7–1.9
TFLOP/s with a naive kernel. `libxmx.c` still memcpys into a mapped HOST_VISIBLE buffer
on every dispatch — on an integrated GPU those copies are free to remove.
