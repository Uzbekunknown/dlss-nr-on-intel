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
kernels' layout per driver, 0.0.7, NVIDIA's own DLL as a reference), and
`HANDOFF-branches-and-reference-until-2026-11-11.md`. They are history: open one when a line here
points there, or before an optimisation, to see whether it was tried.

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

## Where things stand (2026-12-04)

- **It runs on Linux with Mesa and on Windows with Intel's driver**: here on an Arc 140V (Lunar
  Lake), and on players' Arc B- and A-series cards. A Vulkan layer hands each presented frame to a
  daemon that runs NVIDIA's network on the GPU and writes the answer back into the swapchain.
  DirectX 8-11 games go through DXVK. DirectX 12 runs through VKD3D-Proton on Linux, and on Windows
  through a proxy in front of the game's own upscaler, XeSS (`src/xess`, since 0.0.2) or FSR 3.1
  (since 0.0.6), which composes NR's change on the upscaler's output before the interface
  (`mode=after`).
- **Releases are for Windows**: v0.0.1 (`7f9c364`), v0.0.1.1 (`f9ec5f1`), v0.0.1.2 (`2f90064`),
  v0.0.1.3 (`d89563f`), v0.0.2 (`81b0a59`), v0.0.3 (`86a5799`), v0.0.3.1 (`c0b7f9d`), v0.0.4
  (`8232603`), v0.0.5 (`bb9317b`), v0.0.6 (`c473048`), v0.0.7 (`921d975`) and **v0.0.8**
  (`192fdfa`, 12-04, the latest): a ZIP with the setup window, DXVK 3.1.1, both layers, a
  `vulkan-1.dll` proxy, NR's `libxess.dll` as `nr_xess.dll`, NR's `amd_fidelityfx_dx12.dll` as
  `nr_ffx.dll`, and its own Python. What each brought is on its release page. Linux has run
  `make test` green at the code of every release but 0.0.8's, which is green there with
  `6268bf3`, a change only Linux's suite sees (below, 12-04); it builds from source there
  (`docs/DEVS.md`). **0.0.7.5** (`70adb11`, 12-01) was a pre-release: a test build of `newnr` for
  #53's OptiScaler custom upscalers (XMX-SR), its ZIP checked on the stand-in as a release's is.
- **Branches.** `master` (the default), `alchemist` and `newnr` hold 0.0.8 and the notes to 12-04;
  work lands on `newnr` first. 0.0.8 brought, over 0.0.7:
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
    the main line (`one-build`, below, 12-01; on `newnr` since 12-03);
  - the 64- and 128-channel window blocks and the branched feed-forwards in one pass each, a
    128x64 staged build, the window gather on packed loads and 16-byte stores: 11-24 % off the
    network on Intel's Windows driver, where alone they are on by default (below, 12-03);
  - the setup window's list of the PC's games, with the APIs and upscalers their files show and
    NR's way into each, beside choosing the executable; Install NR checked and confirmed first,
    and NR from another release labelled and updated (below, 12-03).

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
- The speed test on the GPU path can land in a slow period of Intel's Windows driver for GPU-only
  work: one run of six read 2-3x slow at render scale 0.4 (below, 12-01). Whether to warm the GPU
  first, or to say the clock in the result, so that a report shows it.
- The render scale's texts for players say a lower scale draws coarser detail; it draws a different
  picture (`phase76`; below, 11-22, later). Whether to say so, and how.
- The steady frame's pipe path in C runs for Vulkan and D3D12 clients, motion included (below,
  11-28, night, and 11-29). Python is left for what is not a steady frame: a
  session's start, a settings change, bars that move, a cut only its float64 sum decides, failures.
  Left: a pipe connection kept across frames (0.15 ms a frame), which needs a daemon serving
  several connections at once (below, 11-26); the daemon's start-up and capture in C, so that a
  release needs no Python.
- Judgements in a game, pending since September: whether render scale 0.9 still looks better than
  1.0 for screenshots (archive, 09-27), and whether Mortal Kombat 1 fits at render scale 1.0 now
  that the daemon needs 0.7-1.2 GiB (it was OOM-killed there on 09-16; archive, 09-26).

**Linux**
- The Linux release (below, 12-07): `linux-release` holds it, on `ci` and checked by GitHub;
  0.0.8.1 is to carry it beside the Windows ZIP, at the owner's word. Not run: a launch from Steam
  itself (this laptop's game disk is full, below), another distribution, a B580 or A-series card
  under Mesa, a DirectX 12 game through VKD3D-Proton.
- Dead or Alive 5 hangs before its first frame with NR's layer while Proton's esync and fsync are
  on, NR on or off; it starts with them off, and without the layer with them on. DOOM and NEEDY
  GIRL OVERDOSE, 64-bit, run with them on. Cause not found (below, 12-07).
- The layer needs glibc 2.38 (`__isoc23_strtol`, `strtoul` and `strtoull`, which glibc 2.38 and
  later substitute under `_GNU_SOURCE`): outside Proton 10's container, on an older glibc, it does
  not load. A build on an older glibc or four calls parsed by hand would lift it (below, 12-07).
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
  `test_gpu_d3d12.py --network` has run it (below, 11-26, night).
- DirectX 12 in other games: only Hogwarts Legacy has run (XeSS 2.0.2.53 and FSR 3.1). The proxy
  takes any XeSS whose exports it carries and reads an older XeSS's execute parameters as 2.0's
  (archive, 10-30). #46: Cyberpunk 2077's XeSS 1.3.0.28 on an A750 never reached the proxy's HELLO,
  cause unknown until its reporter sends `nr-xess.log`. #52: Spider-Man 2's 8-bit XeSS output on an
  A750 is not the finished picture, so NR's change turns its shadows green; the fix (composing at
  the present, or reading that output as linear) is not chosen. #58: Rehaunted (Unreal 5.7's XeSS
  plugin 3.2.0, XeSS 2.0.2.68) on a B580: the player saw NR's counters at 0.0 with XeSS and FSR,
  under DirectX 12 and Vulkan. Its `nr-xess.log` (12-05, issuecomment-7440823170) has NR's
  proxy loaded in the game and its panel working for six minutes, and no `XeSS init:` line: the
  game never set XeSS up through it, so no frame and no daemon. The first report's 2560x1009
  frames (`gpu-shared`, `history=still`) match the player's Tomb Raider in #49, not Rehaunted;
  the second report's daemon log ends with a DirectX 12 game through NR's proxy at 2560x1080,
  render scale 0.45, processed without error (12-05, 06:51 UTC), game unknown. Asked (12-07,
  issuecomment-7462303629): XeSS chosen and the game restarted, the game's config and log if
  still no `XeSS init:`, and which game the 06:51 run was.
- How the proxy reads a 10-bit output (R10G10B10A2 as linear light, `60a7312`) and an 8-bit one
  (display-encoded, even where FSR 3.1 was told its colour is linear): no game has confirmed
  either (archive, 11-20).
