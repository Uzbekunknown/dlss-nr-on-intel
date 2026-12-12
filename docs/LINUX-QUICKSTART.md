# DLSS-NR on Intel: the Linux release

This folder runs NVIDIA's DLSS 5 neural rendering network on an Intel Arc GPU under Linux, in
Steam games through Proton and in native Vulkan games. It carries the Vulkan layer (for 64-bit
and 32-bit games), the GPU runtime, its shaders, and NR's daemon, which runs the network: a
program in C, with a Python one beside it that answers with the same bytes. It does **not** carry
NVIDIA's DLL or anything taken from it: `nr-setup` reads the network out of your own copy.

## What you need

- **An Intel Arc GPU with Mesa's ANV Vulkan driver.** Lunar Lake's Arc 140V and the Arc B570 and
  B580 are the targets; tested here on an Arc 140V with Mesa 26.2. Arc A-series cards under Mesa
  are refused at start-up when they compute NR's matrix shape wrong (issue #48).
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
and `--daemon c` back; `./nr-setup --check` changes nothing.

## Run a game

In Steam, open a game's **Properties > Launch Options** and put in what `nr-setup` printed:

```
"/path/to/dlss-nr-linux-0.0.8.1/nr-run" %command%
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

NR's network runs every frame, so its time sets the frame rate. On the Arc 140V with Mesa 26.2
(2026-12-07), for a 1280x720 game:

| network | render scale 0.5 | render scale 1.0 |
| --- | --- | --- |
| B | 24 ms a frame (about 40 fps at most) | 75 ms |
| A | 42 ms | 138 ms |

The release starts at render scale 0.4. A lower scale is faster and draws a different picture,
not only a coarser one; a smaller game window is the other lever.

### Optional performance modes (Xe2 / Linux)

Two opt-in environment variables can be placed in front of `nr-run` (or written into
`work/nr-linux.env`):

- **`XMX_OPENCL=1`** (Intel Xe2 with Intel NEO OpenCL runtime): runs the neural network through
  OpenCL 2D-Block-IO + XMX DPAS with zero-copy DMA-BUF sharing and bit-exact output (`1.5–1.9x`
  faster network inference; automatically falls back to Vulkan if unavailable).
- **`NR_LAYER_GPU_ASYNC=1 XMX_QUEUE_FAMILY=compute`**: decouples neural inference from the game's
  `vkQueuePresentKHR` so the game runs near native frame rate while the daemon refreshes the NR
  residual asynchronously on the compute queue (`~0.1 ms` present-thread overhead).

Combined example in Steam Launch Options:

```
XMX_OPENCL=1 NR_LAYER_GPU_ASYNC=1 XMX_QUEUE_FAMILY=compute "/path/to/nr-run" %command%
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
