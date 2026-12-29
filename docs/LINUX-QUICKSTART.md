# DLSS-NR on Intel: the Linux release

This folder runs NVIDIA's DLSS 5 neural rendering network on an Intel Arc GPU under Linux, in
Steam games through Proton and in native Vulkan games. It carries the Vulkan layer (for 64-bit
and 32-bit games), the GPU runtime, its shaders, and NR's daemon, which runs the network: a
program in C, with a Python one beside it that answers with the same bytes. It does **not** carry
NVIDIA's DLL or anything taken from it: `nr-setup` reads the network out of your own copy.

## What you need

- **An Intel Arc GPU with Mesa's ANV Vulkan driver.** Lunar Lake's Arc 140V and the Arc B570 and
  B580 are the targets; tested here on an Arc 140V with Mesa 26.2 and 26.3. Arc A-series cards under
  Mesa are refused at start-up when they compute NR's matrix shape wrong (issue #48).
- **Python 3.10 or later**, for `nr-setup`'s extraction of the network and for the controls.
  NumPy and safetensors come with `nr-setup` if your Python lacks them; on Debian and Ubuntu that
  needs the `python3-venv` package.
- **glibc 2.38 or later** for the daemon in C (Ubuntu 24.04, Debian 13, Fedora 39 and later).
  On an older system `nr-setup` leaves the daemon to the Python one, slower on the CPU's part of
  a frame, and says so.
- **Your own `nvngx_dlssnr.dll`.** Hogwarts Legacy carries one since its DLSS 5 update, in
  `Engine/Plugins/Runtime/Nvidia/StreamlineCore/Binaries/ThirdParty/Win64`. Network B, about
  twice as fast as A, needs 310.9.16 or later.

## Set it up

Unpack the release into a folder in your home directory and keep it there: Steam's container
sees your home, and every game's launch option will point into this folder.

```sh
tar xf dlss-nr-linux-*.tar.gz
cd dlss-nr-linux-*/
./nr-setup --dll /path/to/nvngx_dlssnr.dll
```

`nr-setup` prepares the Python, runs the GPU check the daemon makes at every start, extracts the
network's weights into `work/mlxw`, writes the layer's manifests into `work/layer`, and prints
the launch option. Run it again at any time: it checks and repairs, and keeps the weights.
`./nr-setup --preset A` switches to network A; `./nr-setup --daemon python` to the Python daemon,
and `--daemon c` back; `./nr-setup --backend opencl --async` saves the optional Xe2 OpenCL and
decoupled async modes into `work/nr-linux.env` (`--backend vulkan --sync` switches back);
`./nr-setup --check` changes nothing.

## Run a game

In Steam, open a game's **Properties > Launch Options** and put in what `nr-setup` printed:

```
"/path/to/dlss-nr-linux-0.0.10/nr-run" %command%
```

That is all a game needs. `nr-run` starts NR's daemon on the host before Steam's container
starts the game, gives the game the layer, and ends the daemon when the game ends. DirectX 8-11
games reach NR through Proton's DXVK, DirectX 12 games through VKD3D-Proton, Vulkan games
directly; OpenGL games do not. In Lutris, Heroic or a script, put `nr-run` in front of the game's
command the same way.

NR is on from the first frame (`NR_START=off nr-run %command%` starts with it off). Frames stay
on the GPU in shared buffers between the layer and the daemon (`NR_GPU_TRANSPORT=0` falls back to
host copies; Vulkan 1.0 games and HDR swapchains fall back on their own).

- **`nr-toggle`** turns it on and off. Bind it to a key in the desktop's settings (on KDE:
  System Settings > Shortcuts > Add New > Command), so it works while the game has the screen.
- **`nr-panel`**, in a terminal, sets the render scale, intensity and the rest while the game
  runs. `nr-ctl` does the same from a script.

There is no in-game panel on Linux: it is built for Windows alone.

## Speed

NR's network runs every frame, so its time sets the frame rate. What NR takes for a frame on the
Arc 140V, in ms, with Mesa 26.2 and the GPU's clock held at 1950 MHz (2026-12-13):

| network, render scale | 1280x720, Vulkan | 1280x720, OpenCL | 1920x1080, Vulkan | 1920x1080, OpenCL |
| --- | ---: | ---: | ---: | ---: |
| B, 0.4 | 14 | 8 | 28 | 14 |
| B, 1.0 | 73 | 35 | 148 | 75 |
| A, 0.4 | 27 | 14 | 49 | 24 |