- OptiScaler (#38): NR runs in Hogwarts with OptiScaler 0.9.4, from the game's XeSS and from its
  FSR 3, and setup takes OptiScaler's XeSS (`d936d63`, in 0.0.5). Untested: DLSS input through its
  spoofing, its DirectX 11 path, a game with no XeSS of its own, the cut beside its own D3D12 hooks,
  #38's Stellar Blade. OptiScaler v10's custom upscaler folders (`custom/<name>/ffx`, #53): NR's DLL
  for them and setup's place for it (below, 11-27 and 11-28) ran in Hogwarts
  behind AMD's FSR upscaler standing in. Untested: XMX-SR itself, FSR 4 there, and what
  OptiScaler's FSR 4 preset and model hooks miss now that they scan NR's DLL. The 0.0.7.5
  pre-release is with #53's reporter, who has XMX-SR (issuecomment-7288263873, 12-01).
- Games from the Xbox app or the Microsoft Store (GDK, #55): the setup window lists them and
  takes their locked executable as 64-bit, but no such game has been tried, nor whether setup
  can write into their folder (below, 12-03, the list of games).
- FSR 3.1 without OptiScaler: a game with FSR 3.1 and no XeSS, FidelityFX SDK 2.0's loader, FSR's
  own frame generation, and whether setup should offer the choice of upscaler where a game has
  both (archive, 11-12).
- #49's DLL, 310.8.2.0 (a B580 in Tomb Raider 2013), is not in `TESTED_DLLS`, and its network is
  not compared with 310.8.0.0's.
- The bottleneck's weights as E4M3 bytes and the weights by column, on by default on Intel's
  Windows driver: no desktop Arc card or B580 has run them (archive, 11-12).
- The GPU's clock: Intel's Windows driver clocks the bench's GPU-only modes down in some periods
  and holds it up under a game's load (below, 11-22, afternoon). No per-process hint exists, and a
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
- A FAQ in the README.
- INT8 on the bottleneck: the exact kernel (`gemm_staged_int8.comp`) is on `improve-int8`, out of
  the main line since 12-01 (archive, 09-26 and 11-11; below, 12-01, `one-build`). #54 measured an int8 kernel at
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

The Next on Linux of the 0.0.8 entry below, at `newnr`'s head `89ebc47` (0.0.8's code,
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
- **A label corrected below:** the 12-03 entry "Kernel optimisations on Intel Arc 140V" gave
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

## Release 0.0.8 checked on Windows at `192fdfa`; Update NR from 0.0.7 in a DirectX 12 game (2026-12-03, Windows, branch `newnr`)

At the maintainers' word: 0.0.8 is `newnr` with the setup window's list of games, Install NR's
check and Update NR (below), on the 12-03 kernels. Arc 140V, Intel 101.9150, Windows 11, on AC.
Not published: Linux's `make test` comes first this time.

- **The release commit** `192fdfa`: `VERSION` 0.0.8; the README says NR is checked against
  NVIDIA's own DLL (phases 74-76), names #56 and Linux's #48 in the A-series row, installs with My
  games and Update NR, and adds Tomb Raider (2013) from #49 with both networks and Mortal Kombat
  Komplete Edition from 12-03; `docs/RELEASE-QUICKSTART.md` the same A-series sentence;
  `docs/WINDOWS.md` `shrink` since 0.0.7.5.
- **Checks at `192fdfa`**, from empty CMake folders: `build_win.bat` and `build_xess.bat` with no
  warning; CTest 70 of 70 (`test_game_library` the new one); `test_nr_xess` and
  `test_xess_panel` pass; the replays' heads edcbf478 (B 576x1024), df409ac4 (B 320x512) and
  3e37b87c (A 320x512), bit-identical; `run_tests.py --only cpu,gpu` 65 of 69, the four Unix-only
  as before (`test_settled`, `test_ui_mask`, `test_present.py --negative-control`,
  `test_temporal`); publish_check, claims_check, build_check and knob_doc green, `--history` only
  the two old HANDOFF blobs; `git diff --check` clean.
- **The ZIP**, `dlss-nr-windows-0.0.8-x64.zip`: 47 760 356 B, SHA-256
  `1d9b58cf63f414af17599c97c323401bcb38a371fa8711c8bebf4b5061037874`, 1375 files, metadata
  0.0.8 / `192fdfa`, no weights and no NVIDIA file. Checked as a player gets it
  (`rel007-zipcheck.ps1`): both networks out of the 310.9.16 DLL, 940 frames on the stand-in with
  none refused, the speed test, Save report (21 checks, none failing), Remove NR leaving the
  stand-in's folder as before, and the window's self-test (117 controls, 266 keys).
- **Update NR in a DirectX 12 game.** Hogwarts Legacy upscaling with FSR 3 Quality, so through
  NR's `amd_fidelityfx_dx12.dll` (ray tracing on, as the game was set). 0.0.7's checked release
  installed NR there. 0.0.8's list then said "NR needs updating" (0.0.7, DirectX 12); its Check
  passed with the `nr_update` warning and a plan naming 0.0.7's folder, no game file set aside
  anew (AMD's DLL was aside already), the folder writable and 70 MB needed; Install NR and Enable
  NR took the installation over, and the list said 0.0.8. The game, started through Epic (it
  compiled its shaders first, after its update of the day), ran on 0.0.8 from its main menu into
  a save: standing in a dormitory, 122-134 frames through NR in 5 s (25-27 a second) at 1920x1080
  and render scale 0.4, network B at 768x448 in 21 ms, `shrink` on, 37-39 ms from a frame's copy
  to its answer; 5236 frames in all, none declined, no error. WM_CLOSE closed it in 56 s, and
  0.0.8's Remove NR left the executable's and XeSS's folders as they were before 0.0.7's install
  (names, sizes, SHA-256). The game wrote its autosave and options, and turned its own
  `NvidiaRayReconstruction` off in its settings; no crash report.

**Next on Linux:** before 0.0.8 is published, `make test` in both memory modes and CTest at
`newnr`'s head (the maintainers' order). **Next on Windows:** publishing, at the maintainers' word.

## Install NR checks the game first and says what it will do; NR from another release is labelled and updated (2026-12-03, Windows, branch `newnr`)

At the maintainers' word, on the list of games below. Arc 140V, Intel 101.9150, Windows 11.

- **Found on the way:** an installation knew only the release folder that made it
  (`.windows-wizard-owner.json`), and `_owned_installation` refused every other. A player's next
  release goes into a folder of its own and the old one is often deleted, so the game kept NR
  whose daemon, weights and Python were gone, and no release could update it or take it out. On
  this machine DOOM and MKKE have such an installation, from 0.0.1's deleted folder.
- **`installation_state`** compares an installation with this release: every file `_copy_runtime`
  copies (`_runtime_sources`, the same ignore list) by the size and time `copy2` keeps, hashed only
  where they differ, and every file it placed beside the game (the proxy, DXVK, NR's XeSS or
  FidelityFX DLL) by its recorded hash; and whether the folder that made it is still there. The
  owner record carries the release's version from now on (`release-metadata.json`).
- **Install NR and Remove NR take over** an installation another release made for the same
  executable (`_owned_installation(adopt=True)`); for another executable they refuse and name it.
  Turning NR on or off and pacing stay with the release that made it, until Install NR.
- **Check, before Install NR writes** (`validate`): `game_folder_writable` (a file made and
  removed in the game's folder, and for DirectX 12 the upscaler's; Windows' rights, not the
  read-only flag), `game_disk_space` (the runtime's size and 64 MB), warnings `anticheat`
  (EasyAntiCheat or BattlEye beside the game or up to three folders above it) and `nr_update`;
  and a `plan` (where NR goes, which of the game's files it sets aside, the update).
- **The window:** Install NR runs Check first; when it passes (or only Python's packages are
  missing, which Install NR prepares) a confirmation says the game, NR's way in, the folder, the
  files set aside, and each warning, and installs only on OK. The list labels a game whose NR
  differs from this release, or whose release folder is gone, "NR needs updating" (its release
  named: the version, else the old folder's name); choosing it fills in the executable and the
  API NR was installed for, the note says so, and Install NR reads Update NR.
- **Checked:** `test_windows_wizard` 121 (6 new: current until the release changes, another
  release's installation updated and removed, a release folder gone, another executable refused,
  the plan and what the game's folder allows, the write check leaving nothing);
  `test_game_library` 21 (NR from an older release); the window's self-test, 117 controls and 266
  keys (the label, Update NR, the confirmation's text, Check then the word then Install NR, four
  cases); eight mutations of the core and the list and three of the window, each caught. The
  check run through the bridge on MKKE (in a release-like root without the runtime): its
  installation from 0.0.1 taken over, the folder writable, space enough; the confirmation's text
  from that result in English and Russian; nothing left in the game's folder.
- **Update NR in a game, through the window:** the next release is 0.0.8 (the maintainers'
  word); a release folder `dlss-nr-windows-0.0.8` assembled from this tree (`deploy.bat --release
  --skip-build`), with the weights copied in. Mortal Kombat Komplete Edition (32-bit, DirectX 9
  through DXVK) had NR from 0.0.1's deleted folder. That window, driven by a scratch copy of itself
  that picked the game, pressed the button, took the confirmation's OK and skipped the speed test:
  the list said "NR needs updating" and the button Update NR; Check ran, the confirmation said
  "Update NR in Mortal Kombat - Komplete Edition? ... DirectX 9 through DXVK ... came from another
  release (dlss-nr-windows-7f9c364)", Install NR ran, and the list, read again by itself, said "NR
  installed", the button Install NR; 13 s in all. After it: the owner record names 0.0.8 and its
  folder, `installation_state` reads it current, every file NR placed is 0.0.8's, the
  environment names 0.0.8's Python and daemon. Against a snapshot of the game's folder taken
  before: of its 20 top-level files only `vulkan-1.dll`, NR's proxy, changed (0.0.1's DXVK files
  were 0.0.8's bytes already), nothing added or removed, no folder changed, no write check or
  stage left. The old `dlss-nr` is kept beside the logs (not in the tree). DOOM's NR from 0.0.1 is
  left as it was.
- **The game after the update:** MKKE started four times through the 0.0.8 bridge (the window's
  Launch game and Enable NR; a script, not in the tree; the screen unlocked, on AC), its status
  read every 5 s, then Disable NR and WM_CLOSE. With NR on: 586, 578 and 604 frames in about 27 s,
  0 refused, 1920x1200 through DXVK and the GPU path (`gpu-shared`), network A at 768x448 (scale
  0.4), 43-44 ms a frame, the GPU 36 ms of it; the daemon's start-up checks passed (the matrix
  shape exact on 8192 of 8192 values) and it ended with the game. Network A, not B: the weights
  were copied in before Install NR, which keeps a profile's A where B was there before it.
- Once in the four runs the game crashed as it closed, inside DXVK's `d3d9.dll`, with only the
  game's own code on the faulting thread's stack; the maintainers set it aside, and its dump was
  taken out of the game's folder.
- **Not run:** a game the Xbox app installed.

**Next on Linux:** `make test` (Python only). **Next on Windows:** the release.

## The setup window lists the PC's games, with the APIs and upscalers their files show (2026-12-03, Windows, branch `newnr`)

At the maintainers' word: players choose a game from a list, or its executable as before, and see
which graphics APIs it carries. Arc 140V, Intel 101.9150, Windows 11, native Python 3.12.

- **Where the games come from** (`src/tools/game_library.py`, standard library only). Steam's
  `libraryfolders.vdf` and `appmanifest_*.acf` (fully installed only; Proton, the Linux runtimes
  and the redistributables left out); Epic's manifests (`*.item`), and the launcher of 2026
  installed for one user, whose `installations.jsonl` (the last line of an installation) and
  catalog cache (titles) are under `HKCU\Software\Epic Games\EpicGamesLauncher\AppDataPath`;
  GOG's and Ubisoft's registry keys; the Xbox app's `.GamingRoot` at a drive's root and each
  game's `Content\MicrosoftGame.config`; and Windows' list of installed programs, where a program
  counts only if an executable of it draws and reads a gamepad or carries a store's or an engine's
  library (EA's `__Installer`, Battle.net's uninstaller, repacks), store launchers aside. Read in
  DLSS Swapper (GPL-3.0, nothing copied) for the Xbox, EA and Ubisoft formats; Steam's, Epic's and
  the 2026 launcher's on this machine.
- **What a game's files show.** The executable the launcher names, or the one most like the
  game's (it draws, reads a gamepad, is large, has the game's name or initials, is no tool and no
  one API's build); an Unreal starter goes to `<project>\Binaries\Win64`. The labels are the
  import and delay-load tables, a loader named in the file beside a function only that API has
  (`vulkan-1` with `vkGetInstanceProcAddr`), renderer DLLs beside it (Source 2), other builds
  beside it (`MK11_DX12.exe`, `DOOMx64vk.exe`, `bin\x64_dx12`), D3D12's runtime folder, and the
  upscalers' DLLs found where setup's own search finds XeSS. Direct3D 9 beside 11 or 12 in one
  module is PIX's markers and not shown. **Per section 4's trap, an engine's executable is not
  taken at its word:** Unreal's carries every RHI, so its games show Direct3D 11 and 12 only;
  Unity's player, Direct3D 11 (and 12 with its runtime beside it).
- **NR's way in**, first offered: DirectX 12 where the game has XeSS, FSR 3.1 or OptiScaler set
  up; then DXVK for DirectX 8-11; then Vulkan, with the build that draws with it. Otherwise why
  not: OpenGL alone, DirectX 12 without an upscaler NR stands in front of, nothing found, or no
  executable. Also: NR installed (`dlss-nr\game-files.json` beside it), EasyAntiCheat or BattlEye
  beside the game.
- **The window** (`dist-tools/windows-wizard.ps1`): card 1 is the game, with **My games** and
  **Choose the .exe**; a search box, the launchers with their counts, **Only games NR runs in**,
  **Look again**; a row per game with its icon (Steam's own, the Xbox app's, else the
  executable's), its labels (NR's API filled in), its launcher and NR's way or why not. A choice
  fills in the executable and the Graphics API; another API chosen takes that build (DOOM's
  Vulkan one), and a note under it says what the game must do (turn its XeSS or FSR on, run on the
  API chosen). An executable typed in drops the choice. The list is its own job (`windows_wizard.py
  games`), after discover, so the window stays usable; the result is kept in
  `work\windows-games.json` and a game read again when its folder or chosen executable moved.
  Texts in the four languages; the DLL and Python are card 2, the cards renumbered.
- **#55 (a game the Xbox app keeps locked):** `game_architecture` takes an executable that cannot
  be opened, under a GDK game's `MicrosoftGame.config`, as 64-bit, wherever setup read its
  architecture; the list gives such a game DirectX 12 and its folder's upscalers.
- **On this machine** (10 games: 7 Steam, 1 Epic, 2 repacks), 2.4-2.5 s the first time, 0.06 s
  from the cache: Hogwarts Legacy DirectX 12 through XeSS (also FSR 3.1, DLSS), Mortal Kombat 11
  DXVK with `MK11.exe` (its `MK11_DX12.exe` has no upscaler NR stands in front of), DOOM Vulkan
  with `DOOMx64vk.exe`, Counter-Strike 2 DXVK or Vulkan (its render systems), DoA5, MKKE and PES
  2017 DirectX 9 (32-bit), NEEDY GIRL OVERDOSE (Unity) DirectX 11, Wukong's benchmark DirectX 12
  through XeSS, Geometry Dash "OpenGL alone". The Epic launcher and the uninstalled Worms and Guilty
  Gear (registry entries with no folder) are not listed.
- **Checked:** `test_game_library` 20 (new: each launcher's records, the labels, the ways, the
  cache, the chosen game listed once); `test_windows_wizard` 115 (2 new, the locked GDK game);
  `test_windows_wizard_bridge` 8 (the `games` action); `test_release` 22, `test_windows_setup`
  14; the window's self-test, 117 controls and 252 keys (the list from a fixture, its filters and
  choices in four languages); CTest's 13 tools and checks tests on MSVC's build; publish_check,
  claims_check, build_check. Each new test fails on a broken copy (six mutations of the module and
  the core, three of the window). The window run against a release-like root: the list in light
  and dark themes, in English and Russian.
- `windows-wizard.ps1` passed publish_check's 200 KB (226 KB with the list, 244 KB with the check
  before Install NR; most of it the texts in four languages): it is in `DELIBERATE`, one script on purpose, the file NR-Setup.exe runs.
- **Not run:** a GDK game (none here), GOG, Ubisoft, EA and Battle.net games (fixtures only), the
  old Epic launcher's manifests (fixtures only), Install NR from the list into a game, Linux
  (Python only, and `make test` runs the new suite).

**Next on Linux:** `make test` (the new `test_game_library.py` and `test_windows_wizard.py`'s
cases are Python). **Next on Windows:** the next release carries it; a GDK game through it when
a player has one (#55).

## The 12-03 kernels checked on Windows; Mesa keeps its own paths (2026-12-03, Windows, branch `newnr`)

The Next on Windows of the entry below, at `16be595`, under the maintainers' rule for it: where a
change speeds up Intel's Windows driver and may slow Mesa, Windows takes the fast path and Mesa
keeps its own. Arc 140V, Intel 101.9150, Windows 11, on battery.

- **Checked at `16be595`, against `one-build` (`32cefa8`):** MSVC `build_win.bat` and
  `build_xess.bat` with no warning; CTest 69 of 69; `test_window_block`, `test_ffn_fused`,
  `test_frame_execution` and `test_ffn_batch.py --gpu` bit-exact with each switch on and off and
  with every switch at Mesa's default; `test_gemm_e4m3`, `test_gemm_by_column`, `test_glue`,
  `test_global_attention`; `frame_replay.py`'s heads the same in both trees at five fields (B
  576x1024 `edcbf478`, 320x512 `df409ac4`, 1152x1920 `404b5161`; A 320x512 `3e37b87c`, 576x1024
  `46f995cc`), with Windows' defaults and with Mesa's.
- **Four of its changes reached Mesa**, though timed on Windows only: the staged GEMM's window
  gather on its packed loads (`ccfe8c1`); float32 outputs stored 16 bytes at a time (`9dfd313` in
  the fused feed-forward, `2ffc72c` in the staged GEMM); the 128x64 staged build (`2ffc72c`, on for
  every driver); and the branched blocks' feed-forward in one pass (`14f1e92`, on for every
  driver: without the hand-offs and the weights by column it is the plain fused pass, which was
  slower than the two grouped GEMMs at every extent but 720p when it was removed on 11-04). The
  rest already kept to Intel's driver: the wide window blocks need the hand-offs, and the
  32-channel weights by column and the 512-channel E4M3 weights follow that driver's switches.
- **So, on top of them** (`5981040`): constants 12 (`STAGED_WINDOW_PACKED`) and 13
  (`VEC4_STORES`) of `gemm_staged.comp` and `ffn_fused.comp`, and the 128x64 build, on for
  `VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS` alone (`XMX_STAGED_WINDOW_PACKED`, `XMX_VEC4_STORES`,
  `XMX_STAGED_WIDE`: 0 or 1 on any driver); `Runtime.fuse_branched_ffn`, unset, only where the
  fast path runs as `xmx_rec_ffn` decides it (weights by column, the hidden layer in registers,
  the direct epilogue). The 512-channel E4M3 weights need the window gather's packed loads, the
  one loader that reads an E4M3 B beside a gathered A: without them they stay half, and libxmx
  refuses the pair (`test_gemm_e4m3` checks it with `XMX_STAGED_WINDOW_PACKED=0`). With Mesa's
  defaults forced here the runtime takes none of the new paths. `docs/WINDOWS.md` says so.
- **Checked with them:** MSVC with no warning; CTest 68 of 69, `publish_check` failing on
  `libxmx.c` until it was listed (below); the unit tests and the five heads as above, with
  Windows' defaults and with every switch at Mesa's.
- **On `newnr`** (`cf9992f`, `one-build` and these together, built from empty folders):
  `build_win.bat` and `build_xess.bat` with no warning; CTest 69 of 69; `test_nr_xess` and
  `test_xess_panel`; the heads as above; `run_tests.py --only cpu,gpu` 64 of 68, the four
  Unix-only cases failing as at `one-build` (where `test_transfer_resources` failed too, for want
  of its fixture); publish_check (its history: the two old HANDOFF blobs only), claims_check,
  build_check, knob_doc, `git diff --check`.
- **Timed** (`frame_profile.py --warm 25 --runs 5`, device ms, every run its own process; 6 pairs,
  4 with `one-build` first and 2 with the branch first; the clock at 1880-1950 MHz while busy;
  quiet after, not before, as CTest had just ended; one pair straddled a standby of the system and
  reads as the rest):

  | | `one-build` | with the kernels, gated | median |
  | --- | --- | --- | --- |
  | B 1152x1920 | 145.1-157.3 | 110.5-118.4 | -23.7 %, 6 of 6 pairs |
  | B 576x1024 | 37.5-48.9 | 31.4-35.8 | -14.9 %, 6 of 6 |
  | A 576x1024 | 72.4-92.4 | 60.7-74.4 | -19.0 %, 6 of 6 |
  | A 320x512 | 23.7-27.4 | 20.3-26.4 | -11.0 %, 6 of 6 |

  With every switch at Mesa's default (3 rounds, the order rotated), the gated build is level with
  `one-build` (B 1152x1920 160.5-167.8 against 161.9-171.3 ms, B 576x1024 44.4-48.0 against
  45.7-47.5, A 320x512 30.5-31.1 against 30.2-32.1), and `16be595` as it was reads 6.8-8.9 %
  faster on this driver's compiler (B 1152x1920 151.7-157.7): its plain branched feed-forward took
  37-39 ms against the grouped GEMMs' 26-27, and the other three paths more than made that up.
  Mesa's compiler is another; nothing here says how they go there.
- **The XeSS passes (`cce39ea`) are not the same bytes.** SHRINK computes sRGB with `pow` where it
  took the CPU's table, as ENCODE does: in `test_nr_xess`'s shrink cases 154-165 of 73 728
  channels a level away from the CPU (60 with R10G10B10A2), against 0-1 at `one-build`, inside the
  test's one-level tolerance. SPREAD's degree-5 `linear_from` and its rearranged knee move its worst
  error from 0.0078 to 0.0079 (R16G16B16A16) and from 0.062 to 0.063 (R11G11B10). Its gain, by its
  own D3D12 timestamps, is 50-90 us a frame at 4K. Left as it is.
- **`libxmx.c` passed `publish_check`'s 200 KB** with the gates (202 KB; `ea815e9` had trimmed
  comments to keep `16be595` at 199.9 KB). It is in `DELIBERATE` now: the runtime is one
  translation unit on purpose, its state one static struct, and its size is meant.
- **Not run:** Linux; a B580 or an A-series card, where all five paths are on by default (the
  wide window blocks only where the probe agrees); a game.

**Next on Linux:** once it lands, `make test` in both memory modes and CTest; then each path on
Mesa against the default, rounds alternating: `XMX_STAGED_WINDOW_PACKED=1`, `XMX_VEC4_STORES=1`,
`XMX_STAGED_WIDE=1`, and `NR_FUSE_BRANCHED_FFN=1` (the plain fused pass there). A path that is
faster there goes on by default for Mesa too. **Next on Windows:** nothing for this; the next
release carries it.

---

## Kernel optimisations on Intel Arc 140V (2026-12-03, Windows, branch `newnr`)

Optimisation series based on `one-build` (`32cefa8`), measured on Intel Arc 140V (driver `101.9150`, Windows 11) with paired interleaved runs monitored by `gpu_clock.py`.

- **`gemm_staged` `window_a` (`ccfe8c1`):** hoisted `window_a` coordinates and enabled `STAGED_PACKED` gather in `src/gpu/gemm_staged.comp` (`window gather` `-7.91%`, B `1152x1920` `142.05 -> 139.04 ms`). Tested and reverted `Float4Buf` stores (`138.44 -> 139.53 ms`, most `[staged]` calls have `narrow=true`) and direct accumulator epilogue bypassing SLM (`70.52 -> 73.90 ms`, global `coopMatStore` scatter slower than SLM + `Half4Buf.v4`).
- **`C=32` by-column weights & fused epilogues (`28b30b2`, `329bceb`, `9dfd313`):** pre-transposed `C=32` fused weights on upload (`141.98 -> 141.34 ms` on B `1152x1920`), coalesced L1 and block-70 residual/head epilogues in `src/gpu/window_block.comp` through SLM (`window block` `29.91 -> 28.92 ms`), and switched `src/gpu/ffn_fused.comp` float32 stores to 16-byte `Vec4Buf` (`ffn fused` `18.34 -> 17.95 ms`, total `136.94 -> 135.85 ms`).
- **E4M3 weights for `C=512` split blocks (`b1f65ca`):** relaxed `libxmx.c` gather guard (`!(bt & 1u)`) and enabled `NR_WIDE_E4M3="512"` on `SplitBlockWeights` (`-6.0 MB` VRAM on Preset B; B `576x1024` `38.32 -> 37.82 ms`, `-1.30%`; `C<=256` tiers were flat/slower on A `576x1024` due to E4M3 decode ALU).
- **Fused wide Swin attention (`8377f13`):** added `src/gpu/window_block_wide.comp` (`C=64` with `HEADS=2`, `C=128` with `HEADS=4`, `8 KB` SLM `rows`/`projected`, global L1/L2 `coopMatLoad`, `BITS16` storage, controlled by `NR_FUSE_WIDE_WINDOW_BLOCK`, default `1`). Adds `+0.84 s` one-time `Runtime()` init pipeline compile (`2.84 -> 3.68 s`), saving `-6.35%` on B `1152x1920` (`136.34 -> 127.68 ms`), `-4.12%` on B `576x1024` (`37.23 -> 35.70 ms`), and `-5.37%` on A `576x1024` (`72.20 -> 68.32 ms`).
- **Host pipe/submit (`skipped`):** measured Submit-1 + wait gap at `0.591 ms` and named-pipe open vs persistent stream at `~92 us`; left `xmx_frame_run` / `xmx_serve` split unchanged given async `Present N+1` and fallback constraints.
- **XeSS `SHRINK` and `SPREAD` (`cce39ea`):** coalesced `Load4`/`Load2` horizontal fetches, single `kind` branch per pixel, 2x2 division bypass, and ALU sRGB + `rcp(white)` in `SHRINK`; shared `proxy_of`/`knee_gain` `exp`, `linear_from(srgb_of(p)) -> p`, degree-5 minimax `linear_from` polynomial (`max_err 3.24e-5`), `10x10` groupshared residual tile, and early zero-residual skip in `SPREAD`. D3D12 timestamp microbenchmark: `SHRINK` `-1.8%` to `-8.4%` (`2160p->1080p f16` `928.4 -> 878.5 us`), `SPREAD` `-5.1%` to `-9.8%` full-frame (`-16.9%` at `2160p->864p` 25%-edited).
- **`fuse_wide_window_block` graph-key guard (`f68cf5e`):** included `fuse_wide_window_block` (`64`/`128` bits `24-25`) in `xmxres.Runtime.graph_key()` and covered it in `src/gpu/test_ffn_batch.py`.
- **`ffn_fused` block-70 register merge & `DIRECT_EPI` (`1c44768`):** kept the unrounded block-70 upsample+skip merge live in `merged_dir[2][2][4]` and stored via `DIRECT_EPI`, dropping `~177 MB` redundant DRAM reload (`B 1152x1920` `ffn fused` `17.995 -> 15.460 ms`, `-14.09%`, total `128.480 -> 125.605 ms`; `A 576x1024` `ffn fused` `6.635 -> 5.895 ms`, `-11.15%`).
- **Branched `C=64/128/256` FFN fusion (`14f1e92`):** re-enabled `NR_FUSE_BRANCHED_FFN` (`graph_key` bit `15`) using pre-transposed by-column weights, `IN_REGS`, `DIRECT_EPI`, full `24 KB` SLM staging for `C=64` (`0x400000`), and ping-pong/chunked `32`-hidden-col SLM staging for `C=128` (`0x10000000`) / `C=256` (`0x20000000`) specialized into `SPECIALIZED_FLAGS`. Paired A/B (`off -> on`): B `1152x1920` `126.180 -> 115.730 ms` (`-8.28%`), B `576x1024` `35.720 -> 32.760 ms` (`-8.29%`), A `576x1024` `68.785 -> 61.640 ms` (`-10.39%`), A `320x512` `23.560 -> 21.875 ms` (`-7.15%`).
- **`gemm_staged` `128x64` wide tile (`2ffc72c`):** generalized `src/gpu/gemm_staged.comp` and `src/gpu/qkv_epilogue.glsl` for `BM=128, BN=64, BK=32, WARPS=8, WARPS_N=2` (`gemm_staged_wide.spv`, controlled by `XMX_STAGED_WIDE`, lazy init) when `M >= 128`, `N % 64 == 0`, `K >= 256`, `((M+127)/128)*(N/64) >= 48` WGs, and `N % 192 == 0` for QKV. Measured software-pipelining (`pipe1`/`pipe2`/`pipe3`) and `STAGED_BK=64` on `64x32` first (`1950 MHz` microbenchmark + `frame_profile`), kept only `128x64` (`>= 48` WGs guard). Paired A/B (`off -> wide`): B `1152x1920` `116.370 -> 109.325 ms` (`-6.05%`, `640x4096x1024` `6.02 -> 4.13 ms`, `640x3072x1024` `5.06 -> 3.48 ms`, `640x1024x4096` `5.74 -> 4.71 ms`), B `576x1024` `32.570 -> 32.270 ms` (`-0.92%`), A `576x1024` `61.770 -> 60.560 ms` (`-1.96%`), A `320x512` `22.015 -> 21.590 ms` (`-1.93%`).
- **Cumulative A/B (`one-build` `32cefa8` vs `2ffc72c`):**
  - `frame_replay.py`: `bit_identical: true` and matching `head_sha256`/`changed_head_sha256` across branches on A `320x512` (`3e37b87c1952`/`29d613d2ed5b`) and A `576x1024` (`46f995cc912f`/`1d2f6e14e3e8`, first written as B's, corrected on 12-04; `replay` median `80.46 -> 63.04 ms`).
  - `frame_profile.py` (4 interleaved pairs each): B `1152x1920` `140.670 -> 107.100 ms` (`-23.86%`, wall `148.615 -> 115.025 ms`, `-22.60%`), B `576x1024` `38.035 -> 32.175 ms` (`-15.41%`, wall `41.800 -> 36.020 ms`, `-13.83%`), A `576x1024` `74.990 -> 60.490 ms` (`-19.34%`, wall `80.230 -> 65.915 ms`, `-17.84%`), A `320x512` `24.370 -> 21.470 ms` (`-11.90%`, wall `28.650 -> 26.075 ms`, `-8.99%`).
  - `gpu_frame_stages.py --interleaved --warm 16 --samples 16 --case 1280x720@0.4`: `exact_output_parity: true` and matching 12-frame `output_sha256` across branches; `gpu-device-c` median `24.532 -> 22.293 ms` (`-9.13%`; `network_ms` `23.129 -> 20.355 ms`, `-12.00%`).
  - Remaining leads: lazy/selective `window_block_wide` init, eliminating `window_block_wide` & `global_attention` softmax SLM barriers via `subgroupShuffleXor` / weight caching, `vec4` coalescing in `resident.comp` (`upsample add`, `e4m3 half`, `pool2`), and `ENCODE`/`COMPOSE` tuning in `nr_xess.hlsl`.

**Next on Linux:** run `make`, `make test`, and `XMX_STAGING=1 make test-gpu` if validating these kernels on Mesa. **Next on Windows:** review and merge the verified optimisations into `one-build` / `newnr`.

---

## The one build on Windows: `build_win.bat` through CMake with MSVC, against the old build, and a release from it (2026-12-01, Windows, branch `one-build`)

The Next on Windows of the entry below, at `2c15dad`. Arc 140V, Intel 101.9150, Windows 11, on
battery; MSVC 14.44 with Visual Studio Build Tools 2022's own CMake 3.31.6 and Ninja (its "C++
CMake tools for Windows"); Vulkan SDK 1.4.357.

- **One change: the configure needs a Python.** `CMakeLists.txt` registers the tree's Python
  checks (`find_package(Python3 REQUIRED)`), so the first `build_win.bat` stopped at the
  configure: this machine has no Python in the registry, and `python.exe` on `PATH` is the
  Store's stub. The old `build_win.bat` needed none. It now hands CMake the interpreter
  `NR_PYTHON` names (`-DPython3_EXECUTABLE`), the one with NumPy that `deploy.bat` and the daemon
  take; without it CMake looks as before, and the error line says to set `NR_PYTHON`.
  `docs/WINDOWS.md` says so.
- **Built** from empty build folders with `NR_PYTHON` set: x64 and x86 in 25 s, no warning. Every
  fixture compiles with MSVC, the seven new ones too, so no source changed.
- **Against the old `build_win.bat`**, built at `newnr`'s head (`7b2dd30`) and at `5bcc2ad` (INT8
  out with the old build, so this branch's own sources):
  - `dumpbin /exports`: `libxmx.dll` 122 names, `5bcc2ad`'s (`newnr`'s 124 add `xmx_int8_init`
    and `xmx_rec_gemm_int8`); `libnr_image.dll` 11, `libnr_alloc.dll` 5, `nr_layer.dll` and
    `nr_layer32.dll` 3, `nr_vulkan_proxy.dll` and `nr_vulkan_proxy32.dll` 265: the same names.
  - `dumpbin /dependents`: the same for every binary. No VCRUNTIME, MSVCP or UCRT DLL (the static
    runtime). `libnr_image.dll` takes `VCOMP140.DLL`, MSVC's OpenMP, as it did
    (`docs/WINDOWS-PORT.md`); `libxmx.dll` and the probe take `vulkan-1.dll`; the layer and the
    proxy neither. The 32-bit pair is x86.
  - Each binary is 0.5-1 KB larger: CMake's link embeds its default manifest, `asInvoker` alone,
    as a `.rsrc` section.
  - The 28 shaders both make are the same bytes. CMake adds the three `_f64` image shaders, which
    a release needs and the old build left to be compiled by hand. The old build also made
    `gemm_coopmat_batched.spv` and `gemm_coopmat_f16acc.spv`, by-products of its loop over the
    sources that nothing loads (`gemm_batched.spv` and `gemm_f16acc.spv` are their builds).
  - The same speed: `frame_replay.py`, B at 320x512, 3 pairs a run, six runs alternating the two
    builds of `5bcc2ad`'s sources: the captured graph 12.8-13.2 ms with the old build and
    12.2-13.9 with CMake's, the blocks one by one 31.2-35.7 and 25.1-32.4, the one submission
    14.5-14.9 and 14.3-17.4. The same heads.
- **CTest** in `work\cmake-msvc`: 69 of 69 in 8 min, the 72 that MinGW's build registered at the
  12-01 landing less the three INT8 tests.
- `build_xess.bat` with no warning; `test_nr_xess` all passed, `test_xess_panel` no failure.
- `frame_replay.py`'s heads as on Linux: B 576x1024 `edcbf478`/`acbd05d9`, 320x512
  `df409ac4`/`b6d9870b`, A 320x512 `3e37b87c`/`29d613d2`, its three modes bit-identical.
- `run_tests.py --only cpu,gpu` 63 of 68, failing the five that failed at the 12-01 landing (Unix
  socket paths and Linux-built fixtures). `test_surface_policy`, which failed with the old build
  for want of its fixture, passes.
- publish_check, claims_check, build_check, knob_doc, `git diff --check`.
- **A release from it** (`deploy.bat --release`, which runs the new `build_win.bat`; version
  0.0.7.5, source `2c15dad`): its 1368 files are the 0.0.7.5 pre-release's 1380 less the twelve
  INT8 files (their sources, tests, benches and `gemm_staged_int8.spv`). Its ZIP, checked on the
  stand-in as a player gets it: Check, Install with both networks out of the 310.9.16 DLL, 501
  frames with 0 rejected and 0 errors, the speed test, Save report with 19 checks and none
  failing, Remove NR leaving the folder as before, and the window's self-test (105 controls, 218
  keys). Its frames took 28 ms of GPU against 0.0.7.5's 9 on the same stand-in, prep and compose
  slower with them; likely the driver's slow state for GPU-only work (below, 12-01, the speed
  test), not the build: the shaders are the same bytes and the A/B above is level.
