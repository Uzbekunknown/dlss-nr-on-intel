# DirectX 12: the game's descriptor tables after a cut behind the upscaler (2026-12-31)

A player's report ([#66](https://github.com/Uzbekunknown/dlss-nr-on-intel/issues/66), Arc B580, driver
32.0.101.9261, NR 0.0.9): **Shadow of the Tomb Raider**, DirectX 12 through its XeSS 1.1.0, 1280x720
upscaled to 2560x1440, closes at once when NR comes on with `mode=after`, with `prime=0` too, and runs
with `mode=before`: over 3,400 frames, but for one session that failed with `previous must be a live
buffer of at least 3686400 bytes`. We do not have the game. Both findings below are from the code, a
stand-in and the Arc 140V (driver 32.0.101.9261); whether the first is this game's crash, the game has
still to say.

## The crash: tables set under a heap no longer bound

`mode=before` and `mode=after` cut the game's command list with the same code. They differ in when: the
list's state is taken before XeSS records its work, or after it. XeSS binds a descriptor heap of its own
(`SetDescriptorHeaps`). D3D12 has every descriptor table set under the old heaps set again after that, so
`nr_xess_split.cpp` forgot them at that call. Drivers forget nothing: a table is an address. A game may
count on it: an engine that sets its global tables once a list, or one that binds its heaps again after
XeSS, as XeSS's guide asks, and no more. Cut before XeSS, the second half of such a list got the tables;
cut after it, it got none, and the game drew with whatever a missing table reads as.

A stand-in game with Intel's own XeSS 2.0.2 (one list a frame: heaps, graphics root signature and tables
once at its start, a scene, `xessD3D12Execute`, a post pass that samples XeSS's output through the
tables), NR at strength 0, so that every picture has to be the one without NR:

| after XeSS the game sets again | NR off | `before` | `after`, as in 0.0.9 | `after`, now |
| --- | --- | --- | --- | --- |
| heaps, root signature, tables | right | right | right | right |
| both heaps | right | right | **all black** | right |
| the resource heap alone | right | right | **all black** | right |
| nothing (XeSS in the game's own heap) | right | right | **all black** | right |

Now a list's state keeps, with each root signature and table, the heaps bound when it was set, and the
heap of a type a later call did not name. The second half gets each under its own heaps, then the heaps
bound last, which is what the driver holds without a cut. The log says once when a list had such tables:
`the list has N descriptor tables set before the heaps it has now`. `test_nr_xess`'s "cut under another
heap" fails on 0.0.9's code. The same cut runs after FSR 3.1 and in OptiScaler's plugin.

## The failed session: motion known nowhere

At a scene change some games' vectors lead off the screen everywhere. The history's cut test then asks
the vectors at the frame's extent (`nr_img_follow_eval_cut`), against a buffer of zeros. The Python
pipeline makes that buffer for the frame; the port to C made it for the network's smaller extent, so the
check failed below render scale 1.0: 3,686,400 bytes are 1280x720 at one float a pixel. The frame failed,
and its session with it. `mode=after` hides it for a scene-light output, whose frame the proxy makes
smaller itself (`shrink`), and the daemon then runs it at scale 1. In the C pipeline since it was
written (`6f039a5`, 2026-12-04; releases 0.0.8.1 and 0.0.9). `test_image_c.py` has a frame whose motion
is known nowhere.