Vulkan is the default, and OpenCL the first of the optional modes below. On Mesa 26.3 the network
takes 12-14 % less time on Vulkan and the same on OpenCL (2026-12-19). In Cyberpunk 2077 at
1920x1080, render scale 0.4 and network B, OpenCL gave about 35 fps (2026-12-20).

The release starts at render scale 0.4. A lower scale is faster and draws a different picture,
not only a coarser one; a smaller game window is the other lever.

### Optional performance modes (Intel Xe2 / Linux)

Both modes are opt-in (Vulkan synchronous presentation remains the default) and can be enabled
globally via `nr-setup`, per game via `nr-run` flags, or with environment variables:

- **Intel Xe2 OpenCL backend — recommended on Xe2 (`--opencl` / `nr-setup --backend opencl` /
  `XMX_OPENCL=1`):** runs the neural network through Intel's OpenCL driver, with Xe2's 2D block
  reads and DPAS, and shares its buffers with Vulkan without a copy. NR's frame takes about half
  of Vulkan's time (the table above), and the picture does not lag behind the game. It is
  Vulkan's picture: of 36 captured game frames at render scale 0.4, 35 came out the same bytes; at
  full scale with network A about half did, and the others differed slightly (48 dB or closer).
  It needs Intel's OpenCL runtime (`intel-opencl-icd` on Ubuntu and Debian,
  `intel-compute-runtime` on Arch); without it, or where the GPU lacks those reads, NR runs on
  Vulkan.
  `--opencl-fast` (`XMX_OPENCL=fast`) is faster still, and its picture differs a little from the
  exact one (44–51 dB on average over saved frames of three games, 38 dB on the worst; measured on
  Windows). `--vulkan` (`XMX_OPENCL=0`) forces Vulkan for one game.
- **Decoupled async presentation — niche (`--async` / `nr-setup --async` / `NR_LAYER_GPU_ASYNC=1`):**
  decouples neural inference from the game's `vkQueuePresentKHR` (`~0.1 ms` present-thread overhead;
  `nr-run` automatically sets `XMX_QUEUE_FAMILY=compute`). Works well in lighter or FPS-capped games
  where the GPU has spare headroom (e.g. `~50 NR/s` in 720p DXVK titles). In 100%-GPU-bound AAA
  games on an iGPU (like 1080p Cyberpunk 2077 on Arc 140V), `rcs` and `ccs` contend for the same Xe
  cores so the network lags behind fast motion — **synchronous `--opencl` is recommended there**.
  Use `--sync` (`NR_LAYER_GPU_ASYNC=0`) to force synchronous presentation for one game.

Enable OpenCL Xe2 globally for all games using this folder:

```sh
./nr-setup --backend opencl
```

Or enable per game in Steam **Properties > Launch Options**:

```
"/path/to/nr-run" --opencl %command%
```

To also try decoupled async in a lighter / FPS-capped game:

```
"/path/to/nr-run" --opencl --async %command%
```

## When something is wrong

- **The game runs, the picture never changes:** read `work/nr_daemon.log`. No frame lines there
  means the layer never reached the daemon: check the launch option's path, and that
  `nr-setup` ended with "Ready". `nr-run` says on the game's standard error why it started a game
  without NR.
- **A 32-bit game** (many DirectX 9 ones) needs `work/libnr_layer32.so`, which the release has.
- **The game's window stays white and it never starts:** Dead or Alive 5 Last Round does that
  with NR's layer while Proton's esync and fsync are on; why is not known yet. Turn them off in
  that game's launch option: `PROTON_NO_ESYNC=1 PROTON_NO_FSYNC=1 "/path/to/nr-run" %command%`.
- **`nr-setup`'s GPU check failed:** NR would draw a wrong picture with this GPU and driver, so
  it refuses rather than guess. Keep its output and open an issue.
- **"the daemon in C does not start on this system":** `nr-setup` names the library or glibc it
  lacks, and `nr-run` starts the Python daemon instead. `NR_DAEMON_NATIVE=0` in front of `nr-run`
  in one game's launch option does the same for that game.

## Taking it out

Remove the launch option from each game. NR writes nothing into a game's folder; deleting this
folder removes the rest.