- **Not run:** a game; Linux, where nothing changed (`build_win.bat` and `docs/WINDOWS.md`).

**Next on Linux:** nothing. **Next on Windows:** the merge into `newnr` at the maintainers' word.

## One build description, CMake, on Linux and Windows; INT8 out of the main line; the test rules (2026-12-01, Linux, branch `one-build`)

At the owner's word, two of `cleanup`'s three proposals of 11-05 and the test rules it left open,
on a branch of `newnr` (`7b2dd30`, which also carries `ARCHITECTURE.md`'s two corrections). Arc
140V, Mesa 26.2.7, Linux 7.2.15.

- **INT8 out** (`5bcc2ad`): its two kernels, libxmx's `xmx_int8_init`/`xmx_rec_gemm_int8` and
  `Runtime.gemm_int8`, `int8_quant.py`, `gemm_runner` (only its tests used it), three tests and
  four integer benches; `improve-int8` has them all. libxmx no longer asks for `shaderInt8` or the
  two 8-bit access features: no shader it builds uses an 8-bit type. setup.bat's and
  `windows_wizard_core.SHADERS`' lists lose `gemm_staged_int8.spv`. B's heads at 320x512 the same
  (`df409ac4`, `b6d9870b`) under Khronos validation, no message.
- **One build.** `CMakeLists.txt` is the only build description, for Linux, MSVC and MinGW. The
  Makefile drives it (`make`, `make test`, `test-gpu`; `make layer`, `layer32` and `probe` for the
  tools that build one piece; `NR_IMAGE_ARCH`, `LAYER32`, `CMAKE_ARGS` passed on). `build_win.bat`
  finds MSVC and CMake and runs it twice: x64 into `work\cmake-msvc`, and with `NR_LAYER_ONLY` and
  the x86 tools into `work\cmake-msvc32` (`nr_layer32.dll`, `nr_vulkan_proxy32.dll`).
  - Taken over from `build_win.bat`: the static runtime (`/MT`); C without NDEBUG, C++ with it;
    `/std:c11` for libxmx and the probe only; `/utf-8` and `/we4013` for the layer's C,
    `VK_NO_PROTOTYPES` and ImGui's maths operators for its C++; `nr_image.c` through the C++ front
    end with `/openmp`, `/fp:precise` and `NR_F16C`; the export lists of libxmx and libnr_image
    written from their sources at each build (`tools/msvc_exports.cmake`, the PowerShell regex's
    job, the same 122 and 11 names the Linux libraries export); the layer's and the proxy's
    `.def`, no `vulkan-1.lib` in either; the menu's objects compiled once, all of them in the
    layer, a static library for its fixtures; `menu.spv` and `menu_rgb10a2.spv` at vulkan1.0;
    NR-Setup.exe; the same fixtures.
  - New with MSVC: the seven fixtures only MinGW built (`test_surface_policy`, `test_gpu_bridge`,
    `_rpc`, `_rpc_native`, `test_device_teardown`, `test_gpu_only`, `test_gpu_d3d12`), so CTest on
    MSVC's build registers what MinGW's did; CMake's own `/DWIN32 /D_WINDOWS`. The layer is
    `nr_layer.dll` with MinGW too (was `libnr_layer.dll`; `test_gpu_present.py`'s default
    follows). MinGW's build is otherwise as it was.
  - `build_check.py` checks the one build: every shader the runtime, the layer and a release name
    is built by CMake from a source that is there, CTest registers `make test`'s scripts, the
    native passes' flags with gcc and with MSVC (the open item on `build_win.bat`'s floor), and
    neither the Makefile nor `build_win.bat` compiles anything itself. Nine broken copies, nine
    failures.
- **The test rules** (the owner, 12-01; "Rules for every change" above): the second memory mode as
  `XMX_STAGING=1 make test-gpu`; CTest on Linux when `CMakeLists.txt` changes; on Windows CTest
  on MSVC's build, and MinGW no longer required.
- **Checked on Linux:** a build from an empty `work/cmake` in 19 s with no warning; the 29
  shaders byte for byte what the Makefile built; the libraries the same bytes across this
  branch's comment edits; `make test` 71 of 71, `XMX_STAGING=1 make test-gpu` 41 of 41 (the seven
  suites that print the mode saying `staging=True`), CTest 70 of 70; `frame_replay.py`'s heads as
  before (B 320x512 `df409ac4`/`b6d9870b`, 576x1024 `edcbf478`/`acbd05d9`, A 320x512
  `3e37b87c`/`29d613d2`). The MSVC branch configured and generated with clang-cl standing in for
  cl (no Windows SDK here, so nothing compiled): Release's flags per target as above, the x86
  configure building exactly the two DLLs.
- **Not run:** anything on Windows. Whether every fixture compiles with MSVC, the DLLs' exports
  and dependencies against `build_win.bat`'s, and a release from it are the Windows side's.

