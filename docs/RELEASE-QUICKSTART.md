# Testing a prebuilt DLSS-NR release

This folder contains the Intel runtime, the Vulkan layer, shaders and Python
modules. It does not contain NVIDIA's DLL or model weights. Windows releases carry
the layer for **64-bit and 32-bit games**, DXVK for DirectX 8–11 games, and **their own
Python** in `python\` (CPython 3.14 with `numpy` and `safetensors`), so nothing else
needs installing.

Windows games use the native 64-bit daemon in `work\nr_daemon.exe` by default; in a
DirectX 12 game the network runs inside the game instead, unless you choose otherwise
(**Run NR inside the game**, below). Setup still uses the bundled Python. If the executable
is missing, games fall back to the Python daemon. To select Python for one game, close the
game, set `NR_DAEMON_NATIVE=0` in its `dlss-nr\nr-env.txt`, turn **Run NR inside the game** off
for a DirectX 12 one, and start the game again. Use `1` to switch back. Installing NR again
rewrites this file.

You need a supported Intel Xe2 GPU, a working Vulkan graphics driver and your own
compatible `nvngx_dlssnr.dll` (Hogwarts Legacy carries one since its DLSS 5 update, in
`Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64`). The Linux release has a
guide of its own, `docs/LINUX-QUICKSTART.md`. You do not need a compiler or the Vulkan SDK. Arc B570/B580
and supported Lunar Lake Xe2 iGPUs are the current targets. Arc A-series (A310 to
A770) is experimental: on Windows NR has computed correctly on every card reported so far (A380,
A750, A770; issue #56), at speeds that vary. If you
have one, double-click `nr_gpu_probe.exe` in this folder: in under a minute it says whether NR
runs on the card and how long its network takes there, without NVIDIA's DLL, and writes
`nr-gpu-report.txt`. Post that file with the **Arc A-series report** issue template.

For an MSVC Windows build, install the
[Microsoft Visual C++ x64 Redistributable](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist)
if its runtime libraries are not already present.

## Windows setup window

Extract the Windows ZIP into a permanent folder and double-click **`NR-Setup.exe`**
(`NR-Setup.cmd` is an alternative).
The window uses Windows PowerShell/WPF, so it opens without Python or a compiler.

**Choose your game** under **My games**: the window lists the games installed through Steam,
Epic (both launchers), GOG, the Xbox app, Ubisoft Connect and EA, and those in Windows' list of
installed programs that look like games. Each row shows the graphics APIs and the upscalers
(XeSS, FSR 3.1, FSR 2, DLSS) found in the game's files, and the way NR goes into it, the highlighted
API: picking a game fills in its executable and its Graphics API below. A game whose files
show only OpenGL, or DirectX 12 with neither XeSS nor FSR 3.1, says why NR cannot run there.
The labels say what the game's files carry, not what the game runs on now: where a game offers
several APIs, set the one chosen here in the game's own options. **Look again** reads the games
anew, for example after installing OptiScaler. **Choose the .exe** keeps the old way: browse to
the game's executable yourself, 64-bit or 32-bit.

A game that has NR from an older release says **NR needs updating**: choose it and press
**Update NR**, which puts this release's files in, even when the old release's folder is gone.

Then select your own `nvngx_dlssnr.dll`.
Setup uses the release's own bundled Python in `python\` automatically. **Install NR** runs
**Check** first, then says what it will do (where NR's files go, which of the game's files it
sets aside, and any warning, such as an anti-cheat) and writes nothing until you agree.

Choose **Vulkan** for a game with its own Vulkan renderer, **DirectX 8–11** for those, and
**DirectX 12 (games with XeSS, FSR 3.1 or OptiScaler)** for a DirectX 12 game that offers
Intel XeSS or AMD FSR 3.1, or one with OptiScaler (v10's plugin, 0.9's XeSS, or a custom
upscaler; below).
For Vulkan and DirectX 8–11 installation puts a `vulkan-1.dll` beside the game, and for
DirectX 8–11 DXVK 3.1.1 as well (in `dxvk\`, with its zlib licence), for the game's
architecture. A game file of the same name is set aside. **Remove NR** deletes the game's
`dlss-nr` folder and these files, NR's own settings among them, and puts the set-aside ones back;
a DLL that changed since, for example in a game update, is left as it is and named.

**DirectX 12 works through the game's own XeSS.** Installation puts NR's `libxess.dll` in
front of the game's, in whichever folder the game keeps it (an Unreal plug-in's too), and
the game's own stays beside it as `libxess_nr_orig.dll`. In the game, choose **XeSS** as
the upscaler: NR then runs on XeSS's output, the upscaled scene before the game draws its
interface, so the interface stays as the game drew it. The first frame through XeSS starts
NR, which takes a few seconds to load the network; **Enable NR** and **Disable NR**
work while the game runs. NR has run in Hogwarts Legacy (XeSS 2.0.2, before and after the game's
DLSS 5 update): at 1280×720 with network B about 26 frames a second at render scale 0.4 and 21
at 0.5 on the Arc 140V, by 2026-11-06; with the game's frame generation the screen shows twice
as many, about 52. **Check** refuses a game whose XeSS has functions NR's does not carry. **Remove NR**
puts the game's `libxess.dll` back; when a game update has replaced NR's, use **Remove NR**
and then **Install NR** again.

**DirectX 12 games with FSR 3.1 and no XeSS.** FSR 3.1 reaches a game through AMD's
FidelityFX API, one DLL beside its executable, `amd_fidelityfx_dx12.dll` (or, from the
FidelityFX SDK 2.0, `amd_fidelityfx_loader_dx12.dll`). Where a game has no XeSS, installation
puts NR's in front of that one, and the game's own stays beside it as
`amd_fidelityfx_dx12_nr_orig.dll`. In the game, choose **FSR 3** (3.1) as the upscaler: NR then
runs on FSR's output, before the interface, as after XeSS. A game with both gets NR in front of
XeSS. FSR 2 and 3.0 are built into their games, with no DLL to stand in front of: for those,
OptiScaler (below). NR has run this way in Hogwarts Legacy (FidelityFX 1.0.1, set to FSR 3 for
the test) on the Arc 140V, 2026-11-12: at 1920×1080 with network B about 18 frames of NR's a
second at render scale 0.4 at the title screen and 15-22 in play, with the game's frame
generation at x4 too. **Check** refuses a FidelityFX DLL with functions NR's does not carry.

**DirectX 12 games through OptiScaler v10 (plugin).** With
[OptiScaler](https://github.com/optiscaler/OptiScaler) v10 (Plugin API v3, nightly builds from
10.0.1-pre1 on), Setup installs NR as an ASI plugin: `dlss-nr.asi` goes into OptiScaler's
`plugins\` folder (`OptiScaler\plugins\` by default, or `[Plugins] Path` when that directory
exists) and NR's settings and log stay beside it in `plugins\dlss-nr\`. No DLL of the game or of
OptiScaler is renamed, and `OptiScaler.ini` does not need a different menu key (`Insert` opens
OptiScaler's own menu, which carries NR's controls on an **NR** tab). Keep `LoadAsiPlugins` on
(`auto` or `true`), then in OptiScaler's menu choose **NR + XeSS** or **NR + FSR** as the
upscaler. When **NR + XeSS** is picked, XeSS does not sharpen: pick **RCAS** under Sharpness in
OptiScaler's menu for the sharpening the game asks for. Each provider loads its own copy of
OptiScaler's upscaler DLL in `plugins\dlss-nr\`, so OptiScaler's FSR 4 patches do not apply to
**NR + FSR** (an Arc 140V runs FSR 3.1.6). Tested on an Arc 140V with OptiScaler 10.0.1-pre1 (network B): Hogwarts Legacy (1920×1080, FSR 3
Quality, render scale 0.4: **NR + XeSS** 28.8 FPS Vulkan / 35.6 FPS OpenCL `exact` vs 83.5 off,
**NR + FSR** 28.2 FPS Vulkan), Cyberpunk 2077 (`-benchmark`, 1920×1080, XeSS + XeFG, render scale
0.4: **NR + XeSS** 37.9 FPS OpenCL `exact` / 41.7 FPS OpenCL `fast`, **NR + FSR** 38.1 `exact` /
37.4 `fast`), and Dead or Alive 6 Last Round (`d3d12.dll`, DLSS input, 1920×1080, render scale
0.3: **NR + XeSS** 35–38 FPS OpenCL `exact`). **Remove NR** removes `dlss-nr.asi`, `plugins\dlss-nr\` and the copied DLLs without
touching OptiScaler.

**DirectX 12 games without XeSS, through OptiScaler 0.9.** Older
[OptiScaler](https://github.com/optiscaler/OptiScaler) 0.9 builds have no plugin API: OptiScaler
takes over a game's DLSS, FSR or XeSS and upscales with XeSS from the `libxess.dll` beside it,
so Setup puts NR's `libxess.dll` in front of OptiScaler's. Put OptiScaler's files beside the
game's executable as its guide says, in `OptiScaler.ini` keep its upscaler on XeSS
(`Dx12Upscaler=auto` or `xess`), and move its menu off Insert, which opens NR's panel
(`ShortcutKey=0x23` puts it on End). Then choose the game's executable and **DirectX 12** in
setup: **Check** names OptiScaler's `libxess.dll` and says if its settings keep NR from the
frames. Use **Remove NR** before you remove OptiScaler. Checked so far in Hogwarts Legacy and
Dead or Alive 6 Last Round with OptiScaler 0.9.4.

**After an OptiScaler custom upscaler.** OptiScaler v10 can upscale with a FidelityFX upscaler
of your own, XMX-SR for one: its DLL goes in `custom\<name>\ffx` in OptiScaler's folder (the
`OptiScaler` folder beside the game's executable, or the one `OptiDllPath` names), and
`Dx12Upscaler=<name>` in `OptiScaler.ini` chooses it. Setup then puts NR's DLL in that folder
under the upscaler's own name, `amd_fidelityfx_upscaler_dx12.dll` as a rule, and the upscaler's
stays beside it as `amd_fidelityfx_upscaler_dx12_nr_orig.dll`, which NR's calls; its other files
(XMX-SR's `fsr-original.dll` and `nvngx_dlss.dll`) stay as they are. NR's DLL cannot call it from
a folder of its own: OptiScaler takes over every DLL named as one of AMD's FidelityFX DLLs,
wherever it is. **Check** names the custom upscaler and its folder, refuses one with functions
NR's DLL does not carry, and says when OptiScaler is set to another upscaler than the one NR is
in front of; NR gets frames only while OptiScaler upscales with it. **Remove NR** puts the
upscaler's DLL back; to update the upscaler, use **Remove NR**, then **Install NR** again. Not
yet run in a game.

For a Vulkan game, choose the executable that draws with Vulkan: NR works only in the one
chosen. Steam starts DOOM (2016)'s `DOOMx64.exe`, which starts `DOOMx64vk.exe` when the
game's Graphics API is Vulkan, so choose `DOOMx64vk.exe` and set the game to Vulkan.
**Check** says when the chosen executable does not load the Vulkan loader itself, and
names the one beside it that does.

**Start the game the way you usually do.** That `vulkan-1.dll` is a small proxy: loaded
into the game, it gives the game's own process NR's settings and passes every Vulkan call
on to Windows' Vulkan loader, or to the game's own copy if it brought one. So Steam's Play
button, a desktop shortcut, Epic, GOG or any other launcher start the game with NR, and
setup changes none of them. **Launch game** starts it from setup. If an earlier setup set
Steam's launch options for NR, **Install NR** and **Remove NR** return them, and Steam
restarts once. A game with anti-cheat may refuse a DLL beside it, or count it as
tampering: test single-player games, offline.

**Not as administrator.** In a program that runs as administrator, Windows' Vulkan loader
ignores where NR's layer is, so NR cannot reach the game. Start the game, and Steam or the
launcher that starts it, without administrator rights. With UAC off, Windows runs every
program as administrator, and NR needs UAC on. The status says when a game runs as
administrator, and **Check** when this window does.

**Speed test.** After the first installation the window measures NR alone on this PC, with no
game: four window sizes, 640×360 to 1920×1080, at the render scale a release starts at (0.4)
and at full scale (1.0), in about half a minute. It shows what the network itself takes for a
frame at each, and the frame rate that time allows. Capturing each frame from the game and
giving it back takes time as well, and the game draws on the same GPU, so in a game the frame
rate is lower than these. **Speed test** runs it again, with no game running. **Save report**
carries the result, the whole round trip too, with the GPU, driver, CPU, memory and power, so
reports from testers say what each GPU does.

Set the game itself to a 1280×720 window for the first comparison. NR starts off;
**Enable/disable NR** changes it while the game runs. If the game was already running
when NR was installed, restart it. The status distinguishes a model that is loaded from
fresh processed game frames; processed-frame throughput is not a game FPS measurement.

**In the game**, **Insert** opens NR's panel, where the settings below and the network change as
you play, and **Home** turns NR on and off. While the panel is open the game does not get your
keys and clicks, unless it reads the keyboard directly or you use a gamepad. With OptiScaler
v10's plugin (`dlss-nr.asi`), NR's standalone panel is not loaded: press **Insert** to open
OptiScaler's menu and use its **NR** tab for on/off, sliders, network, compute backend, and
Save/Revert/Reset.

The top of the panel counts frames: **Screen** is what the game shows, **NR** the frames NR
redrew. With a game's frame generation the first is about twice the second, since the generated
frames come after NR. **Frame counter** keeps the count in a corner of the screen with the panel
shut.

**Profile `hogwarts`** is Hogwarts Legacy's own tuning, as NVIDIA and the game's developers set it
for DLSS 5. It changes the tone half as much as `standard` and draws a little less detail, and
faces and skin milder still. The network finds the skin itself. It works in any game, and was
made for that one.

Open **NR controls** for the same ten live settings as Linux `nr-panel`: render
scale, minimum network side, profile, intensity, detail strength, colour strength,
temporal history, hold, release and scene-cut threshold. Numeric settings have
sliders and editable values; a slider you have clicked also takes the arrow keys.
Changes save automatically after adjusting, and the daemon reads them between frames
without a game restart. Changing scale can rebuild the network's working buffers, so
a drag is saved after release. The readout shows actual network dimensions separately
from requested scale; minimum padding may keep the same size at several scales.

**Frame pacing**, below them, is read by NR when the game starts. **Asynchronous** lets the
network work on one frame while the game draws the next: more frames a second, and what is on
screen is one processed frame behind. **Network on** every 2nd, 3rd or 4th frame repeats the
last result on the frames between: the game runs faster, and the picture changes only on the
network's frames. A change is saved at once, into the installed game as well, and takes effect
when the game starts next. Both wait until **Frames on the GPU** (below) is off, and on the Arc
140V that costs asynchronous mode more than it gives: in Mortal Kombat 11 at 1280×720, render
scale 0.4 and network B, 46 processed frames a second in step on the GPU against 21–24
asynchronous (2026-11-12). It may pay where the game's own frame takes as long as the
network's, as on a discrete card; that is not measured yet.

**Frames on the GPU**, on unless turned off, keeps each frame on the GPU from the game to the
network and back, with no copy through the CPU: in Mortal Kombat 11 it took network B from 19–20
processed frames a second to 37–38 when it came, and B runs there at 46 now (1280×720, render
scale 0.4, Arc 140V). Where a game cannot keep its frames there, NR takes its usual path, and
Save report says why.

**Faster, experimental: the network on every other frame (DirectX 12)**, for DirectX 12 games
alone, takes effect at once, in a running game too. The network answers every other frame, and
on the frame between NR carries its change along the game's motion; a fast turn of the camera is
answered on every frame. In Hogwarts Legacy at 1920×1080, render scale 0.4 and network B on the
Arc 140V the game went from 16.2 frames a second to 18.8 (2026-11-20). Fine detail may pulse
faintly. **Smooth in each new answer of the network**, under it, fades each answer in over the
frames until the next: it pulses less, and costs most of the gain (16.7).

**Async, low latency (DirectX 12)**, off unless chosen, is for DirectX 12 games alone and takes
effect at once too. The game does not wait for NR on every frame: NR's newest finished answer is
carried along the game's motion onto the frames until the next one. The game runs faster (one run
of each in Cyberpunk 2077's benchmark, 1920×1080 on the Arc 140V, 2026-12-30: 49 frames a second
against 43), and while the camera moves the effect is weaker: over a moving scene of Hogwarts
Legacy 84 % of it was left, and half on the worst frame. **Async max lag** is how many frames NR
may fall behind before the game waits for it once: the fewer, the fresher the effect. It does not
go together with the network on every other frame. With OptiScaler v10's plugin the **NR** tab has
the same two controls; what you choose there stays through **Update NR**, and setup shows it.

**Run NR inside the game (DirectX 12)**, on unless turned off, keeps the network in the game's own
process, from the next game start; off, it runs in `work\nr_daemon.exe` beside the game, as in
0.0.9. The picture is the same to the byte and the speed about the same: three runs of each in
Cyberpunk 2077's benchmark on the Arc 140V gave 33 and 34 frames a second (2026-12-31). Inside, NR
starts a little sooner, and its 600–800 MB of memory count as the game's. If the driver resets the
GPU under NR there, NR goes on through `nr_daemon.exe` a few seconds later.

**If a DirectX 12 game closes or freezes as NR comes on**, turn **Run NR inside the game** the other
way first. If it still does, open `nr-xess.txt` beside NR's DLL in the game's folder (with
OptiScaler v10's plugin, in `plugins\dlss-nr\`), change `mode=after` to `mode=before` and start the
game again: NR then runs on the smaller picture XeSS is about to upscale. That costs less, and
leaves halos and trails around moving edges, the more the further XeSS upscales. A player's Shadow
of the Tomb Raider needed it on 0.0.9 (issue #66). A change you make in that file stays through
**Update NR** and goes with **Remove NR**. Either way, please open an issue with the file **Save
report** writes, saved right after: NR's log in it says what closed the game,
and, if you leave a frozen one alone for half a minute, what each of its threads was waiting for.

**Compute backend** chooses what runs the neural network, from the next game start. It is in
**NR controls** and in the in-game panel:
- **Vulkan (default, all Intel GPUs)** (`XMX_OPENCL=0`).
- **OpenCL Xe2 — exact (Arc B-series & Core Ultra)** (`XMX_OPENCL=1`): the same network through
  Intel's OpenCL driver, with Xe2's 2D block reads and DPAS. Where the GPU or its driver lacks
  them, NR runs on Vulkan. The picture is Vulkan's: of 36 captured game frames at render scale
  0.4, 35 came out the same bytes. At full scale with network A about half did, and the others
  differed slightly (48 dB or closer).
- **OpenCL Xe2 — fast, lower precision (Arc B-series & Core Ultra)** (`XMX_OPENCL=fast`): the same
  network in cheaper arithmetic, half precision and partly 8-bit integers. It takes about a third
  less time than exact at render scale 0.4 and half at 1.0. Its picture differs a little from the
  exact one: 44–51 dB on average over saved frames of three games, 38 dB on the worst.

NR's own time for a frame in the speed test, on the Arc 140V with network B and render scale 0.4
(driver 32.0.101.9261, 2026-12-27):

| | 1280×720 | 1920×1080 |
| --- | ---: | ---: |
| Vulkan | 11 ms | 21 ms |
| OpenCL, exact | 7 ms | 12 ms |
| OpenCL, fast | 5 ms | 8 ms |

In Hogwarts Legacy (FSR 3.1, 1680×1050) NR went from 30 frames a second on Vulkan to 35 with
exact and 37 with fast (2026-12-15). OpenCL has also run in Mortal Kombat 11 (DXVK) and
Cyberpunk 2077 (DirectX 12 through XeSS and OptiScaler v10's `dlss-nr.asi`, where `fast` took
the 1080p benchmark from 37.9 to 41.7 FPS and cut median network time from 16 to 10 ms on the
Arc 140V, 2026-12-29). The first start with it takes some seconds longer, while the driver
compiles its programs. On a desktop **Arc B580** (issue #65, 0.0.9, driver 32.0.101.8864),
OpenCL cut network time at 1920×1080 and render scale 0.4 from 6.2 ms (Vulkan) to 3.7 ms
(`exact`) and 3.2 ms (`fast`) on network B, and from 12.0 ms to 7.6 and 6.8 ms on network A
(at full scale 1.0: 29.0 → 16.2 / 14.5 ms on B and 55.2 → 31.9 / 28.1 ms on A).

**Network.** `nvngx_dlssnr.dll` 310.9.16 carries two networks: **A**, the one NR has always
run, and **B**, a smaller one NVIDIA added. With that DLL, **Install NR** takes B out of it
beside A and runs B, the faster one; **NR controls** offers both under **Network**, and the
choice is saved and read when the game starts next, as frame pacing is; the panel in the game
switches at once. The speed test measures each network the release has. With an older DLL NR runs A. On the
Arc 140V B's network takes about half of A's time: at 1280×720 and render scale 0.4, 13 ms
against 24–26, frames sent back to back (2026-11-12). With time between frames, as a game
leaves, the GPU clocks down, and the further for B: on 2026-10-18, with 25 ms between frames, B
took 37–39 ms a round trip there against 22–23 back to back, and A 42–45 against 39–42. B has
run in Mortal Kombat 11 and Hogwarts Legacy.

The button beside a control returns it to its default; **Reset all** writes the
daemon's defaults, including render scale **1.0**. The release starts at **0.4** for
a lighter first test. Reinstallation preserves chosen settings. Existing advanced
values beyond a slider's normal range remain visible in the editable value and are
preserved. The button beside the language switches the light and dark themes.

Under **Launch options**, the optional Fossilize workaround turns off Steam's Fossilize
layer in this game while NR is installed; it does not disable Steam Overlay or modify the
global shader-cache setting. The game arguments there are for **Launch game**, which also
passes the switches the game's own Steam launch options carry — a game that chooses Vulkan
with one, such as `-VULKAN`, needs it there as well.

**Save report** exports settings, version/driver information, what **Check** says, the speed
test, the game's DXVK logs or, for a DirectX 12 game, NR's `nr-xess.log`, and diagnostic log data
without NVIDIA DLLs or weights. The release's private profile and extracted
weights stay on this PC and must not be added to a distributable.
The window supports English, Chinese, Russian and Spanish, chooses its initial language from
Windows, and has a language selector at the top. The manual setup below remains available.

## Manual setup

On Windows, `setup.bat` takes the release's own `python\python.exe`, which has the
packages. Anywhere else, install them into the interpreter the daemon will use:

```text
python -m pip install numpy safetensors
```

On Windows, `py` can replace `python`; on Linux use `python3`. If you use a
virtual environment, activate it and set `NR_PYTHON` to its interpreter before
setup and game launch.

Extract this release into a permanent folder, separate from the game. On Windows,
use an ASCII path such as `C:\dlss-nr-release` and run these commands in Command
Prompt (`cmd.exe`):

```bat
setup.bat --game "C:\Games\MyGame" --dll "D:\MyFiles\nvngx_dlssnr.dll"
```

On Linux the release has its own two commands, `nr-setup` and `nr-run`
(`docs/LINUX-QUICKSTART.md`).

Setup extracts the weights locally, installs the layer and runtime into the
game's `dlss-nr` subfolder, and writes `launch-nr.bat` there.
Keep the release folder: the launcher points the daemon at its weights and
runtime. If setup reports an error, keep its output and stop before launching.

Open the generated launcher and set or check the game executable. For an existing
weight extraction, `--skip-weights` reuses it; setup refuses this option when the
weights are missing. `--dry-run` skips installation into the game, but can still
extract weights into the release folder.

Start with a Vulkan game in a **1280×720** window (or smaller if needed). On Windows, a DirectX
game needs a translation path such as matching DXVK DLLs for D3D8–11; this manual
`setup.bat` does not install DXVK (the setup window does). Back up game-local DLLs
before replacing them. If Steam restarts the game, launch Steam
from the same configured environment so it inherits the layer settings.

If a Windows Steam game starts the daemon but never logs processed frames after
you create the trigger, try disabling Steam's Vulkan shader-cache recording layer
for that launch. This was required for DOOM (2016) on Arc 140V with driver
32.0.101.9033. Set this in the same configured game/Steam launch environment as
the NR variables, before the game starts:

```bat
set "DISABLE_VK_LAYER_VALVE_steam_fossilize_1=1"
```

This disables Fossilize pipeline recording for that process and its children;
it can affect shader-cache warmup. A normal launch without the variable restores
recording. The tested workaround did not require disabling Steam's Vulkan
overlay layer.

The effect starts **off**, with render scale **0.4** configured for the first test.
Keep the game running and use a second terminal to turn it on. Replace the release
path below with yours:

```bat
type nul > "C:\dlss-nr-release\work\nr_trigger"
```

On Linux, use `touch "/path/to/release/work/nr_trigger"`. Delete that file to turn
the effect off. Read `work/nr_daemon.log` in the release folder to confirm processed
frames. Keep the release path ASCII on Windows, and stop the previous daemon when
switching releases.

Compare the same scene with the effect off and on. This adds work per frame; an
optimization reduces its cost rather than promising more FPS than the game
without the effect.

Report the release/commit, GPU/CPU, OS/driver, game/API, resolution, render scale,
`min_extent`, FPS off/on and daemon output in the project's
[Issues](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues).

Maintainers: `packaging/linux/deploy.sh --release <folder>` / `packaging\windows\deploy.bat --release <folder>` assembles a new or empty folder
from a complete build. Linux's release build compiles the host passes for
`x86-64-v3` (AVX2 and F16C), the floor every build uses; with `--skip-build`, supply
binaries compatible with the target CPU and OS. This folder is platform-specific.
User-extracted weights and the user-supplied DLL are local files and should not be
included in a release.
