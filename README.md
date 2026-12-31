# DLSS 5 Neural Rendering on Intel Arc

NVIDIA's DLSS 5 Neural Rendering, the AI pass that redraws a frame's fine detail, running on
**Intel Arc** graphics, on Windows and Linux. No NVIDIA hardware needed.

![Tekken 7, Sergei Dragunov: face and jacket, game on the left, DLSS-NR on the right](https://raw.githubusercontent.com/Uzbekunknown/dlss-nr-on-intel/media/comparisons/tekken7-dragunov.jpg)

It is an **experimental mod**. NVIDIA's network runs on Intel's XMX engines beside the game, so
NR costs frame rate instead of adding it. It does not come with NVIDIA's files: you bring
`nvngx_dlssnr.dll` from a game you own.

## What it looks like

The game's own frame on the left, or on top; the same frame through NR on the right, or below.

![Dead or Alive 5 Last Round: a front-facing close-up, game on the left, DLSS-NR on the right](https://raw.githubusercontent.com/Uzbekunknown/dlss-nr-on-intel/media/comparisons/doa5-closeup.jpg)

![Mortal Kombat 1: Omni-Man and Homelander, game on the left, DLSS-NR on the right](https://raw.githubusercontent.com/Uzbekunknown/dlss-nr-on-intel/media/comparisons/mk1-faces.jpg)

NR does not treat every game alike. In Tekken 7 and Dead or Alive 5 the characters come out
darker and with more texture; Mortal Kombat 1's already detailed faces lose its warm colour grade
instead. Whether that is better is taste. More stills, measured:
[docs/DEVS.md](docs/DEVS.md#what-it-looks-like-measured).

**Checked against NVIDIA's own.** NVIDIA's `nvngx_dlssnr.dll`, run on an NVIDIA GeForce RTX 5060
Ti on the same frames, makes the same change to the picture: on 18 frames of three games,
Hogwarts Legacy among them, its change and ours correlate at 0.989-0.997, with both networks, and
the two pictures are 43-50 dB apart. Inside the network, each of our encoder blocks, given
NVIDIA's own input, gives NVIDIA's output to 0.9994-0.99995. That is at full render scale; at the
render scales used for play the network draws its change on a smaller frame, which leaves part
of NVIDIA's full-size change out. How it was run and measured:
[notes/archive/phases/phase74-vendor-parity.md](notes/archive/phases/phase74-vendor-parity.md),
[phase75-inside-the-network.md](notes/archive/phases/phase75-inside-the-network.md),
[phase76-render-scale-against-nvidia.md](notes/archive/phases/phase76-render-scale-against-nvidia.md).

<sub><sup>Tekken 7 © Bandai Namco Entertainment. Dead or Alive 5 Last Round © Koei Tecmo Games.
Mortal Kombat 1 © Warner Bros. Entertainment Inc.; its guest characters belong to their
respective owners. Shown for comparison.</sup></sub>

## Will it run on my PC?

| GPU | |
| --- | --- |
| Intel Arc 140V (Core Ultra 200V, Lunar Lake) | **Yes**: developed and tested on it |
| Intel Arc B570, B580 (Battlemage) | **Yes**, from players' reports; a B580 is the fastest GPU measured so far |
| Intel Arc Pro B-series (Battlemage) | **Should**: a Pro B70's GPU report says NR runs there; not yet tried in a game |
| Intel Arc B370 (Xe3) | **Yes**, from one player's report: Death Stranding Director's Cut and A Plague Tale: Innocence run well there ([#63](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/63)) |
| Intel Arc A-series (A310 to A770, Alchemist) | **Experimental**: on Windows it computes correctly on every card reported so far, A380, A750 and A770 ([#56](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/56)); an A770 reaches about 40 fps at 1280x720, with render scale 0.4 and network B. Not on Linux for now: Mesa computes NR's matrix shape wrong there ([#48](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/48)) |
| Intel graphics without XMX engines | **No**: NR runs on XMX |

Not sure? `nr_gpu_probe.exe`, in the release, says in under a minute whether NR runs on your GPU
and how long NR's network takes there, without NVIDIA's DLL, and writes `nr-gpu-report.txt`. On
an Arc A-series card, please post that file with the
[Arc A-series report](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/new/choose) template:
it says where the network's time goes on your card.

| The game's graphics | Windows | Linux |
| --- | --- | --- |
| Vulkan | yes | yes |
| DirectX 8 to 11, 64- or 32-bit | yes, through DXVK, which setup installs | yes, through Proton |
| DirectX 12 | games with **Intel XeSS**: choose XeSS as the upscaler; with **AMD FSR 3.1** and no XeSS: choose FSR; others with [OptiScaler](https://github.com/optiscaler/OptiScaler) (v10 installs NR as a plugin with **NR + XeSS** / **NR + FSR** and an **NR** tab; 0.9 uses XeSS — [how](docs/RELEASE-QUICKSTART.md)) | yes, through Proton |

On Windows a Vulkan or DirectX 8–11 game run as administrator, or with UAC turned off, does not
get NR. Anti-cheat may refuse NR's files or count them as tampering: use it in single-player
games, offline.

## Install on Windows

You need:

- the **[latest release](https://github.com/Uzbekunknown/dlss-nr-on-intel/releases/latest)**, which
  brings its own Python: there is nothing else to install for it;
- your own `nvngx_dlssnr.dll`, copied from a game you own that ships DLSS 5 Neural Rendering:
  Hogwarts Legacy since its DLSS 5 update (in
  `Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64`), or NBA 2K27.
  Version 310.9.16 or later holds both of NR's networks, A and B; 310.8 holds A.

Then:

1. Extract the release into a folder of its own and keep it there. Run **`NR-Setup.exe`**.
2. Choose your game under **My games**, which lists the games on your PC with the graphics APIs
   their files carry, or browse to its `.exe` yourself. Choose your `nvngx_dlssnr.dll`, then press
   **Install NR**: it checks the game first, says what it will do, and waits for your OK. The
   first install also measures NR on your PC, in under a minute.
3. Start the game the way you always do: Steam, Epic, a shortcut. In a DirectX 12 game, choose
   **XeSS** as the upscaler, or **FSR 3** where the game has no XeSS.
4. In the game, **Home** turns NR on and off, and **Insert** opens its panel: render scale,
   network, profile, strength and the rest, changed as you play, and a frame counter, which can
   also stay in a corner. In Hogwarts Legacy, profile **hogwarts** is the look NVIDIA and the
   game's developers chose for DLSS 5: milder than `standard`, faces milder still.
5. To take it out, **Remove NR** puts the game's folder back as it was. After a new release, a
   game with NR from an older one says **NR needs updating**: choose it and press **Update NR**.

Every button, the speed test, and setup without the window are in
[the release guide](docs/RELEASE-QUICKSTART.md), which is also the README inside the ZIP.

## Install on Linux

You need an Intel Arc GPU with Mesa's Vulkan driver, Python 3.10 or later, and your own
`nvngx_dlssnr.dll`, as above. From the release, take `dlss-nr-linux-<version>.tar.gz`. Then:

1. Unpack it into a folder in your home directory and keep it there. In that folder run
   `./nr-setup --dll /path/to/nvngx_dlssnr.dll`: it gives Python NumPy and safetensors, checks the
   GPU with NR's daemon, takes the network out of your DLL, and prints a launch option. The daemon
   is a program in C; on a glibc older than 2.38, `nr-setup` leaves it to the Python one.
2. In Steam, paste that line into a game's **Properties > Launch Options**:
   `"/path/to/dlss-nr-linux-<version>/nr-run" %command%`. In Lutris, Heroic or a script, put
   `nr-run` in front of the game's command.
3. NR is on from the first frame. **`nr-toggle`**, bound to a key in your desktop's settings,
   turns it on and off; **`nr-panel`**, in a terminal, sets render scale, network and the rest
   while you play. Linux has no in-game panel.
4. To take it out, remove the launch option: NR writes nothing into a game's folder.

[The Linux guide](docs/LINUX-QUICKSTART.md) is the README inside the archive. To build NR from
source: [docs/DEVS.md](docs/DEVS.md).

## What to expect

NR runs a large neural network on every frame, on the same GPU as the game.

- **On an Arc 140V, play at 1280x720 or lower, with render scale 0.4 and network B**: about 20
  to 60 fps in the games below. At 1080p and full render scale it manages a few frames a second,
  which is for screenshots.
- **On a desktop Arc B570 or B580** you can play at 1920x1080 with render scale 0.5: about 50 fps
  with network B on a B580.
- **On an Arc A770**, about 40 fps at 1280x720 with render scale 0.4 and network B, much as on an
  Arc 140V, and about 22 at 1920x1080; it pulls ahead only at higher resolutions and render
  scales. An A750's XMX engines measure about two thirds of an A770's.
- **Network B**, NVIDIA's smaller model, is up to twice as fast as A and changes the picture a
  little less. Setup chooses it when your DLL has it.
- **OpenCL Xe2** runs the same network through Intel's OpenCL driver instead of Vulkan. On an
  Arc 140V, with network B and render scale 0.4, NR's own frame takes 12 ms instead of 21 at
  1920x1080 and 7 instead of 11 at 1280x720 (`fast`: 8 and 5 ms), and Hogwarts Legacy went from
  30 fps to 35. On a desktop **Arc B580** ([#65](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/65),
  0.0.9), network B at 1920x1080 and render scale 0.4 drops from 6.2 ms (Vulkan) to 3.7 ms
  (`exact`) and 3.2 ms (`fast`), and network A from 12.0 ms to 7.6 and 6.8 ms (31.9 / 28.1 ms at
  full scale 1.0 vs 55.2 ms on Vulkan). Choose `exact` under **Compute backend** in setup's
  **NR controls** or in the panel, and restart the game; `fast` runs in cheaper half/INT8
  arithmetic with E4M3 rounding so it closely matches `exact`'s picture while cutting frame time
  further. On Linux: `./nr-setup --backend opencl`. Vulkan stays the default.
- **A game's frame generation** adds its frames after NR, so the screen shows about twice NR's
  rate: in Hogwarts Legacy with XeSS frame generation, 51-52 fps on screen from NR's 25-26.
- **In a DirectX 12 game**, setup's "Faster, experimental" runs the network on every other frame
  and carries its change along the game's motion onto the frame between: about 16 % more frames
  in Hogwarts Legacy on an Arc 140V. Fine detail may pulse faintly; "Smooth in each new answer"
  softens that and takes most of the speed-up back. "Async, low latency" does not make the game
  wait for NR at all: faster still, with a weaker effect while the camera moves.
- The picture is held steady from frame to frame; a little shimmer can remain where things move.

Every setting, and NR's frame times on each GPU: [docs/SETTINGS.md](docs/SETTINGS.md).

## Tested games

Tested here on an Arc 140V, and by players on their own cards. Each row is how it went on that
date; a later release can do better or worse.

| Game | Tested on | How it ran | Result | Checked |
| --- | --- | --- | --- | --- |
| Hogwarts Legacy, after its DLSS 5 update | Arc 140V | Windows, DirectX 12 through XeSS, network B | 25-26 fps of NR's at 1280x720 and render scale 0.4, and 51-52 on screen with XeSS frame generation x2; profile `standard` or `hogwarts` | 2026-11-06 |
| Mortal Kombat 11 | Arc 140V | Windows, DirectX 11 through DXVK, network B | 58 fps at 1280x720 and render scale 0.4 with OpenCL; 50-53 with Vulkan on 2026-11-29, and about 11.5 at render scale 1.0 on 2026-11-12 | 2026-12-17 |
| Hogwarts Legacy through FSR 3.1 | Arc 140V | Windows, DirectX 12 through the game's FSR 3.1 (FidelityFX 1.0.1), network B | about 16 fps at 1920x1080 and render scale 0.4 in play, and about 19 with setup's "Faster, experimental" (the network on every other frame), the game's frame generation x4 on top; profile `hogwarts` | 2026-11-20 |
| Hogwarts Legacy through FSR 3.1, with OpenCL | Arc 140V | Windows, DirectX 12 through the game's FSR 3.1, network B | 35 fps of NR's at 1680x1050 and render scale 0.4 with OpenCL's `exact`, 37 with its `fast`, and 30 with Vulkan, on the same save | 2026-12-15 |
| Cyberpunk 2077 | Arc 140V | Windows, DirectX 12 through XeSS, network B, OpenCL `fast` | about 25 fps at 1920x1080 (XeSS Ultra Performance) and render scale 0.4 in the game's benchmark, against 42-51 with NR off; with XeSS frame generation x2, 45 on screen against 58 | 2026-12-19 |
| Hogwarts Legacy through OptiScaler v10 plugin (`dlss-nr.asi`) | Arc 140V | Windows, DirectX 12, OptiScaler 10.0.1-pre1 (`NR + XeSS` / `NR + FSR`), network B | `NR + XeSS`: 28.8 fps on Vulkan, 35.6 with OpenCL `exact` (83.5 with NR off); `NR + FSR`: 28.2 on Vulkan, at 1920x1080 (FSR 3 Quality) and render scale 0.4 | 2026-12-28 |
| Cyberpunk 2077 through OptiScaler v10 plugin (`dlss-nr.asi`) | Arc 140V | Windows, DirectX 12, OptiScaler 10.0.1-pre1 (`NR + XeSS` / `NR + FSR`), network B | 1920x1080 benchmark with XeSS + XeFG at render scale 0.4: `NR + XeSS` 37.9 fps with OpenCL `exact` (16 ms net) and 41.7 fps with OpenCL `fast` (10 ms net); `NR + FSR` 38.1 fps `exact` / 37.4 fps `fast` | 2026-12-29 |
| Dead or Alive 6 Last Round through OptiScaler v10 plugin (`dlss-nr.asi`) | Arc 140V | Windows, DirectX 12, OptiScaler 10.0.1-pre1 as `d3d12.dll` (`NR + XeSS` taking DLSS), network B, OpenCL `exact` | 35–38 fps at 1920x1080 and render scale 0.3 in fights (10 ms net) | 2026-12-28 |
| Hogwarts Legacy through OptiScaler 0.9.4 | Arc 140V | Windows, DirectX 12, OptiScaler's XeSS taking the game's XeSS or its FSR 3, network B | about 28 fps of NR's at 1280x720 and render scale 0.4 | 2026-11-05 |
| Dead or Alive 6 Last Round | Arc 140V | Windows, DirectX 12, OptiScaler 0.9.4's XeSS taking the game's DLSS, network B, OpenCL `exact` | about 34 fps at 1920x1080 and render scale 0.3, in fights: the menus have no DLSS, so no NR. The change is subtle there; a higher intensity in the panel shows more of it. OptiScaler goes in as `d3d12.dll`: as `dxgi.dll` it made the game close itself | 2026-12-22 |
| Mortal Kombat Komplete Edition | Arc 140V | Windows, DirectX 9 (32-bit) through DXVK, network A | about 22 fps at 1920x1200 and render scale 0.4 | 2026-12-03 |
| Shadow of the Tomb Raider | Arc B580, a player's report ([#66](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/66)) | Windows, DirectX 12 through the game's XeSS 1.1, network A | runs at 2560x1440 with XeSS at Performance and `mode=before` in `nr-xess.txt` ([how](docs/RELEASE-QUICKSTART.md)); with the default it closed itself on 0.0.9 | 2026-12-31 |
| Silent Hill f | Arc B580, a player's report ([#64](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/64)) | Windows, DirectX 12, the game's FSR at Quality, network B | 45-50 fps at 2560x1080 without frame generation; FSR leaves ghosting there, which NR draws on too, and profiles `hogwarts` and `cinematic` looked best | 2026-12-20 |
| A.I.L.A | Arc B580, a player's report ([#60](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/60)) | Windows, DirectX 12, OptiScaler's XeSS taking the game's FSR, network B | about 40 fps at 2560x1080 and render scale 0.45, and about 110 on screen with XeFG frame generation on top | 2026-12-08 |
| Tomb Raider (2013) | Arc B580, a player's report ([#49](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/49)) | Windows, DirectX 11 (32-bit) through DXVK | about 70 fps with network B on 0.0.8, at 1080p Ultra and render scale 0.45, from 52-57 before it; 37-40 with network A in November | 2026-12-05 |
| Euro Truck Simulator 2 | Arc A770, a player's report ([#37](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/37)) | Windows, DirectX 11 through DXVK | 21-22 fps at 1920x1080 and render scale 0.4 with network B; 6 at full render scale | 2026-11-04 |
| Star Wars Battlefront II (2017) | Arc A770, a player's report ([#37](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/37)) | Windows, DirectX 11 through DXVK | about 22 fps at 1920x1080 and render scale 0.4 with network B, once the player kept the PC's other Vulkan layers out (`VK_LOADER_LAYERS_DISABLE=~implicit~`) | 2026-11-04 |
| Alien: Isolation | Arc A770, a player's report ([#37](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/37)) | Windows, DirectX 11 through DXVK | 17-18 fps | 2026-11-04 |
| Assetto Corsa | Arc B580, a player's report ([#34](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/34)) | Windows, DirectX 11 through DXVK | smooth at 1920x1080 with network B and render scale 0.5; 9-15 fps with network A | 2026-11-03 |
| Euro Truck Simulator 2 | Arc A750, a player's report ([#32](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/32)) | Windows | NR takes 154 ms a frame at 1920x1080 and render scale 0.6, so about 6 fps at most | 2026-11-02 |
| Nuclear Option | Arc A770, a player's report ([#25](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/25)) | Windows, DirectX 11 through DXVK, or Vulkan | 40 fps at 1280x720 and render scale 0.4 through DirectX 11; 23 through Vulkan, on network A | 2026-11-01 |
| Dead or Alive 5 Last Round | Arc 140V | Windows, DirectX 9 (32-bit) through DXVK, network B | about 22 fps | 2026-10-18 |
| DOOM (2016) | Arc B580, a player's report ([#17](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/17)) | Windows, Vulkan | 73 fps at 1920x1080 and render scale 0.4 with network B, 48 with network A | 2026-10-18 |
| Driving Rogue | Arc B580, a player's report ([#17](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/17)) | Windows, DirectX 11 through DXVK | 53 fps at 1920x1080 and render scale 0.5 with network B, 34 with network A; at full scale 18 and 10 | 2026-10-18 |
| Batman: Arkham Knight | Arc B570, a player's report ([#19](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/19)) | Windows, DirectX 11 through DXVK | playable at 2560x1440 and render scale 0.4 | 2026-10-17 |
| Mafia III | Arc B570, a player's report ([#15](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/15)) | Windows, DirectX 11 through DXVK | about 30 fps at 2560x1440, judged by eye | 2026-10-13 |
| Assassin's Creed Unity | Arc B570, a player's report ([#15](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/15)) | Windows, DirectX 11 through DXVK | works | 2026-10-13 |
| Dead or Alive 5 Last Round | Arc 140V | Linux, DirectX 9 (32-bit) through Proton, network B | about 50 fps at 1280x720 and render scale 0.4; NR 24 ms a frame at 0.5 and 75 at 1.0. Needs Proton's esync and fsync off (`PROTON_NO_ESYNC=1 PROTON_NO_FSYNC=1`) | 2026-12-07 |
| Cyberpunk 2077 | Arc 140V | Linux, DirectX 12 through Proton, network B, OpenCL | about 35 fps at 1920x1080 and render scale 0.4, against 60 with NR off, the screen's limit. Ray tracing off (`VKD3D_CONFIG=nodxr`): on Ultra it resets the GPU there even without NR | 2026-12-20 |
| DOOM (2016) | Arc 140V | Linux, Vulkan through Proton, network B | NR 18 ms a frame in a 960x540 window at render scale 0.5, 44 ms at 1.0 | 2026-12-07 |
| NEEDY GIRL OVERDOSE | Arc 140V | Linux, DirectX 11 through Proton, network B | NR 39 ms a frame at 1920x1080 and render scale 0.5; a 2D game, which NR changes little | 2026-12-07 |
| Tekken 7 | Arc 140V | Linux, DirectX 11 through Proton, network A | 30 fps at 800x450 and render scale 0.35 | 2026-09-27 |
| Mortal Kombat 1 | Arc 140V | Linux, DirectX 12 through Proton, network A | works; at full render scale it ran out of memory beside the game | 2026-09-16 |

Tried another game? Tell us how it went, with the file **Save report** writes:
[open an issue](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/new/choose).

## If it does not work

- **Nothing changes.** Check that NR is on: **Home** in the game, or **Enable NR** in the setup
  window. A DirectX 12 game must use XeSS as its upscaler, or FSR 3 where it has no XeSS. In a
  Vulkan game NR is only in the
  `.exe` you chose; **Check** names the one that draws with Vulkan (DOOM 2016: `DOOMx64vk.exe`).
- **It is very slow.** Lower the game's resolution first, then the render scale, and use network B.
- **It stopped after a game update.** **Remove NR**, then **Install NR** again.
- **A DirectX 12 game closes or freezes as NR comes on.** Turn **Run NR inside the game** in setup's
  **NR controls** the other way; [the guide](docs/RELEASE-QUICKSTART.md) has a second thing to try.
- **The game closes while loading.** The GPU shares the PC's memory: close other programs and
  lower the render scale.
- **Still stuck?** Press **Save report** in the setup window and attach the file to an
  [issue](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/new/choose).

## How this was built

**This project was written by AI agents**: Claude Opus 5 and 5.5, and ChatGPT Astra and Sol in a
parallel tree, under the author's direction. All breakdowns and analysis are written by AI. What that means,
and the evidence offered instead of a line-by-line defence:
[docs/DEVS.md](docs/DEVS.md#how-this-was-built).

## More

- [docs/DEVS.md](docs/DEVS.md): building and running from source, Linux, the control tools, tests.
- [docs/SETTINGS.md](docs/SETTINGS.md): every setting, and measured frame times.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): the recovered network, for running it elsewhere.
- [notes/INDEX.md](notes/INDEX.md): what was measured, the wrong turns included.

## Support the project

If NR is useful to you, you can support its development on
[Ko-fi](https://ko-fi.com/uzbekunknown).

## Credits and licences

**Apache License 2.0**: [LICENSE](LICENSE) and [NOTICE](NOTICE).

- [MLX-DLSS](https://github.com/iamwavecut/MLX-DLSS) (Apache-2.0) recovered the network's graph
  from vendor captures, and its tools extract the weights.
- [OpenDLSS-NR](https://github.com/maanHimself/OpenDLSS-NR) (MIT): where that graph and the
  vendor's differ, this port follows it, checked block by block (`notes/archive/topics/opendlss-reference.md`).
- DLSSNR-AMD by mochizuki0323 (MIT; its repository is no longer on GitHub): the cut in the
  game's DirectX 12 command list that NR's XeSS and FSR 3.1 paths are built on.
- AMD's [FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) (MIT): its
  API headers lay out the types NR's FSR 3.1 path reads.
- [OptiScaler](https://github.com/optiscaler/OptiScaler)'s plugin SDK (MIT):
  `third_party/optiscaler/optiscaler_plugin.h` defines the Plugin API v3 interface that
  `dlss-nr.asi` implements (OptiScaler itself is GPL-3.0 and is not included).
- [Dear ImGui](https://github.com/ocornut/imgui) (MIT) draws the panel in the game, which
  Paimonshen contributed ([#20](https://github.com/Uzbekunknown/dlss-nr-on-intel/pull/20)).
- ksenonbebil contributed the faster softmax and wide matrix kernel in NR's Vulkan network
  ([#62](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/62)).
- [DXVK](https://github.com/doitsujin/dxvk) 3.1.1 (zlib) ships with the Windows release, for
  DirectX 8–11 games.
- [andyvand/dlss-nr-on-vulkan](https://github.com/andyvand/dlss-nr-on-vulkan) (Apache-2.0): the
  CMake build and extra GEMM checks.

DLSS, Neural Rendering and `nvngx_dlssnr.dll` are NVIDIA Corporation's. This is an independent
reimplementation of the inference pass, not affiliated with or endorsed by NVIDIA, and it
contains no NVIDIA code. **No weights and no NVIDIA binary are distributed here.**