**Next on Linux:** nothing. **Next on Windows:** on `one-build`, `tools\build_win.bat` with no
warning (Visual Studio's "C++ CMake tools", or CMake on PATH); then against a build of `newnr`'s
old `build_win.bat`: `dumpbin /exports` of `libxmx.dll`, `libnr_image.dll`, `nr_layer.dll`,
`nr_vulkan_proxy.dll` the same names, `dumpbin /dependents` no MSVC runtime DLL; `ctest
--test-dir work\cmake-msvc`, `build_xess.bat`, `run_tests.py --only cpu,gpu`, `frame_replay.py`'s
heads, and a release on the stand-in. A fixture MSVC refuses is fixed in its source. Then the
merge into `newnr` at the owner's word.

## Linux at `newnr`'s head: the suite, CTest and the shape check green on Mesa; the register hand-offs refused there, and slower if forced (2026-12-01, Linux, branch `newnr`)

The Next on Linux of the entries below, at `2e6f115`. Arc 140V, Mesa 26.2.7, Linux 7.2.15.

- **Green:** `make` with no warning; `make test` 74 of 74 (3 min 26 s) and `XMX_STAGING=1 make
  test` 74 of 74 (3 min 33 s, the seven GPU suites that print the mode saying `staging=True`);
  CMake with no warning, CTest 73 of 73. 0.0.7.5's C, shaders and layer are these:
  `70adb11..2e6f115` changes only Python, tests and docs (the shape check, the speed test).
- **The shape check (#48) here:** the daemon's start-up check says `matrix shape: float16 8x16x16
  into float32 exact on 8192 of 8192 values`, with the default kernel, with `XMX_PREFER_TILED=1`
  and with `XMX_STAGING=1`; the whole check, Python's start and both probes, 0.49 s.
- **The hand-offs (11-30): Mesa's probe says no, rightly.** `XMX_WINDOW_IN_REGS=1` and
  `XMX_FFN_IN_REGS=1` stop at init with "failed the driver fragment layout probe". At 32 lanes Mesa
  keeps an 8x16 float32 accumulator as the probe expects (lane l column l & 15, element e row
  (l >> 4) + 2e), but an 8x16 A operand and an 8x16 half accumulator in pairs along K: lane l holds
  columns 2(l & 7) and 2(l & 7) + 1 of rows l >> 3 and (l >> 3) + 4 (a 16x16 B: column l & 15, its
  rows in pairs). So a float32 result handed on element by element is scrambled: past the probe (a
  local build, not kept), `test_window_block` differs in 2048 of 2048 values and `test_ffn_fused`
  in 1914 bytes.
- **Nor would they pay there.** Forced past the probe, so with wrong values and with no re-layout
  to pay for: `frame_profile.py --warm 25 --runs 5`, the device's ms, every run its own process, off
  / on / on with `XMX_WINDOW_BITS16=1`, the order reversed each round, 4 rounds, the clock at 1950
  MHz while busy, the GPU and CPU quiet (the script is not in the tree):

  | | off | on | on, 16-bit |
  | --- | --- | --- | --- |
  | B 320x512 | 14.40-15.23 | 15.80-17.03 | 15.78-16.58 |
  | B 448x768 | 26.80-26.85 | 30.46-32.26 | 29.90-30.60 |
  | B 576x1024 | 43.33-43.97 | 49.01-50.01 | 48.42-49.10 |
  | A 320x512 | 29.88-30.56 | 32.05-34.33 | 32.26-33.26 |

  - Slower in 32 of 32 pairs: B's network 8-15 % by the median, A's 10-11 %.
  - The window block 38-50 % slower (B 576x1024 11.0 -> 16.2-16.5 ms), in each of its layouts:
    16.4 ms with 16 KB (`XMX_WINDOW_SLM_MODE=0`), 18.3 with 12, 16.5-16.7 with 8 (two rounds at
    576x1024). Not spills: Mesa compiles its hand-off builds with none (3-6 without), 207-215 live
    registers against 263-275, 6-10 % more instructions and -1 to +4 % of the compiler's cycle
    estimate.
  - The fused feed-forward level: -8 to +8 % by the median, as far apart as its two identical
    builds (on, and on with the window block's 16-bit build) read.
- **So they stay off on Mesa**, as libxmx has them: on by default on Intel's Windows driver alone,
  the probe not run elsewhere unless asked. A Mesa build re-laying each result through a half
  accumulator, whose order is the A operand's there, would start from these numbers: not worth it.
  libxmx's comment and `docs/WINDOWS.md` say so; libxmx builds to the same bytes with the comment.
- **Not run:** a game on Linux.

**Next on Linux:** nothing owed. **Next on Windows:** nothing for this.

## The speed test along a game's path on the GPU; the daemon checks NR's matrix shape at start-up (#48) (2026-12-01, branch `newnr`)

Two of the open items, at the maintainers' word: `dec779d` (the shape check) and `7eb9e6f` (the
speed test). Arc 140V, Intel 101.9150, Windows 11, on battery.

- **The speed test on the GPU path.** The setup window's speed test (`src/bench/speed_test.py`)
  handed each frame to a daemon over its pipe, and no `NR_` setting reached that daemon: the CPU's
  path, while a Windows release keeps a game's frames on the GPU (setup's GPU path, `NR_GPU_IMAGE`
  and `NR_GPU_TRANSPORT`). So at 1920x1080 its round trips read 10-20 ms worse than a game waits
  for. Now `--path`:
  - `gpu`, Windows' default: the daemon's pipeline in the test's own process, with the settings a
    game's daemon starts with. Each frame is put into a device buffer first, untimed, as a game's
    is already on the GPU, and goes through `GPUImagePipeline.process_device` (the frame in C).
    The round trip is the frame from its first submission to its answer, and the network's time
    and the passes' are the pipeline's own. Left out: the 144-byte request a game sends over the
    pipe and the copy into its swapchain.
  - `pipe`: as before. The path of a game whose frames cannot stay on the GPU, and Linux's
    default.
  - Setup asks for `gpu` where the profile's GPU path is on and `pipe` where it is off
    (`windows_wizard_core.speed_test`). The result says its `path`, and so does Save report's
    digest (`player_reports.digest`); none before, when every test took the pipe.
    `docs/SETTINGS.md` says so (`knob_doc.py`).
- **Measured**, B, the test's own 15 frames after 5, four runs on each path: two back to back with
  the order alternated, then each after a minute's idle, the order alternated, and one more on
  `gpu` after five minutes' idle. Median round trip in ms, the network's own in brackets (each
  path's own figure: the pipeline's on `gpu`, the daemon's split on `pipe`):

  | | `gpu` | `pipe` |
  | --- | --- | --- |
  | 640x360 at 0.4 | 10.1-11.5 (8.5-9.4) | 12.1-13.1 (9) |
  | 1280x720 at 0.4 | 13.7-16.0 (11.5-13.5) | 21.3-22.7 (12-13) |
  | 1920x1080 at 0.4 | 28.8-31.3 (25.9-28.0) | 43.7-45.9 (24-25) |
  | 1920x1080 at 1.0 | 145-155 (138-148) | 169-217 (142-183) |

  - A at 1920x1080 and 0.4: 49.0 (46.1) against 68.2 (46), one run each.
  - The GPU ran at 1950 MHz while busy in every run after idle, and at 1650 in one of `pipe`'s
    (Level Zero, 0.1 s samples).
  - **One run on `gpu` read 2-3x slower** at render scale 0.4, the first of the day's six there
    (not in the table): B's 320x320 field in 32.5 ms against 8.5-9.4, 1920x1080 at 0.4 in 46.0
    against 28.8-31.3, and its cases at 1.0 came back to within 10 %. Not the idle before it:
    the runs after a minute's and five minutes' idle read fast. It looks like the driver's slow
    state in GPU-only work, which comes in periods (below, 11-22, afternoon) and which the
    pipe's host path did not show then. A test that lands in one reads slow at 0.4.
- **The matrix shape at start-up (#48).** Under Mesa an A750 computes the float16 8x16x16 shape
  wrong (127 of 128 values at 32 lanes; archive, 11-21), and libxmx runs that shape on a device
  that does not offer it (`shape_unoffered`), so a game there got a wrong picture without a word.
  - `nr_daemon.check_device` (was `check_half_rounding`) adds a second probe to the child process
    that checks the half rounding (`--device-probe`, was `--half-probe`). It multiplies small
    integers, 128x64x256 through `Runtime.gemm`, whose products and sums float32 holds exactly,
    and compares with numpy, on every device. Those extents take the staged kernel, or the tiled
    one where `XMX_PREFER_TILED` asks.
  - One value off and the daemon stops before the model loads. Its reason is the probe's line,
    `FAIL: this GPU computes NR's matrix shape ... wrong ...`, which names #48 and
    `NR_SKIP_SHAPE_CHECK=1`. That variable runs it anyway, and the log says so. The line is written
    once: the daemon's standard error is the same log.
  - The speed test's GPU path and `gpu_frame_stages.py` run the same check first. Setup's status
    tells this failure from the rounding's (`shape_probe`). `docs/DEVS.md` and
    `docs/WINDOWS-QUICKSTART.md` say so.
  - Here: exact on 8192 of 8192 values, with the default kernel and with `XMX_PREFER_TILED=1`. The
    child takes 1.46-1.50 s against 1.45-1.46 for the half probe alone (3 rounds).
- **Checked:**
  - `test_daemon.py`, new: an exact product passes; one wrong value refuses, naming #48 and the
    variable; that verdict is the daemon's reason and is not printed twice; with both probes
    skipped no child starts;
  - `test_windows_wizard` 113 (1 skipped), new: the shape's FAIL is not taken for the rounding's,
    and its line is read when it holds and when it is skipped; the speed test's path follows the
    profile's GPU path;
  - `test_player_reports` 8 (a digest keeps the path, an older report has none), `test_release`
    22 (5 skipped);
  - each new test fails on a broken copy, five mutations: the probe ignoring a wrong value, the
    verdict printed twice, the verdict lost, the shape's FAIL read as the rounding's, the shape's
    line not read;
  - `run_tests.py --only cpu,gpu` 65/71: the five failing as before (Unix socket paths,
    Linux-built fixtures), and `test_present.py --negative-control`, which fails the same way at
    `8c680fb` on this machine now (no `AF_UNIX` in Windows' Python, its fixture built on Linux
    only);
  - publish_check, claims_check, build_check, knob_doc, `git diff --check`. No C changed, so
    MSVC's build is `8c680fb`'s and CTest did not run.
- **Not run:** Linux, where Xe2 offers the shape and the probe should pass; an A-series card
  under Mesa, where it should refuse (only a stand-in runtime has refused); a B580 or an A-series
  card on Windows; a game; the setup window itself (its core ran in the suite).

**Next on Linux:** fetch and fast-forward; `make test` in both memory modes (`test_daemon.py`
changed). The daemon's start-up log should now say `matrix shape: float16 8x16x16 into float32
exact on 8192 of 8192 values`. **Next on Windows:** nothing for this; the next release carries
it, and its speed test reads lower round trips than 0.0.7's.

## `shrink`, the steady frames in C and the register hand-offs on `newnr` together; shrunk frames run in C (2026-12-01, branch `newnr`)

The three entries below landed on `newnr` on 12-01, in this order: `shrink` (to `ceb4f35`), the
steady frames in C (`afd72fc`, `f8fe2ad`), and the hand-offs through registers (`287b955` to
`210ea36`). Between the second and the third, `892fea0` lets the steady frames take shrunk frames.
Arc 140V, Intel 101.9150, Windows 11.

- **Shrunk frames in C.** With `shrink` on by default, every D3D12 frame below render scale 1
  says SHRUNK (byte 136 gains 4), and `xmx_serve` took byte 136 only as the game's word (0, 2 or
  3), so each such frame went back to Python. `serve_d3d12` now reads the word without SHRUNK, and
  takes a frame only where SHRUNK is as the frame that armed the loop had it; its log line says
  ` shrunk`, as Python's does. `serve_c` gives the table, and a frame handed back, the settings at
  scale 1 (`_AtScaleOne`) when the armed frame was shrunk. `test_gpu_transport` has the case, and
  it fails with the wrapper taken out.
- **The same bytes, the stack against each piece.** The halo recording (200 frames through the
  XeSS proxy, mode=after, B at 0.4, a warm-up pass first; the script is not in the tree):
  - with shrink, the stack with the steady frames in C, the stack with every request in Python
    (`NR_SERVE_C=0`) and `shrink` alone gave the same 793 of 793 files;
  - without shrink, the stack and `shrink` alone gave the same 793;
  - with shrink, `xmx_serve` answered 186 of the 198 frames, and all 198 ran the C frame;
    `shrink` alone ran its motion frames in Python's joined frame. The proxy's copy to the answer
    took 32 ms against 34.
- **Checked at `210ea36`:**
  - MinGW CMake (none of its warnings in `libxmx.c` or `src/xess`) and CTest 72/72; MSVC
    `build_win.bat` and `build_xess.bat` with no warning;
  - `test_nr_xess`, `test_xess_panel`, `test_gpu_transport` 71, `test_image_pipeline.py
    --full-model`, `test_gpu_d3d12.py --network`;
  - `frame_replay.py`'s heads as before (B 576x1024 `edcbf478`, 320x512 `df409ac4`, A 320x512
    `3e37b87c`); `test_window_block` and `test_ffn_fused` with each switch on and off,
    `test_glue` and `test_global_attention`, bit-exact; `gpu_frame_stages.py` exact at
    1280x720@0.4 and 1762x992@0.5;
  - `run_tests.py --only cpu,gpu` 66/71, the same five failing as before (Unix socket paths and
    Linux-built fixtures);
  - publish_check, claims_check, build_check, knob_doc.
- **Not run:** a game on the whole stack; Linux.

**Next on Linux:** fetch and fast-forward; `make test` in both memory modes and CTest at `newnr`'s
head (all three pieces change `libxmx.c`, and `nr_daemon.py`, `nr_gpu_transport.py`,
`gpu_image_pipeline.py` and `xmxres.py` changed); then the hand-offs on Mesa (the 11-30 entry
below). **Next on Windows:** the test build for #53 went out as the 0.0.7.5 pre-release (12-01);
a release next.

## mode=after hands the daemon a smaller frame (`shrink`, on by default); mode=deferred kept as an option (2026-12-01, branch `newnr`)

Four commits of 11-22, rebased onto `newnr` on 11-30: `5934d44` (the deferred scheme's offline
prototype), `86661eb` (`mode=deferred`), `a6489c4` (`shrink=1`), `e9c5a81` (`shrink` on by
default). Run in Hogwarts Legacy on 12-01 and kept on by default. Arc 140V, Intel 101.9150,
Windows 11.

- **Why.** mode=after hands the daemon the upscaler's whole output, though the network runs at the
  render scale's field anyway: at 1440p and 4K the passes around the network and the frame's way
  to the daemon cost more than they need to.
- **What `shrink` does.** Below render scale 1, SHRINK makes the output the very frame the daemon
  would make of it (`nr_daemon.py` `resample` on display levels: a block mean where the extent
  divides, a bilinear sample otherwise). The FRAME says so (protocol 3's `driver_uuid[8]` gains 4,
  SHRUNK), and the daemon takes it at render scale 1 (`_AtScaleOne`), so it is not made smaller
  twice; its frame line says `shrunk`. In the continuation SPREAD reads the daemon's residual
  bilinearly at each output pixel, adds it to the pixel's own display level and lays the
  difference on in linear light, as COMPOSE does.
  - The proxy reads `render_scale` and `min_extent` as `Settings.refresh` does (the file
    NR_SETTINGS names, the panel's `.live` preview over it), once a second in the cut's worker;
    `render_frame` and `field_area` are `nr_frame.py`'s `render_extent` and `network_geometry` in
    C. A new scale is a new frame, so a new session.
  - At scale 1, with no settings file, an 8-bit output or the edit cache, the cut is mode=after's
    as before. `shrink=0` in `nr-xess.txt` turns it off; it is read once, at the proxy's start.
- **The picture is mode=after's.** On a recorded Hogwarts scene with halos at its edges (B,
  0.4348): 0.52 levels rms from mode=after, where two runs of mode=after differ by 0.51; the
  change's correlation with the reference 0.758 against 0.760; no halo.
- **Timed** (the `r1` recording enlarged to 1440p and 4K, B, the same fields, 3 rounds
  alternating, quiet, the clock at 1924-1938 MHz): 61.8-61.9 ms a frame against mode=after's
  66.3-66.6 at 1440p, 133-137 against 148-158 at 4K.
- **`mode=deferred`** (opt-in; setup does not offer it). NR answers the colour the upscaler was
  given, at the render extent, as with mode=before; CARRIER writes its edit as a log2 ratio in half
  floats, a second XeSS context of the proxy's own enlarges it with the game's vectors, depth and
  jitter, and LAY lays it on the output. It takes away the red glow mode=before spread round an
  emissive eye, but in Hogwarts (11-22) the halos at edges stayed as with mode=before: on the halo
  scene it flickers 50 % more at edges than mode=after (3.38 against 3.13 levels, XeSS alone 2.63)
  and draws a light rim along the hair. Their cause is NR's answer on the raw jittered render
  frame, which deferred shares with before, so shrink and not deferred answers after's cost.
  Intel's Windows driver rounds `f32tof16` toward zero, so CARRIER rounds itself.
  `proto_deferred_xess.c` is its offline prototype, in no release.
- **Checked** after the rebase (11-30):
  - MSVC with no warning; `test_nr_xess` all passed (the daemon's frame and field for 32 pictures
    against `nr_frame.py`'s, the settings' rules in 11 steps, shrink by 2 and by 1.5625 against the
    CPU, an 8-bit output taken plain and not said SHRUNK); `test_xess_panel`; `test_gpu_transport`
    59; `test_image_pipeline` 10;
  - MinGW CMake (198 warnings as at 0.0.7, none in `libxmx.c` or `src/xess`) and CTest 72/72;
    `test_gpu_d3d12.py --network`, 0 validation errors;
  - the halo recording (200 frames, mode=after, B, 0.4) through the branch before the rebase and
    after it: 793 of 793 files the same, with shrink and without. Shrink against the full frame
    differs in 198 of the 200 outputs, so the check tells them apart; 198 frames went shrunk, 0
    without it; the proxy's copy to the answer 31-32 ms with shrink against 34-35.
- **Hogwarts Legacy (12-01):** a release root from `e9c5a81`, the FSR 3.1 proxy in front of the
  game's FSR 3 Quality (1281x721 -> 1920x1080), B at 0.4, the GPU path with motion. The machine
  was not quiet, so frame rates are not compared.
  - Shrink on: 1920x1080 made 768x432 (network 768x448); 7199 of 7297 frames shrunk, the other 98
    at scale 1; 0 declined, 0 errors; prep 2.02 ms, compose 0.45.
  - The panel's scale slider moved from 0.15 to 1.0 and back: the proxy followed within a second,
    each frame the daemon's own for its scale (320x180 at 0.15, 1650x928 at 0.85, the whole output
    at 1.0). In between the daemon ran a frame at the size it came in.
  - Shrink off: the full 1920x1080 to the daemon; prep 2.74 ms, compose about 2.0; 0 errors.
  - The picture looked the same either way; kept on by default. Remove NR left the game's folders
    as before.
- **Not run:** a desktop card at 1440p or 4K, where it saves the most; a game through XeSS with
  shrink (only the recording); Linux, where `src/xess` is not built (`_AtScaleOne` is the daemon's
  everywhere).

**Next on Linux:** `make test` in both memory modes: `nr_daemon.py`, `nr_gpu_transport.py` and
`test_gpu_transport.py` changed. **Next on Windows:** nothing for this; the next release carries it.

## The window blocks' and fused feed-forwards' hand-offs through registers (2026-11-30, branch `newnr` since 12-01)

An experiment with the two fused kernels, checked and timed on Windows on 11-30 and taken onto
`newnr` on 12-01, on by default on Intel's Windows driver alone.

- **What it does.**
  - `window_block.comp` (constant 6, `IN_REGS`) hands each matrix step's result to the next as
    that step's A operand, element by element in registers, where it went through shared memory.
    With it the window's shared memory falls from 16 KB to 8 KB (constant 7, `SLM_MODE`; 8,
    `SLM_U32_LEN`). A 16-bit build (`window_block_b16.spv`, `-DBITS16=1`, where the device has
    `shaderInt16`) does its indexing in 16 bits.
  - `ffn_fused.comp` (constants 9-11: `IN_REGS`, `STEM_RELOAD`, `DIRECT_EPI`) keeps the hidden
    layer in registers as the projection's A operand, and writes its epilogue from them.
- **Where it is safe.** The hand-off reads an accumulator's elements as an A operand's, and a
  cooperative matrix's element order is the driver's own. `window_layout_probe.comp` checks at
  start-up that an 8x16 accumulator (float32 and float16) and an 8x16 A operand hold their
  elements in one order at 32 lanes (`xmx_window_layout_ok`). Where they do not, or where a
  pipeline cannot pin 32 lanes, both kernels keep shared memory.
- **Switches:** `XMX_WINDOW_IN_REGS`, `XMX_WINDOW_SLM_MODE` (0 = 16 KB, 1 = 12, 2 = 8),
  `XMX_WINDOW_BITS16`, `XMX_FFN_IN_REGS`, `XMX_FFN_STEM_RELOAD`, `XMX_FFN_DIRECT_EPI`. **On by
  default on Intel's Windows driver only**, where they were timed: elsewhere they are off and the
  probe does not run unless a variable asks, as constant 4 was until Mesa had timed it.
- **The same bytes** (Arc 140V, Intel 101.9150, MSVC with no warning):
  - `frame_replay.py`'s heads, B at 576x1024 and 320x512 and A at 320x512, are `newnr`'s
    (`edcbf478`, `df409ac4`, `3e37b87c`), with the hand-offs on and with them off;
  - `test_window_block` (240 cases), `test_ffn_fused` (168), `test_glue` and
    `test_global_attention` bit-exact, and the first two with each switch on and off.
- **Timed** (`frame_profile.py --warm 25 --runs 5`, the device's ms of the network a frame, every
  run its own process, the order alternated each round, quiet before and after):

  | | `newnr` | with the hand-offs | median |
  | --- | --- | --- | --- |
  | B 320x512 | 12.39 / 12.87 / 12.36 / 12.75 | 11.41 / 12.13 / 12.09 / 12.15 | -3.7 %, 4 of 4 pairs |
  | B 576x1024 | 39.58 / 41.09 / 39.92 / 39.74 | 38.98 / 39.14 / 39.27 / 39.28 | -1.6 %, 4 of 4 |
  | B 448x768 | 24.16 / 23.62 / 24.55 / 24.41 | 24.17 / 23.59 / 24.81 / 24.10 | -0.6 %, 2 of 4 |
  | A 320x512 | 23.95 / 25.67 / 25.87 / 24.84 | 23.98 / 25.14 / 25.96 / 25.20 | -0.4 %, 2 of 4 |
  | A 320x512, again | 23.99 / 24.22 / 24.67 / 24.85 | 24.06 / 24.40 / 24.57 / 23.91 | -0.9 %, 2 of 4 |
  | B 320x512, this branch's build | 11.95 / 12.08 / 12.52 | 11.93 / 11.72 / 12.41 | -1.2 %, 3 of 3 |
  | B 576x1024, this branch's build | 40.22 / 39.79 / 40.04 | 38.68 / 39.54 / 38.94 | -2.7 %, 3 of 3 |

  - The gain is the fused feed-forwards': 8-25 % faster at every field (B at 576x1024 6.07-6.41
    -> 5.23-5.76 ms, at 320x512 1.91-2.08 -> 1.44-1.79). The window blocks read 10 % faster at
    B's 320x512 in the first set (2.67 -> 2.39) and level in the last (2.35-2.50 against
    2.33-2.43), and level at 448x768 (4.86-4.94 against 4.88-5.00) and with A: no gain of their
    own is shown.
  - So B's network 1-4 % faster at 576x1024 and 320x512, about 0.15-0.5 ms at 1280x720 and 0.4;
    nothing seen at 1920x1080's field (448x768) or with A. Never slower by the median.
- **Checked:** MSVC `build_win.bat` with no warning; MinGW CMake (its 198 warnings as at 0.0.7,
  none in `libxmx.c`) and CTest 72/72; `run_tests.py --only cpu,gpu` 66/71, the five failing as on
  `newnr` (Unix socket paths and Linux-built fixtures).
- **Not run:** Linux, so whether the probe passes on Mesa and the speed there; an A-series card or
  a B580 (the same driver, where the probe decides).

**Next on Linux:** `make test` in both memory modes and CTest; then on Mesa the probe's answer,
and a timing with `XMX_WINDOW_IN_REGS=1 XMX_FFN_IN_REGS=1` (and `XMX_WINDOW_BITS16=1`) against
the default, rounds alternating; on by default there too if it is faster. **Next on Windows:**
nothing for this.

## The setup window no longer stops at a registered Python with no path (#55) (2026-11-30, branch `newnr`)

#55 (a Chinese Windows): 0.0.7's window closed as it opened, from NR-Setup.cmd and NR-Setup.exe
alike, with "Cannot bind argument to parameter 'Path' because it is null" at its `ShowDialog`.

- **Cause.** The window's `ContentRendered` runs `Find-BootPython` with no `try`, so an error
  there leaves `ShowDialog` and ends the window. That path binds a null `Path` in two places only:
  a registered Python (`HKCU` or `HKLM:\Software\Python\PythonCore\*\InstallPath`) whose key has
  neither `ExecutablePath` nor a default value, joined with `python.exe`; and `%APPDATA%` unset.
  The first, reproduced: such a key under `HKCU`, and 0.0.7's own release gave the same message at
  the same line (2035). The key was removed after. Which of the two the reporter has is not known.
- **Fixed** in `dist-tools/windows-wizard.ps1`:
  - `Get-RegistryPython` takes `ExecutablePath`, else the folder's `python.exe` through
    `[IO.Path]::Combine`. It looks up no drive, so a folder on a drive that is gone does not throw
    either. With neither value, it returns nothing.
  - An odd key is skipped, and with `%APPDATA%` unset uv's Pythons are not looked for.
  - Errors in `ContentRendered` show in the window, as the timer's do.
- **Checked** (Windows 11, native Python 3.12):
  - The fixed window over 0.0.7's release folder, with the same key: it stayed open, found its
    Python, and ran discover and the update check.
  - The self-test (105 controls, 218 keys) has the key's cases, and fails with 0.0.7's logic put
    back.
  - `test_windows_wizard` 112 (1 skipped), `test_windows_setup` 14, `test_windows_wizard_bridge`
    7, `test_windows_launch` 43, `test_release` 22 (5 skipped).
- **Not run:** a Chinese Windows, and the reporter's machine.

**Next on Linux:** nothing: the window is Windows-only. **Next on Windows:** nothing; the next
release carries it.

## The steady frames in C for D3D12 clients too, along their motion; no frame waits on Python for the daemon's clean-up (2026-11-29, branch `newnr` since 12-01)

On the 11-28 entry below; committed on 12-01 with it, on `newnr` after `shrink` (above), whose
frames the steady frames take since then. Arc 140V, Intel 101.9150, Windows 11.

- **The one-second hand-back is gone.** `xmx_serve` gave the daemon the first request after each
  second, already connected, so that `cleanup_stale` could run, and that frame went through Python
  whole: 49-51 frames in 40 s of Mortal Kombat 11, 2 %. That clean-up, of a session whose process
  ended, is the daemon's only work between requests. C now watches the other sessions' processes
  itself (`xmx_serve_args.others`, a zero wait between frames, after the reply and before the next
  connect) and gives the pipe back with nothing read only when one has ended (reason 4). The
  transport cleans up and goes back into C with the same state (`serve_c`'s loop, `_watch_others`);
  a handle that ends nothing is not watched again.
- **The C frame along motion.** A D3D12 client's frames carry each pixel's offset to the frame
  before, and the history follows it (`GPUImageFollower`); they ran in Python's joined frame until
  now (`history=moved joined`).
  - The first graph holds the history's resample, the follower's pass and its cut test's two
    reductions; pre takes the follower's history; post composes along the motion
    (FOLLOW_IN_COMPOSE). Graphs by parity, history and the motion's address.
  - libxmx decides as `GPUImageFollower._cut` does (`xmx_frame_args.follow`, `share`): the share
    of the network's pixels with known motion, then the cut over that share, the game's word on
    resets as Python takes it. A share only its float64 sum can say, a share of none and an
    uncertain cut go back as status 3, which Python's own test finishes (`_c_exact`).
- **Protocol 3 in `xmx_serve`.** A D3D12 FRAME's own bytes are its fence value V, the frame its
  motion leads back to and its game's word on resets; the rest is the session's and must match.
  - C checks what `unpack_packet` and `_frame_d3d12` check: V rises, the word is one of the three,
    the motion leads back to the frame answered last, and so the frame is the table's kind.
  - It waits for V (`xmx_sem_wait`, 10 s), runs the frame with V's wait, V + 1's signal and V's
    stamp, and keeps the fence and the frame answered last, which go back to the transport.
  - A frame handed back after the wait is finished from its own packet with no second wait
    (`_frame_d3d12(resume=)`). The log line has `history=moved`, ` game-reset` and ` cut-over`, as
    Python's.
- **The same bytes:**
  - `test_image_pipeline.py --full-model`: the D3D12 motion frames (8, 5 along motion) through the
    C frame and through Python's joined frame, byte for byte the CPU daemon's. Each of three
    mutations (pre without the follower's history, post without the motion, the decision without
    the follower's test) fails it.
  - A Hogwarts recording (200 frames, XeSS Performance 835x470 -> 1920x1080, mode=after, B at
    768x448) through the proxy and the daemon (`replay_nr_xess`), a warm-up pass first, in three
    modes: the steady frames in C (196 of 198 answered there), every request in Python with the
    frame in C, and the frame recorded by Python. 198 answers, 197 motion files and 200 outputs
    the same: 793 of 793 files. Without the warm-up pass the first frame answered moves with the
    daemon's warm-up (frame 8 to 12), and every history after it moves with it.
- **Checked:**
  - the same recording with the daemon's own Vulkan under Khronos validation with synchronization
    checks (the loader's log shows the layer in its instance and device): 0 messages, and the
    793 files the same as without it;
  - the light client with `--sync-validation`, with `--exercise-controls`, with `--fenced`, and
    with the daemon validated: ok, 0 validation messages; the Vulkan cases of 11-28 (seven, the
    status 1 and 3 ones among them) the same bytes again; `test_gpu_d3d12.py --network`;
  - `test_gpu_transport` 69 (5 new: the clean-up between frames, a handle not watched again, the
    session's own end, a D3D12 frame arming C, one handed back finished without a second wait),
    each failing on a mutated copy where it should; `test_image_pipeline.py --full-model` 18;
  - MSVC `build_win.bat` and `build_xess.bat` with no warning; MinGW CMake with no warning in
    `libxmx.c` and CTest 72/72; `run_tests.py --only cpu,gpu` 66/71, the five failing as on 11-28;
  - publish_check, claims_check, build_check, knob_doc.
- **Timed** on the same recording replayed with no pause, quiet before and after, six runs
  alternating (C, Python, Python, C, C, Python). The replay reads each 9.9 MB frame from disk, so
  the GPU idles between frames, as on the light client.
  - The proxy's own figure, from its copy of a frame to the answer, by five-second windows: 33 ms
    in all 18 of C's, 33-34 in Python's (6 of 19 at 34).
  - The daemon's prep 2.29-2.32 ms in C against 2.43-2.46 in Python, 3 of 3 pairs.
  - So about 0.15-0.3 ms a frame, as on the Vulkan light client; a GPU-bound game would not show
    it (Mortal Kombat 11, below). All six runs gave the same 793 files.
- **Hogwarts Legacy does not see it either** (11-30). A release root built from this branch,
  through the FSR 3.1 proxy in front of the game's own FSR 3 Quality (1920x1080), B at 768x448
  (scale 0.4), the GPU path with motion (`gpu-shared-d3d12`, `history=moved`); quiet and on AC,
  Intel 101.9150. Three pairs alternating the order, each run its own game start into the same
  save, a still scene, 60 s of the proxy's five-second windows (`nr-game\hogwarts-serve-ab.ps1`):

  | pair (first run first) | C | Python |
  | --- | --- | --- |
  | 1 (C) | 22.60 | 22.73 |
  | 2 (Python) | 22.83 | 22.77 |
  | 3 (C) | 22.73 | 22.62 |

  - Medians 22.73 frames a second either way. 43 ms from the proxy's copy to the answer in all 72
    windows, 0 declined, no error.
  - C answered 97 % of a run's frames (2427-2506 of 2509-2588). In the stretch that held the
    measured minute it answered 2138 of 2139 and 2045 of 2046. It handed frames back at the game's
    resets (`game-reset`), at cuts only the float64 sum decides, and at the start.
  - The daemon's prep 2.13-2.15 ms in C against 2.28-2.30 in Python, 3 of 3 pairs; the network
    24 ms either way. As in Mortal Kombat 11, the CPU time C takes off a frame does not show in a
    GPU-bound game.
  - Remove NR left the game's folders as before. The game wrote its saves and a crash reporter's
    config at each start; it did not crash.
  - A trap for such counts: C writes its frames' lines as the daemon's own and prints a stretch's
    count only when the stretch ends. A game's exit stops the daemon inside C, so the last
    stretch goes uncounted (the first pair's C run). Moving the settings file's stamp before the
    game closes makes C hand the next request back and print it.
- **Not run:** Linux, where no client sends motion (the transport is Windows-only).

**Next on Windows:** nothing for this; the next release carries it. **Next on Linux:** `make test` in both
memory modes and CTest. Changed: `libxmx.c`, `xmxres.py`, `gpu_image_pipeline.py`, `nr_daemon.py`,
`nr_gpu_transport.py`, `test_image_pipeline.py`, `test_gpu_transport.py`.

## The steady frames off the pipe in C: no Python left on a Vulkan game's frame (2026-11-28, night, branch `newnr` since 12-01)

Phase 2 of moving the frame to C, after the frame itself (11-26, night, below). Arc 140V, Intel
101.9150, Windows 11. Built on `newnr` `edf5179`; committed on 12-01 with the 11-29 entry above.

- **What Python still did each frame** after the frame in C: take the request off the named pipe and
  make the next instance, stat the two settings files, read and check the packet, the session's
  checks, `_configure`, the graphs' lookup and `FrameArgs`, the history's state, the reply, the log
  line, the close.
- **`xmx_serve`** (libxmx). Once the daemon has answered a Vulkan client's FRAME through the frame in
  C, every request of the same 144 bytes (the header and the packet: the same session, buffers and
  extent) asks for that frame again. libxmx then takes the daemon's pipe as
  `nr_pipe.NamedPipeServer.accept` uses it and answers such requests itself:
  - the checks the daemon makes per frame: the pipe's client is the packet's process, that process
    runs, the device is not lost, the two settings files keep the stamps the daemon read
    (`os.stat`'s `st_mtime_ns`);
  - the graphs by the history's parity and by a history behind the frame, from a table the daemon
    fills once (`GPUImagePipeline.serve_table`, both parities captured);
  - `xmx_frame_run`, the history's state kept in C, the reply with the network's time, the
    daemon's own log line, the next pipe instance.
- **Back to the daemon**, with the bytes read (`nr_pipe.HandedConnection`):
  - any other request: HELLO, RELEASE, another session, a resize, a CPU frame, a D3D12 client;
  - a settings file changed;
  - a frame that needs Python: the bars moved, the head not finite, the cut's float64 sum, or a
    failure. `GPUImagePipeline.resume_c` finishes it as `_frame_in_c` does, through the transport's
    `_frame_vulkan`, which every Vulkan frame goes through;
  - a reply that could not be written;
  - until 11-29 (above), the first request after one second, so the daemon's work between
    requests (other sessions' clean-up) still ran.

  The daemon arms it only while both settings files are settled (written more than 5 s before) and
  its standard output is a real handle.
- `NR_SERVE_C=0` leaves every request to Python. `NR_SERVE_C_TRACE=1` logs a line each time the
  steady frames end, and why they are not armed. `test_gpu_present.py --daemon-env NAME=VALUE`
  gives an `NR_` or `XMX_` variable to the harness's own daemon, which gets none of the caller's.
- **The same bytes.** A check script (not in the tree) runs 24 frames through the daemon's C frame
  and through `xmx_serve_frame`, xmx_serve's frame without the pipe, with the history's state kept
  in C across frames and handed back only with a frame. Frame by frame the same bytes in seven
  cases: the default; the temporal off; cut limits 0.001, 0.004 and 0.008, where C drops the history
  where Python does; black bars that move (frames handed back with status 1); and a cut limit equal
  to a frame's own cut (status 3, the float64 sum in Python).
- **Through the layer**, the light client (`test_gpu_present.py`): with `--sync-validation`, with
  `--exercise-controls` (settings written on the way), with `--fenced` (protocol 2), and with the
  daemon's own Vulkan under sync validation (a local copy of the harness). Ok, 0 validation messages
  on either side. The C loop answered 30-61 frames at a time and handed back at each second, at the
  resize and at the settings' writes. Its log lines are the daemon's, line for line.
- **Timed** on the light client: network B, 1280x720 at 0.7 (an 896x512 field), quiet and on AC,
  4 rounds alternating, each run its own process, the same binaries with `NR_SERVE_C=0` and `1`.
  - The client's present, median: 32.69-33.01 ms in C against 33.01-34.14 in Python.
  - The layer's request: 32.34-32.64 against 32.63-33.70.
  - Faster in all 8 phases, by 0.08-1.13 ms a pair and about 0.3 at the median: ~1 % of this frame.
- **Checked:**
  - MSVC `build_win.bat` and `build_xess.bat` with no warning;
  - MinGW CMake (198 warnings as at 0.0.7, none in `libxmx.c`) and CTest 72/72;
  - `run_tests.py --only cpu,gpu` 66/71. The five failing are Unix-only checks (Unix socket paths,
    Linux-built fixtures); `test_temporal` and `test_ui_mask` fail on `newnr` the same way;
  - `test_gpu_transport` 64, 6 of them new for `serve_c`. Two of them fail on a broken copy: the
    listening instance not given back, a failed frame not told;
  - publish_check, claims_check, build_check, knob_doc.
- **Mortal Kombat 11 does not see it.** A release root built from this branch, the pacing harness
  with `-ExtraEnv NR_SERVE_C=1` and `0`, B, GPU path, 1280x720 at 0.4, 40 s a run, quiet and on AC,
  5 pairs alternating the order (11-29; one pair of 11-28 read 50.84 against 50.71):

  | pair (first run first) | C | Python |
  | --- | --- | --- |
  | 1 (C) | 50.29 | 51.66 |
  | 2 (Python) | 52.81 | 52.79 |
  | 3 (C) | 52.52 | 52.61 |
  | 4 (Python) | 51.97 | 52.69 |
  | 5 (C) | 53.18 | 53.06 |

  - Medians 52.52 against 52.69 frames a second; C ahead in 2 of 5 pairs. The first run of the set
    read low, as the machine warmed. The median frame 17-19 ms either way, the network 12.
  - C answered 98 % of the frames in its runs (2438-2706 of 2488-2757), handing one back about
    once a second; no refusal or error; the game folder as before after each run.
  - So the ~0.3 ms the light client gains is CPU time, and in this GPU-bound frame it moves into
    waiting, as the daemon's cuts did (below, 11-26).
- **Not run:** a D3D12 client, whose protocol 3 stays Python's; Linux, where the GPU transport is
  not built (`xmx_serve` fails there, `xmx_serve_frame` builds).

**Next on Windows:** D3D12 frames in C, and a kept connection, each at the maintainers' word.
**Next on Linux:** `make test` in both
memory modes and CTest. Changed: `libxmx.c`, `xmxres.py`, `gpu_image_pipeline.py`, `nr_daemon.py`,
`nr_gpu_transport.py`, `nr_pipe.py`, and the harness `test_gpu_present.py`.

## NR in front of an OptiScaler v10 custom upscaler in a game: Hogwarts Legacy (2026-11-28, branch `newnr`)

The DLL (`d80bb9b`, 11-27 below) and setup's place for it (`881e63b`, 11-28 below) in one release
built from them, run in Hogwarts Legacy on the Arc 140V (Intel 101.9150). XMX-SR is not
among our files, so AMD's own upscaler stands in for it: the `amd_fidelityfx_upscaler_dx12.dll`
4.1.2.4555 that OptiScaler's build bundles, copied in as a custom upscaler named `standin`.

- **Set up as a player would:** OptiScaler master (`91d2de3`, built locally, 10.0.0.1) as
  `dxgi.dll` with its folder, `Dx12Upscaler=standin`, GPU spoofing off; the stand-in in
  `OptiScaler\custom\standin\ffx`. Then setup's Check and Install NR through the release's bridge
  (API d3d12, upscaler auto). Check said "OptiScaler's custom upscaler standin in <folder>: NR runs
  after it"; Install put `nr_ffx.dll` there under the stand-in's name, the stand-in beside it as
  `amd_fidelityfx_upscaler_dx12_nr_orig.dll`, and `nr-xess.txt`. The game upscales with its own
  FSR 3 Quality (1281x721 -> 1920x1080), whose calls OptiScaler takes.
- **In the game:** OptiScaler loaded NR's DLL from the custom folder when FSR 3 came on ("Loaded
  custom standin"). NR's log: "NR in front of standin, OptiScaler's custom upscaler", the upscale
  context (render up to 1920x1080, flags HDR and vectors at the render's resolution), the dispatch,
  its daemon started, the cut hooked. `OptiPluginInit` was handed on; the stand-in has none, and
  OptiScaler logged the plugin API as declined. Then **996 frames in 45 s, each answered on its own
  frame, 0 declined, 0 errors**: about 22 frames a second, 44 ms from the copy to the answer, on the
  GPU path (`gpu-shared-d3d12`, preset B, network 768x448 at scale 0.4). The picture looked like the
  game's, with no artefact seen (a screenshot; not compared with NR off).
- **OptiScaler's one error:** "Couldn't find FSR 4 preset selection in
  amd_fidelityfx_upscaler_dx12.dll". Its FSR 4 preset hook now scans NR's DLL (the known limit,
  11-27), so with FSR 4 or XMX-SR behind NR, OptiScaler's FSR 4 preset and model choices would not
  reach it.
- **Remove NR** gave the stand-in its name back. The OptiScaler tree was then as before Install NR,
  paths and SHA-256; with OptiScaler taken out, the game's root, executable, XeSS and DLSS folders
  were as before the test.
- **The game's upscaler:** Hogwarts' default upscale type is AMD FSR 1.0 (`UpscaleMode=AMD_FSR_Quality`
  with `bIsUpscaleModeModified=False`), which calls neither FSR 3.1 nor XeSS: a proxy sees no frame
  there. FSR 3 written into `GameUserSettings.ini` before the start did not hold, because the game
  wrote its default back as it started. Chosen in its display options, FSR 3 Quality held.
- **Not run:** XMX-SR, FSR 4 behind NR, OptiScaler's DLSS or XeSS inputs into the custom upscaler,
  another game, the setup window itself (the bridge ran its steps).

**Next:** the #53 follow-up with this run, then a release.

## Setup puts NR in front of an OptiScaler v10 custom upscaler (2026-11-28, branch `newnr`)

The setup half of #53's XMX-SR; NR's DLL for it is the 11-27 entry below. Until now setup refused
any `Dx12Upscaler` but `auto` and `xess`. Committed as `881e63b`. Read in OptiScaler `91d2de3`
(GPL-3.0, nothing copied):
`CustomProviders.h`, `Config.cpp`, `dllmain.cpp`.

- **Where.** OptiScaler's own folder as `optiscaler()` had it for XeSS (OptiScaler's
  `MainDllPath`: `OptiDllPath`, else `<exe>\OptiScaler`, else the executable's), then
  `custom\<name>\ffx` when `Dx12Upscaler=<name>` is none of OptiScaler's own upscaler codes
  (`OPTISCALER_UPSCALERS`; its ini reader takes those first). Folder names in any case, found by
  listing, as OptiScaler and Windows find them and as the suite needs on Linux. The DLL is the one
  OptiScaler takes: `amd_fidelityfx_upscaler_dx12.dll`, else the first `.dll` the folder lists.
- **What.** `_d3d12_target` gives an FSR-kind target there, with `"custom": <name>`:
  - NR's `nr_ffx.dll` under the DLL's name, and the upscaler's DLL beside it under
    `ffx_original`'s, which `nr_ffx.c` loads;
  - `nr-xess.txt` with `env=` beside them;
  - the upscaler's other files left as they are.

  "auto" takes it before OptiScaler's XeSS, "fsr" takes it, and "xess" still asks for
  `Dx12Upscaler=xess`. The FidelityFX checks apply, worded for it: every export of the upscaler's
  DLL in NR's, `ffxDispatch` present, NR's own with no record refused. 0.0.7's `nr_ffx.dll` has no
  `OptiPluginInit`, so Check refuses a custom DLL that exports it; the DLL of 11-27 carries it.
- **Remove NR** knows the custom DLL by its `_nr_orig` copy in the record (`_upscaler_names`; its
  name may be any). It puts the DLL back and takes `nr-xess.log`, and it leaves a new copy of the
  upscaler written over NR's, as for a game update.
- **Check** says "OptiScaler's custom upscaler <name> in <folder>: NR runs after it", with the
  DLL's two names. The window says the same after Check and Install, in four languages
  (`Warn.optiscaler_custom`).
- **Check refuses:**
  - a custom name with no DLL where OptiScaler looks, naming that folder;
  - OptiScaler set to another upscaler after Install NR (custom -> XeSS, XeSS -> custom, or the
    game's own FSR 3.1 -> custom), where NR would get no frame: set it back, or Remove NR, then
    Install NR;
  - a built-in non-XeSS upscaler, as before; its message names the custom folder too.
- `docs/RELEASE-QUICKSTART.md`: a paragraph on custom upscalers.
- **Checked** (Windows 11, native Python 3.12):
  - `test_windows_wizard` 112, 4 of them new, 1 skipped as before. Against `newnr`'s core, given
    only the new constant, the four fail on behaviour.
  - `test_windows_setup` 14, `test_windows_wizard_bridge` 7, `test_release` 22 (5 skipped),
    `test_windows_controls` 14, `test_windows_launch` 43, `test_setup_proxy` 11.
  - The window's self-test: 105 controls, 218 keys. With the Chinese string taken out it fails.
- **Not run** then: a game, OptiScaler, a release built with this (since run: the entry above);
  XMX-SR (never downloaded); the suite on Linux.
- **Known limit:** on a FAT or exFAT drive a folder lists its files in no fixed order. There a
  custom DLL with a name other than the standard one could be listed after its `_nr_orig` copy,
  and OptiScaler would take the copy, past NR.

**Next on Linux:** `make test` runs the new cases (`test_windows_wizard`).

## NR in front of an OptiScaler v10 custom FidelityFX upscaler, for #53's XMX-SR (2026-11-27, branch `newnr`)

Our #53 reply of 11-27 (issuecomment-7210289838) promised to try NR behind XMX-SR. XMX-SR installs
as an OptiScaler v10 custom upscaler (reported): `OptiScaler\custom\xmxsr\ffx\amd_fidelityfx_upscaler_dx12.dll`,
with its own `fsr-original.dll` and `nvngx_dlss.dll` beside it, and `Dx12Upscaler = xmxsr`.

- **What OptiScaler v10 does with `custom\<name>\ffx`** (master `a1e0e19` read on GitHub, GPL-3.0,
  nothing copied; a local build of `91d2de3` has the same loader, hooks and FidelityFX feature):
  - the root is `custom` beside OptiScaler's own files (`<exe>\OptiScaler` in v10), scanned once;
    any DLL name, and with several DLLs in the folder `amd_fidelityfx_upscaler_dx12.dll` wins, else
    the first listed;
  - loaded when that upscaler is first used, after OptiScaler's own FidelityFX DLLs, by `LdrLoadDll`
    on its full path with no flags, past OptiScaler's own hooks;
  - `ffxCreateContext` and `ffxQuery` are required, the other three taken. `OptiPluginInit`
    (`plugin_sdk`, MIT, API version 3) is called once on the DLL it loaded, its settings in
    `[Plugin.<folder>]`;
  - no SDK version check of the DLL: `ffxQuery(NULL, GET_VERSIONS)` has to list one. The context
    is made from the chain UPSCALE, BACKEND_DX12, OVERRIDE_VERSION (the version that
    FfxUpscalerIndex picks for the name). The dispatch gets the game's command list, inputs in
    COMPUTE_READ, the output in UNORDERED_ACCESS, the upscale size set, and NON_LINEAR_COLOR_SRGB
    or PQ in its flags when FsrNonLinearSRGB or FsrNonLinearPQ is set;
  - after the load, its FSR 4 preset and model hooks scan that DLL for AMD's FSR 4 provider
    classes.
- **The trap: OptiScaler's LoadLibrary and LdrLoadDll hooks take any DLL whose file name ends in a
  FidelityFX SDK name**, the upscaler's among them, from any folder. They hand back OptiScaler's own
  copy, or load the file and detour its five exports as the game's. So a DLL in a folder of its own
  cannot chain to `custom\xmxsr\ffx\amd_fidelityfx_upscaler_dx12.dll` by that name: it would get
  AMD's upscaler, or XMX-SR hooked with its calls coming back into OptiScaler. XMX-SR itself, as
  DDXDB describes it, takes AMD's DLL as `fsr-original.dll` (reported, its source not public).
  `dlssg-to-xefg-xmx` (GPL), a custom FG DLL, loads `libxess_fg.dll` plainly but calls only XeFG's
  unexported functions.
- **So NR takes the standard name in the custom upscaler's folder**, and the upscaler moves aside in
  that folder: `custom\xmxsr\ffx\amd_fidelityfx_upscaler_dx12.dll` is `nr_ffx.dll`, XMX-SR's is
  `amd_fidelityfx_upscaler_dx12_nr_orig.dll`, and its own files stay where they were. `nr_ffx.c`
  already loads `<self>_nr_orig.dll` by its full path, a name the hooks pass by. No setting for a
  DLL in another folder.
- **Built** (`d80bb9b`):
  - `OptiPluginInit` exported and handed on to the upscaler's own, so its tab and `[Plugin.xmxsr]`
    stay;
  - the dispatch's sRGB flag counts as the context's non-linear flag (an 8-bit output is still a
    display picture, anything wider is refused), and PQ is refused;
  - the log names the custom upscaler ("NR in front of xmxsr, OptiScaler's custom upscaler (...)"),
    and, when the upscaler's own DLL is missing, says what goes beside NR's.
- **Checked:**
  - `build_xess.bat` with no warning;
  - `test_nr_xess` all passed, with new cases:
    - an 8-bit output with sRGB at the dispatch;
    - PQ, and sRGB above 8 bits, handed on whole;
    - `custom_folder` on seven paths;
    - the built DLL loaded as OptiScaler loads one, in front of the new stand-in
      `test_ffx_original.dll`. Each call reaches the stand-in with OptiScaler's own descriptions,
      the versions come back, `OptiPluginInit` is handed on, and the stand-in finds its own file
      beside it. Alone in a folder, NR's DLL refuses to load (1114) and logs why.
  - Against the old code:
    - `newnr`'s DLL fails the load case, having no `OptiPluginInit`;
    - with the flags' checks taken out, PQ and sRGB above 8 bits get a cut.
  - `test_xess_panel` passes.
- **Known limits:**
  - NR in two custom folders in one process: the second stays passive;
  - NR's own `libxess.dll` in OptiScaler's folder: if OptiScaler loads it first, the custom
    upscaler's NR stays passive;
  - OptiScaler's FSR 4 preset and model hooks now scan NR's DLL, so if XMX-SR carries AMD's FSR 4
    provider classes, those choices no longer reach it. Unknown without its source.
- Setup's place for it is the 11-28 entry above; the game run, the entry above that.

**Next on Linux:** nothing: `src/xess` builds only on Windows.

## The GPU's idle inside NR's frame; the frame in two submissions, then in C (2026-11-26, night, branch `newnr`)

Why: in a GPU-bound frame only the GPU's idle time can go, and Python on a frame's path behaves
differently from one machine to another, so the frame moves to C (C and not Rust: all native code
here is C, and Rust would not orchestrate faster). Arc 140V, Intel 101.9150, network B.
`9d0fc73`, on `newnr` since 11-27 with the daemon's cuts (below).

- **Where the GPU stood idle.** Measured with a GPU timestamp at the start and the end of every
  libxmx submission, and the host's clock at each submit and wake-up (measurement only, not
  committed).
  - Light client, 896x512 field: 1.33-1.37 ms of NR's frame sat between its six submissions.
    0.50-0.53 of that was the daemon's Python; 0.82-0.84 was the wake-up after each fence and the
    next submission's start, ~165 us a round trip.
  - Mortal Kombat 11, 1280x720 at 0.4: a 20.7 ms frame = the game's GPU work ~5.9 + NR's 13.0
    (network 12.0, decode 0.12, prep 0.34, compose 0.49) + idle 1.9. 1.36 of the idle was inside
    NR's frame (Python 0.55, latency 0.75). The render engine was 90.9 % busy.
  - So in a GPU-bound frame what can go is the round trips. The CPU's time before the acquire
    already hides behind the game's GPU work (daemon-cuts, below).
- **Two submissions a frame.** New in libxmx: `xmx_batch_cut`/`_graph`/`_submit`,
  `xmx_rec_external`, `xmx_rec_timestamp`. Also `GPUImagePipeline.process_device(own=)` and
  `nr_gpu_transport._Ownership`, for Vulkan and D3D12. `NR_ONE_SUBMIT=0` keeps six.
  - The first submission, behind the client's semaphore: the acquire, the letterbox check, the
    decode and the cut test.
  - The second, which signals the client: the history, prep, the network's captured graph, the
    composition and the release.
  - Idle inside NR's frame drops to 0.32-0.56 ms, all in the one gap left: Python 160-185 us plus
    the latency.
- **The frame in C**: `xmx_frame_run`, `xmx_frame_second`. `NR_FRAME_C=0` keeps the Python-joined
  frame. The log line ends `joined`, or `joined c`.
  - The image passes are captured as graphs, by parity and by history kept or dropped
    (`_FrameGraphs`). libxmx runs the frame from the acquire to the release: both submissions,
    the bars' check, the cut test's decision and the head's check.
  - Python captures the graphs when the settings change and keeps the history's state.
  - It gets the frame back when the bars moved (status 1), or when only the cut's float64 sum can
    decide (status 3).
  - Idle inside NR's frame: 0.16-0.17 ms. The one gap is 5 us of host work and ~160 us of the
    OS's and driver's wake-up and submission. Only one submission a frame could take that, with
    the cut's decision made on the GPU.
- **The same bytes**:
  - `gpu_frame_stages.py`'s five paths (CPU, host, six, two, C) are exact at 1280x720@0.4 and
    1762x992@0.5, also with the change metric on and `cinematic`'s grade.
  - Six, two and C give the same bytes frame by frame (a check script, not in the tree) with:
    - the temporal off;
    - a cut limit that drops the history on every frame;
    - one that drops it every fourth frame, where C decided as Python did on each.
    - black bars that change height (another such script). C handed each such frame back to Python
      (status 1), which ran it as before; the crop's change drops the history in all three.
  - The change and cut values C reads are Python's to the last bit.
  - Frames through the layer under sync validation: 0 errors on the game's side
    (`--sync-validation`, the semaphore and fence protocols) and on the daemon's
    (`NR_TEST_DAEMON_VALIDATION=1` in a helper not in the tree).
  - The daemon's validation found one bug in the C frame, now fixed. A session's shared buffers,
    re-imported after a resize, took the freed buffers' slot ids, so graphs keyed by ids ran
    against a destroyed VkBuffer. They are keyed by the buffer objects themselves now
    (`_FrameGraphs.holds`).
- **Timed** (light client: quiet before and after; MK11: alternating runs):

  | | six | two, Python | C |
  | --- | --- | --- | --- |
  | bench 1280x720@0.4, device ms, 3 processes | 14.32-14.52 | 13.65-13.92 | 13.43-13.92 |
  | bench 1762x992@0.5 | 32.61-32.72 | 32.21-32.27 | 31.85-32.09 |
  | light client, request, 3 rounds | 32.52 | 32.01 | 31.82 |
  | MK11 fps | 49.13, 49.72 / 49.62, 49.93, 47.98, 48.49, 49.96 | 50.73, 50.24 | 51.23, 50.35, 51.43, 49.87, 51.68 |

  - MK11 with two: 2 of 2 pairs above six (+2.1 %).
  - With C: 5 of 5 pairs above six, three of them run C first; the median 51.23 against 49.62,
    +3.2 %. C's own 0.2 ms over two is near a game's noise from run to run.
  - Each C run sent ~90 frames in a row back to Python's own path, prep ~4 ms there: the bars
    likely moving through a round's intro. Those frames ran six submissions; a fallback that kept
    them joined is not built.
- **Checked:** MSVC `build_win.bat` with no warning; MinGW CMake with no warning in `libxmx.c`
  and CTest 72/72; `run_tests.py --only cpu,gpu` 67/71 (the four Linux-only failing);
  `test_gpu_transport` 58, 7 of them new for the hand-over; `test_gpu_d3d12.py --network`, whose
  frames run in C. Again on 11-27 at the commit: a fresh MinGW build (its 198 warnings as at 0.0.7,
  none in `libxmx.c`) and CTest 72/72, which is also the CTest the daemon's cuts owed (below); the
  five edge cases the same bytes, 15 of 16 frames in C with the temporal off.
- **Not run:** a DirectX 12 game; a B580; Linux.
- Level Zero's busy share for the ALL engine group is this driver's average over seven engines, a
  seventh of the real share: read RENDER_ALL.

**Next on Windows:** a DirectX 12 game through this path; the steady frame's pipe path in C
(proposed). **Next on Linux:** `make test` in both memory modes and CTest. Changed: `libxmx.c`, `xmxres.py`, `gpu_image_pipeline.py`,
`nr_frame_resident.py`, `nr_gpu_transport.py`, `nr_daemon.py`, `gpu_frame_stages.py`. The
transport is Windows-only, but `gpu_frame_stages.py` runs the joined and C paths on Linux too.

## What a desktop card's frame holds besides the network; 0.9 ms of CPU and waits off it, which a GPU-bound game does not see (2026-11-26, branch `newnr`)

#51 (a B580 in the Bloodborne PC recompile, native Vulkan: network B at 896x512 in 9 ms, 21 ms a
frame in the daemon) raised the question whether speed-ups dropped for a small gain on this iGPU
matter on desktop cards. Arc 140V, Intel 101.9150. `c07391d` and `dc793be`, on `newnr` since
11-27.

- **The daemon's frame time holds the game's own GPU frame.** `total_seconds` starts before
  `xmx_external_acquire`, which waits on the CPU for the game's `ready` semaphore (with
  sync=semaphore, and in D3D12): #51's 9.3 ms beside the network, prep and compose are the game's
  rendering, which runs in series with NR. Hogwarts' D3D12 frames show 20-33 ms of it here.
- **Per step on the light client** (test_gpu_present with `--no-validation`; B with a 896x512 field
  at 1280x720, 1762x992 and 2560x1440, 4 processes each; the marks were in a scratch worktree, not
  committed):
  - the network 29.7-31.0 ms;
  - decode and cut 0.54-0.79, and prep 1.05-1.60, both flat with the output's size;
  - compose 0.91-1.04 / 1.24-1.58 / 2.12-2.45, about 0.5 ms fixed and 0.5 a megapixel;
  - the daemon's CPU 1.1-1.6 ms: the settings file read every frame 0.22, the letterbox check's
    own submit 0.25, recording the image passes 0.35-0.45;
  - the layer and the pipe between frames 1.2-1.75, the copy back's CPU wait 0.26-0.68 of it.

  On a B580, prep and compose (1.6 and 1.2 ms in #51) are hardly faster than here: fixed costs. So
  besides the network, the rest is about 17 % of a frame here and about 40 % of NR's own time on a
  B580.
- **Cut on this branch**, each in its own commit: the settings file read only when its stamp could
  hide a write (`c07391d`); the letterbox check inside the decode's submit (`c07391d`); the copy
  back presented on a semaphore (`dc793be`). Together, timed with the GPU's clock steady, the whole
  request went from 35.94 to 35.01 ms at 1762x992 (6 of 6 rounds). That is CPU time and waits, and
  it shows where the GPU has room, as on the light client.
- **In a game it does not show** (Mortal Kombat 11, release roots built the same way from `newnr`
  and from this branch, B, GPU path, 1280x720 at 0.4, 40 s a run, alternating):
  - frames a second 48.25 and 47.67 with the branch against 50.14 and 48.13 with `newnr`, which
    moves 4 % between its own two runs;
  - prep 1.15-1.16 against 1.21-1.25 ms;
  - the rest of the daemon's frame, its wait for the game's own GPU work, 4.33-4.85 against
    3.32-4.13.

  So on this iGPU the game's GPU work and NR's fill the frame, and the CPU time freed only moves
  into waiting. A frame that is GPU-bound gains only from less GPU work or fewer idle gaps on the
  GPU; #51's B580 frame (the game's ~9 ms beside NR's ~12) may well be one. All frames
  `gpu-shared` with `sync=semaphore`, no refusal, the game folder as before after each run.
- **Measured, not built:** a pipe connection kept open across frames, 338-388 -> 210-232 us a
  request (`nr_pipe`, 30 ms apart), about 0.15 ms a frame. The daemon serves one connection at a
  time, so a held one would lock out a second client. Not decided.
- **Left for desktop cards:** the image passes, ~2.9 ms of a B580's frame, mostly fixed costs.

**Not run:** a B580, Linux (CTest on Windows ran on 11-27, above). **Next on Linux:** `make test`
in both memory modes and CTest: `nr_daemon.py`, `gpu_image_stats.py` and `gpu_image_pipeline.py` changed (the layer's
change is Windows-only). **Next on Windows:** nothing for this.

## The GPU path's slow state at 1280x720 on Windows is the driver's own clock choice (2026-11-22, afternoon, branch `newnr`)

`gpu_frame_stages.py`, B at 1280x720 and 0.4, Intel 101.9150, quiet, the GPU checked free per
process (`Get-Counter '\GPU Engine(*)\Utilization Percentage'`). In some periods the GPU image path
and the device path take 15-35 ms a frame and the network alone 15-31 ms, against 14-15 and 12.3;
the host path in the same process always runs the network in 12.3-12.8.
- **The cause so far: the GPU's clock.** Level Zero's sysman reads
  700-1400 MHz in those phases, the request equal to the actual and no throttle reason; 1950 in the
  host path and in fast periods. The driver's governor chooses it; no power or thermal limit.
- **Ruled out:** constant 5 (seen with 0 and 1); the clock poll itself (with and without, alternating);
  the process's power class (default, high QoS, EcoQoS through `SetProcessInformation`); an idle CPU
  (a busy core in another process beside it changes nothing); the wait (every wait is a blocking
  `vkWaitForFences`). Another GPU user doubles every mode, the host path too: a replay running beside it did, and those runs are left out.
- **Periods, not processes:** none in 20 processes at 12:44-12:47 and 15:32-15:35; nearly all of 35 at
  15:35-15:45.
- **A game does not see it**: Hogwarts Legacy from the 0.0.7
  release through the FSR 3.1 proxy (the game is set to FSR 3 Quality with XeFG x4; its settings
  left as they were), B at 768x448 for 1920x1080 at 0.4. Over 9 minutes, 8736 frames from the
  daemon's log: the network 25.0 ms median, 27 at the 90th percentile, 30 at most, never doubled;
  the GPU at 1900-1950 MHz with the request at 4250, as in the host path. The bench right after it
  was low again in its GPU-only modes (1360-1830 MHz, request 1400-2700; the host path 1940, 4232).
  So the governor holds the clock up under a game's load, and the slow state belongs to the bench's
  GPU-only modes: time those with the clock beside them, within one state. Nothing to change in
  NR for it. What sets the request (4250 against ~1400) is not known; forcing the clock is not done
  (11-15). The daemon logs to the release root's
  `work\nr_daemon.log`, not beside the game.

**Next on Windows:** nothing. **Next on Linux:** nothing.

## `XMX_E4M3_MAGIC=1` on Intel's Windows driver: the same bits and 1-5 % faster; `789ed4c` built and checked (2026-11-22, midday, branch `newnr`)

Arc 140V, Intel 101.9150 before and after. Asked by the morning's entry below.
- **Built and checked at `789ed4c`:** MinGW CMake/Ninja builds; MSVC `build_win.bat` and
  `build_xess.bat` with no warning; CTest 72 of 72 on MSVC's libraries.
- **The same bits with constant 5 on this driver:** `frame_replay.py`'s heads with 0 and 1 are
  Linux's (B 576x1024 `edcbf478`/`acbd05d9`, 320x512 `df409ac4`/`b6d9870b`, A 320x512
  `3e37b87c`/`29d613d2`); `e4m3_probe.py` 0 mismatches over 1 114 875 inputs; `test_ffn_fused`,
  `test_window_block`, `test_glue` and `test_global_attention` pass with `XMX_E4M3_MAGIC=1`.
- **Timed:** `frame_profile.py --warm 25 --runs 5`, device ms a frame, every run its own process,
  a warm-up process thrown away, rounds alternating the order. Two sets: 3 rounds (quiet before;
  after it Windows Update's servicing had started, TiWorker and 33 % CPU) and 5 rounds (quiet
  before and after).

  | | default | `XMX_E4M3_MAGIC=1` | medians |
  | --- | --- | --- | --- |
  | B 576x1024 | 41.22/38.74/41.08; 41.13/39.78/39.40/39.04/42.05 | 39.67/39.39/39.81; 39.82/39.05/39.13/39.35/41.02 | -3.4 %, -1.1 % |
  | B 320x512 | 12.18/12.76/12.08; 12.37/12.03/12.26/12.42/12.55 | 12.17/11.69/11.83; 12.18/12.76/12.15/12.07/12.85 | -2.9 %, -1.5 % |
  | A 576x1024 | 80.97/77.56/76.89; 80.52/81.44/80.88/74.33/82.16 | 80.96/75.74/76.09; 80.74/81.21/79.10/73.74/77.03 | -1.9 %, -2.2 % |
  | A 320x512 | 24.94/23.42/24.02; 25.47/24.76/25.79/26.35/25.69 | 24.81/22.03/22.77; 25.24/24.85/24.40/22.62/25.09 | -5.2 %, -3.3 % |

  Faster by the median in all 8 comparisons and in 26 of the 32 pairs; a process's own state moves
  a frame 2-8 %, as much as the constant, so no single pair decides. The window blocks 2-7 % faster
  in 29 of 32 pairs, the fused feed-forwards in 25. One loss: global attention at 320x512, 0.09 ->
  0.13-0.14 ms in all 16 pairs there (unchanged at 576x1024). October's 10-22 % loss (10-13) is
  gone; the gain is about half of Mesa's.
- **The daemon's own paths** (`gpu_frame_stages.py`, its three modes, 5 rounds alternating, B at 1280x720 8 more): the outputs the same bytes with 0 and 1 in
  every mode and round. Where a process holds its speed: the host path's network 1.5 % faster, A
  and B at 1280x720 and 0.4; B at 1920x1080 and 0.4 1.8 % faster on the GPU image path (32.18 ->
  31.59 ms, 5 of 5 pairs), its network 1.9 % on the frames that never leave the GPU (24.32 ->
  23.85, 5 of 5). At 1280x720 the two GPU paths change speed state from process to process (B's
  frames 14-35 ms, the network alone 12.4-29.5, while the host path in the same process holds
  12.5-12.9): the constant cannot be seen there; in the fast state both read 14.3-14.9 ms.
- **The checks owed from 11-21:** `8c82133` again, by column against `XMX_FUSED_BY_COLUMN=0`, 5 rounds alternating: B 576x1024 39.97 against 41.65 ms, A 78.66
  against 81.48, 5 of 5 each, the bands apart; the window blocks 8 % and the feed-forwards 15-17 %
  slower by row: the 4 % holds. The setup window's self-test after `0169ad9`: 105 controls, 217
  keys; and its pacing block (`Merge-PacingFromProfile`, `6c61d486`, 10-23) was a bare `{ }`,
  which PowerShell prints instead of running, so its four checks never ran. Now `& {`
  (`dist-tools/windows-wizard.ps1`): it passes, and fails as it should with the function broken.

**Verdict:** stably faster by the median, never slower, the same bits: the constant goes
on for Intel's Windows driver too. **Done** (11-22, afternoon):
`libxmx.c` turns it on for `VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS` as for Mesa, and the comments
in `publish.glsl`, `e4m3_probe.py` and notes/CLAUDE.md say so. Checked: CMake and MSVC with no
warning, CTest 72 of 72; the default reads on here and `XMX_E4M3_MAGIC=0` turns it off; the heads
with the default are Linux's. **Next on Linux:** fetch and fast-forward; nothing changes on Mesa.
**Next on Windows:** nothing for this; the next release carries it.

## The GPU image path on by default on Linux, and exact on Mesa (2026-11-22, morning, branch `newnr`)

- **What ran on the CPU on Linux**: the daemon's passes around the network, the frame's resize and
  features, the head's upscale, the composition and the encode. The network itself has always run
  on the GPU. The GPU image path existed (`NR_GPU_IMAGE=1`, which the Windows release sets) and was
  off by default everywhere, because on Mesa it was not the host path's bytes (below, the night).
- **Exact on Mesa now.** The night's half rounding (`fff7ea5`), and the division:
  `image_compose.comp`'s and `image_history.comp`'s `divide` and `image_preprocess.comp`'s
  `area_divide` have `_f64` builds (`NR_DIVIDE_F64`) that divide through double. libxmx takes them
  on Mesa's ANV where the device has `shaderFloat64`, and turns the feature on at device creation
  (`xmx_image_divide_f64`; `XMX_IMAGE_DIVIDE_F64=0|1`). `xmxres.image_shader` picks the build, and
  `image_path_exact` is true there as well, so the image parity tests run on Linux now and pass
  (`test_image_compose`, `_history`, `_preprocess`, `_pipeline`). The default builds are byte for
  byte as before, and Intel's Windows driver keeps them.
- **On by default on Linux** (`nr_daemon.gpu_image_wanted`): `NR_GPU_IMAGE=1` or `0` decides; unset,
  on where `image_path_exact` holds and the system is not Windows, whose release sets the variable
  itself and whose speed test leaves it unset on purpose. A pipeline that cannot be built, when
  nobody asked for it, leaves the host path with one line instead of failing every frame. A daemon
  with no settings here says `GPU image path ready: transport=gpu-image-host`.
  `test_image_pipeline.py` holds the rule. `docs/DEVS.md` has the variable's row.
- **Measured after** (`gpu_frame_stages.py`, B, median ms a frame; `exact outputs=True` in all
  three; the double division costs nothing seen, the passes 0.86 + 0.67 ms at 1280x720):

  | | host path | GPU image path | frames never leaving the GPU (Windows only) |
  | --- | --- | --- | --- |
  | 1280x720 at 0.4 | 20.4 | 16.6 | 15.7 |
  | 1920x1080 at 0.4 | 40.8 | 30.7 | 28.9 |
  | 1280x720 at 0.5 | 28.6 | 23.9 | 22.7 |

- Checked on Linux: `make test` 74 of 74 in both memory modes, CMake with no warning, CTest 73 of
  73, `build_check.py` (both build systems build the `_f64` shaders, from the same sources with
  the same defines).

**Not run:** a game on Linux. **Next on Windows:** with the night's commits, the MSVC build and
CTest; nothing in the Windows path changes (the `_f64` builds are never chosen on Intel's Windows
driver, and the release's shader list is as it was).

## The network's speed, the night of 11-22: E4M3 by a magic constant on Mesa, and what did not pay (2026-11-22, night, branch `newnr`)

The task: speed the network up at full size after NVIDIA's own structure (activations in E4M3
and the rest). Mesa 26.2.7, `frame_profile.py --warm 25 --runs 5`, every pairing
in two rounds with the order swapped (`work/e4m3act/pair.sh`, `pair_env.sh`). The baselines: B at
1344x768 (1280x720's field) 74 ms on the device, at 512x320 (1280x720 at 0.4) 15.6; A 139 and
30.

**Kept, local, tested: every E4M3 publish by a magic constant on Mesa** (`publish.glsl` constant 5,
`libxmx` `e4m3_magic`, `XMX_E4M3_MAGIC=0|1`). The rounding `NR_E4M3_MAGIC` had since October,
the magnitude plus a power of two that leaves three mantissa bits and the same power taken
away again, is now a specialisation constant: on for Mesa's ANV, off everywhere else, so Intel's
Windows driver, 10-22 % slower with it in October, runs as before.
- The same bits: `src/bench/e4m3_probe.py` 0 mismatches over 1 114 875 inputs; the heads of
  `frame_replay.py` the same with the constant 0 and 1, and those of 11-21 (B 576x1024
  `edcbf478`/`acbd05d9`, 320x512 `df409ac4`/`b6d9870b`, A 320x512 `3e37b87c`/`29d613d2`).
- The device's time, constant 1 against 0: B 1344x768 71.2/70.4 against 73.9/74.4 ms, A
  133.8/133.6 against 140.1/140.3, B 512x320 15.2/14.7 against 15.1/15.3, A 512x320 29.2/26.2
  against 30.9/26.7. The window blocks 8-10 % faster, the fused feed-forwards 4-12 %. On the
  daemon's own path (`gpu_frame_stages.py`, with `NR_GPU_IMAGE=1`, rounds alternating): B at
  1280x720 and 0.4 16.5/16.1 against 17.7/17.6 ms a frame, the network 13.7/13.6 against
  14.6/14.5; A there 30.1/30.0 against 32.2/33.0, the network 26.9/27.0 against 28.9/28.9; B at
  1920x1080 and 0.4 30.7/31.1 against 32.3/34.2, the network 26.0/26.3 against 27.5/27.8.
- `make test` 74 of 74 in both memory modes, `XMX_E4M3_MAGIC=0 make test-gpu` 44 of 44, CMake
  with no warning, CTest 73 of 73. Not built with MSVC.

**Measured and not kept:**
- **Activations as E4M3 bytes**, NVIDIA's layout between its passes (`phase75`). A knockout, the
  staged GEMM reading its A operand as eight bytes where it reads sixteen and decoding them
  (`work/e4m3act/a-bytes-knockout.patch`): the GEMMs with N = 32 gain 5-45 %, every other one
  loses 10-20 % to the decode, and the frame gains nothing (B 1344x768 74.3/77.1 -> 76.5/77.0,
  A 138.8/137.8 -> 143.3/141.3, B 512x320 15.6/15.7 -> 15.9/16.2). Routed to the narrow GEMMs
  alone it could save 1-2 % of a frame before the producers are made to write bytes. The frame
  is not memory-bound: the window blocks and the feed-forwards at full size read and write
  20-40 GB/s against ~80.
- **The 32-channel blocks' skip as half**, as the reference's `numerics.md` has it (half carries
  the accumulators and those skips; ours float32; `work/e4m3act/half-skip.patch`, `NR_HALF_SKIP`):
  no faster (B 74.4/74.1 -> 74.7/75.1 ms), and no closer to NVIDIA (closer on 10 of the 19
  frames with A and with B, the correlation of the change -0.0005 and +0.0001 on average).
- **Half arithmetic for the publishes.** Knockouts, each primitive replaced by the identity
  (`work/ko_*`): `e4m3` is 8 % of B's frame at 1344x768 even by the magic constant (the window
  blocks 15 % of theirs), `half_round` 6.7 %, the feed-forward's gate 3.5 %: the fused kernels
  are bound by their arithmetic as much as by anything. But a half FMA on Mesa does not round
  once (470 of the 65 536 half inputs of the gate differ by an ulp), the gate exact with float32
  FMAs and a half multiply is 6 % faster alone, and the E4M3 publish in half arithmetic, exact
  over every half, is slower than float32's (3.14 against 2.60 ms in `work/probe/gate_probe.py`).
  Nor is a table: the gate and its publish are a function of 65 536 half inputs, and looking
  them up (`work/probe/lut_probe.py`) took 6.58 ms where computing them took 6.20.
- **Spills**: of the pipelines a frame runs (`XMX_PIPELINE_STATS`) only block 0's feed-forward
  spills much (25, 95 fills); the merge's 4 and 54, the window blocks 3-6. Not followed.
- **The window block's weights**, 6 + 2 + 1 KB copied into shared memory for every window: a
  knockout writing a constant there instead takes nothing off (18.86/18.85 against 18.98/19.15
  ms). Its time is ~30 % arithmetic and the rest its structure, as Windows found on 11-15.
- **The 32-row staged build for every GEMM with fewer than 256 64-row blocks** (twice the
  blocks; the same bits): slower everywhere, A at 512x320 29.0/28.9 -> 33.4/31.6 ms, B
  14.9/14.0 -> 16.1/15.9, 768x448 3-8 %. Each block reads B's tile again.
- **A pass's own cost** is ~2.7 us with its barrier (a thousand tiny passes in one submit): B's
  179 at 512x320 are ~0.5 ms of its 15. Fewer passes is not the lever.

**The image path on Linux:** a game on Linux has the daemon's host passes on
the CPU unless `NR_GPU_IMAGE=1`, which the Windows release sets; the GPU path is off on Mesa
because it is not exact there. Measured (`src/bench/gpu_frame_stages.py`, median ms, B; A
the same shape):

| | CPU path | `NR_GPU_IMAGE=1` |
| --- | --- | --- |
| B 1280x720 at 0.4 | 22.2 (prep 3.0, compose 3.2, metadata 0.8) | 17.1 (0.9, 0.7, 0) |
| B 1920x1080 at 0.4 | 39.3 (4.2, 6.5, 1.2) | 30.8 (1.5, 1.4, 0) |
| A 1920x1080 at 0.4 | 62.4 | 54.4 |

And how far from exact: over the 19 frames at 0.4 (`work/vendor/scale_set.py` with
`NR_GPU_IMAGE=1`), A and B, the two paths differed by one level at most, on 0.05-0.22 % of the
values, and agreed with NVIDIA's output to the fourth place. **Two causes, found:**
- `image_compose.comp` rounded the head to half with its own `float(float16_t(v))`, the cast
  Mesa folds away (`publish.glsl`'s constant 1 exists for exactly this): on Mesa the head went
  unrounded. Fixed locally, the same constant 1 (`HALF_BY_CAST`), so Intel's Windows driver keeps
  the cast it had. With it the composed bytes of all 38 (19 frames, A and B, at 0.4) are the CPU
  path's byte for byte, and `gpu_frame_stages.py` reads `exact outputs=True`. `make test` 74 of 74.
- The division the image shaders correct to the CPU's correctly rounded quotient
  (`divide`, `area_divide`: the native quotient, then `q + fma(-q, b, a) / b`) is not corrected
  on Mesa: there the residual is exact in only 5-45 % of cases (`work/probe/fma_probe.py`, the
  quotient laundered through its bits or not), though a lone `fma` is fused, and the result is
  one ulp off in 7-17 %. Divided through double instead (`shaderFloat64`, which this ANV has), the
  four image parity tests pass on Mesa with `image_path_exact` forced (`test_image_compose`,
  `_history`, `_preprocess`, `_pipeline`). Not kept: Intel's Windows path is exact as it is, and a
  module that declares Float64 needs a driver that has it, so it would be a second SPIR-V per
  image shader chosen per driver (`work/probe/image_*-div-f64.patch`). It matters for an exact
  claim on Mesa in the area mean (a scale with an odd factor), the grade and history, not for the
  common path above.

`src/bench/gpu_frame_stages.py`, like `scale_spectrum.py`, had kept the network-time trailer
as the reply since it came in, and refused every frame: it keeps the pixels now. Local.

The frames that never leave the GPU (`gpu-device` above, 15.7 ms against 17.1 at 1280x720 and
0.4) need the shared transport, which the layer has on Windows alone (`#ifdef _WIN32` around
`NR_GPU_TRANSPORT`): on Linux a frame crosses the pipe both ways. A Linux transport (an exported
memory fd) would be a project of its own.

**On `newnr`** (11-22, morning): constant 5
(`75b4626`: `publish.glsl`, `libxmx.c`, `xmxres.py`, `nr_daemon.py`, and `e4m3_probe.py`
comparing against the constant off, since on Mesa `publish.glsl`'s own `e4m3` is the magic one
now; 0 mismatches again over the same inputs), the composition's half rounding (`fff7ea5`), the
two benchmarks' trailer (`f63c41b`) and these notes. Checked at that state: `make test` 74 of 74 in both memory modes, CMake with no warning, CTest
73 of 73; the heads with the constant 0 and 1 the same at 512x320, 576x1024, 1920x1088 and
2560x1472.

The GPU image path went on for Linux with the division that makes it exact on Mesa (above, 11-22,
morning). **Next on Windows:** once this is on GitHub, the
MSVC build and CTest, and `XMX_E4M3_MAGIC=1` timed against the default on Intel's driver
(`frame_profile.py --size 576 1024` and `--size 320 512`, B and A, rounds alternating): October's
10-22 % loss (10-13) came before November's changes on that driver, the staged walk, the E4M3 and
by-column weights and the fused kernels by column; if it gains now, the constant goes on for that
driver too.

## Render scale against NVIDIA's full picture: NVIDIA has no smaller network, and a smaller frame is a different picture (2026-11-22, later, branch `newnr`)

How the render scales players use compare with NVIDIA's full picture, and what NVIDIA's own
`DLSSNR.ScalingRatio` below 1 does. The note is
`notes/phase76-render-scale-against-nvidia.md`.

- **NVIDIA's 310.9.16 always runs the network at the output's size.** With `ScalingRatio` 0.5 its
  output is byte for byte that of 1.0, and it asks for no such parameter. In its code the ratio is
  written for an application by `DLSSNRComputeScalingRatioCallback`: 1.0, or 0.85 for
  `PerfQualityValue` 4, never below 0.5. The evaluation's parser fixes the ratio at 1.0, so the
  smaller network the evaluation can build never runs.
- **Our render scale against NVIDIA's full size**, 19 frames, the daemon's own path:
  - A: correlation of the change 0.993 at 1.0, 0.931 at 0.75, 0.827 at 0.5 and 0.749 at 0.4. The
    residual is 11, 34, 55 and 68 % of NVIDIA's change.
  - B against NVIDIA's B: 0.992, 0.927, 0.789 and 0.751.
  - B against NVIDIA's A: 0.875 at 1.0.
  - The coarse band (a 3 px blur) falls as well: A at 0.5 is 0.846.
- **It is the model.** Our full-size change, taken down to the scale's frame and back up, would
  still be 0.986 at 0.5, so the upscale costs 0.01. NVIDIA's own network on six frames halved to
  640x360 agrees with its full-size picture at 0.737 (A) and 0.777 (B). Ours at 0.5 agrees with
  that half-size picture at 0.978 and 0.984. No upscaler can win this back.
- **Cost on this laptop**, 1280x720's fields, device ms: A 140 / 80-82 / 42-44 / 30-31, B 74 /
  42-43 / 22 / 15.5 at 1.0 / 0.75 / 0.5 / 0.4. At about 42 ms, B at 0.75 is 0.927 of NVIDIA's B
  and 0.834 of its A, where A at 0.5 is 0.827 of its A.
- `src/bench/scale_spectrum.py` had lost two pixels to the daemon's network-time trailer since it
  came in: it reads the reply's pixels from the front now. Local, with the notes; not committed.

**Not decided:** the render scale's texts say a lower scale draws "coarser detail, at
about the same strength" (`nr_knobs.py`, and from it `docs/SETTINGS.md`) or is "cheaper, with
coarser detail" (`Hint.render_scale` in four languages, `windows-wizard.ps1`, and the panel's
tables from it). It draws a different picture: whether to say so, and how.

**Next on Linux:** nothing owed. **Next on Windows:** nothing.

## The half accumulator timed again on Mesa: about 1 % of a frame, and no closer to NVIDIA (2026-11-22, branch `newnr`)

The FP16 accumulator, NVIDIA's own arithmetic, was last timed in a frame at phase 31, behind the ANV
store bug that phase 38 found was not there.

- **The build.** `gemm_staged.comp` takes `-DACC16` as `gemm_resident.comp` does: a `float16_t`
  accumulator, widened to float32 at each store, direct or through the stage (a matrix is stored
  only into an array of its own component type, phase 38). Off by default, and the default
  SPIR-V of the three staged builds was byte for byte as before. Dropped (11-22): the change is `work/acc16/gemm_staged-acc16.patch`, the builds beside it.
- **Speed**, `frame_profile.py --warm 25 --runs 5 --calls 0`, every GEMM kernel built with it
  (resident, tiled, staged, staged32 and its deep build, through `XMX_*_SPV`) against the
  default, five rounds with the order swapped each round, Mesa 26.2.7. Median ms of the device
  (of the staged GEMM):

  | | FP32 | ACC16 |
  | --- | --- | --- |
  | A 1024x576 | 84.12 (49.46) | 82.73 (48.26) |
  | A 512x320 | 30.44 (19.53) | 30.24 (19.19) |
  | B 1024x576 | 43.47 (19.87) | 43.19 (19.47) |
  | B 512x320 | 15.54 (8.33) | 15.26 (8.23) |

  1.2-2.5 % of the staged GEMM, 0.8-1.8 % of the device; the paired differences straddle zero in
  three of the four.
- **Why so little.** The pipelines a frame runs are the specialised ones (`XMX_SPECIALIZE` is 7
  by default), and none of the staged kernel's twelve spills in float32 (Mesa's `INTEL_DEBUG=cs`):
  a subgroup holds four 8x16 accumulators, 16 of its 128 registers. Phase 31's 1.36x came from
  a block that spilled 15 in float32 and none in float16. The fused kernels, which have no
  `ACC16`, spill little: `window_block`'s variants 4-7 each, `ffn_fused`'s none or 41-43, so a
  half accumulator there has a couple of per cent of a frame to find at most.
- **Against NVIDIA** (`work/vendor/compare.py`, the 19 frames of `set_parity.txt`, ours as
  `nr_frame.py --profile standard --intensity 1.0 --resident` with the five kernels): ACC16 is
  closer to the vendor's output on 8 of the 19 frames with A and on 8 with B. The correlation of
  the change moves by −0.0001 on average with A (−0.0019 to +0.0010) and 0.0000 with B (−0.0007
  to +0.0008), the residual's share by +0.3 and 0.0 points. The first frame tried, the 512x320
  crop of MK1, read 0.9921 -> 0.9927 and alone would have said closer.

So on Mesa the half accumulator buys about 1 % and brings the picture no closer to NVIDIA's; it
stays off. Intel's Windows driver is untimed: another compiler, where the staged GEMM's loop
takes 1.2-1.3x Mesa's time.

**Next on Linux:** the speed settings players use against NVIDIA's full picture, and NVIDIA's
own `DLSSNR.ScalingRatio` below 1: done (above, 11-22, later). **Next on
Windows:** nothing.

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
