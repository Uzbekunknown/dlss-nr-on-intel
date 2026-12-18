# Cyberpunk 2077 frame time with XeSS and NR

## Test conditions

Cyberpunk 2077 2.51, built-in benchmark, Windows 11, Intel Core Ultra 7 256V
and Arc 140V, driver 32.0.101.9261, 16 GB system memory. The game used
1920×1080, XeSS Ultra Performance, ray-traced local shadows, VSync off and
XeLL enabled with its frame cap set to 60. The game's separate maximum FPS
switch was off. A cap can hide part of the cost in an FPS comparison.

The installed 0.0.9 XeSS proxy stayed in place for both sides of each pair.
NR used `mode=after`, `cache=0`, shrink, B at scale 0.4 and OpenCL Xe2 fast
with Win32 external memory. The diagnostic native daemon started alongside
the game, using the release settings and weights. The only changes to its
frame path were the timing and logging below. The proxy passed 768×432
to NR and the network ran at 768×448. The log showed 640×360 motion
vectors in format 10 and `history=still`.

## Benchmark

One run per configuration, NR off then on. Display FPS comes from the
game's summary. Rendered FPS divides the row count of `frames.csv` by the
benchmark duration. Timing columns use its original frame time in ms.

| XeSS frame generation | NR | Rendered FPS | Display FPS | Mean | p95 | p99 | Frames over 66.7 ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Off | Off | 49.07 | 49.07 | 20.38 | 25.21 | 29.55 | 0 / 3151 |
| Off | On | 24.98 | 24.98 | 40.04 | 52.22 | 60.70 | 4 / 1603 |
| On | Off | 29.04 | 58.07 | 34.44 | 47.73 | 51.76 | 2 / 1866 |
| On | On | 22.38 | 44.76 | 44.68 | 62.09 | 80.09 | 39 / 1452 |

Without frame generation the mean cost was 19.66 ms per rendered frame.
This nearly doubled the original frame time and reduced FPS by 49.1%.
The p99 grew by 31.15 ms. Within each pair the game's summary differed
only in the results. Across pairs only the frame generation settings changed.

With frame generation the summary counted exactly twice as many frames as
the CSV. NR added 10.24 ms per rendered frame in this pair. Frame pacing
also changed. The slowest frame took 175.62 ms with NR and 74.64 ms without it.

## What the timers measure

`run_between` in `src/dx12/nr_xess.c` queues a signal after the input copy
and conversion. The worker can send the request before the GPU reaches that
signal. The game's queue then waits for NR's answer to this frame. The
continuation applies the edit to the full-resolution picture.

The proxy's submission-to-reply interval starts on the CPU. The daemon's
legacy total includes waiting for the input fence. On regular D3D12 requests,
`ready_wait` measures the interval up to fence readiness and `work` measures
the remaining daemon work. The network timer falls inside `work`. None of
these counters alone measures the FPS cost. Use the change in rendered frame
time between runs for that.

The daemon log also covers frames outside the game's timed section. The
medians below exclude only the first request of each session. Each column
is computed separately, in ms. Network times in the text log are rounded
to whole milliseconds.

| Frame generation | Samples | Input wait | Daemon work | Network | Prep | Compose | p99 work |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Off | 1873 | 21.92 | 16.20 | 15 | 0.82 | 0.30 | 23.10 |
| On | 1729 | 23.20 | 16.31 | 15 | 0.79 | 0.30 | 36.46 |

Without frame generation, the **mean** daemon work was 16.22 ms. The
network accounted for 14.57 ms and everything else in the daemon for
about 1.65 ms. The gap to the measured 19.66 ms increase was about 3.44 ms.
The intervals cover different samples, so the gap is an estimate. It
cannot be assigned to synchronization alone. The proxy also copies,
shrinks and spreads the picture, and the game shares the GPU with NR.

For scale, a separate timestamped replay of a 200-frame Hogwarts Legacy
recording at 1080p, scale 0.4 and stationary history measured 0.31 ms for
the input copy, 0.18–0.19 ms for shrink, 0.40–0.68 ms for spread and 0.30 ms
for the output copy (two baseline runs, medians after 20 answered frames).
Those measurements do not identify the cost of these passes in Cyberpunk.
The GPU timestamps below measure them there.

## GPU timestamps around the split

A diagnostic proxy wrote five GPU intervals for every cut frame: the input
copy, SHRINK, the queue's pause between the two halves, SPREAD and the output
copy, with a timestamp at the start of each frame's first pass. One benchmark
per build, same settings and daemon as above, the benchmark section only
(the last 1519 and 1534 frames). Means in ms.

| Proxy | Game frame on the GPU | Proxy passes | Queue pause | Daemon work | Pause less work | Rest of the frame | FPS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0.0.9 copies | 42.37 | 1.47 | 16.11 | 16.01 | 0.10 | 24.79 | 23.59 |
| FP16 output in place | 41.72 | 0.59 | 16.15 | 16.03 | 0.12 | 24.98 | 23.95 |

The game frame is the interval between two frames' first passes. The proxy
passes were 0.36 ms for the input copy, 0.23 for SHRINK, 0.51 for SPREAD and
0.37 for the output copy. The queue resumed 0.10–0.12 ms after the daemon's
work ended, so the hand-off itself is cheap.

The rest of the frame is the game's own GPU work and any idle time on its
queue outside NR's interval. It was about 25 ms in both runs, against a
20.38 ms frame without NR in an earlier run. Switching NR on and off inside
one run (below) showed that this difference came from the runs, not from NR.

## XeSS's FP16 output read in place

With shrink, SHRINK and SPREAD now read and write an R16G16B16A16_FLOAT XeSS
output through a typed UAV when the device supports typed loads and stores
of that format. This removes both full-resolution copies. Each output texture
keeps its own one-descriptor heap as private data, so a descriptor is never
rewritten while an older frame can still use it. After SPREAD the proxy
restores the command list's state, its descriptor heaps included. Other
formats and devices without typed loads keep the copies. `shrink_texture=0`
in `nr-xess.txt` selects the copies for comparison.

On the 200-frame Hogwarts Legacy recording, a CRC of the whole FP16 output
was the same with both paths for all 594 answered frames in three runs:
history still, history moved, and scale 0.3. Replay medians per frame were
15.79 against 15.91 ms with history still, 16.31 against 17.19 ms with history
moved and 13.26 against 13.84 ms at scale 0.3 (in place against copies).

## A read past the end of SPREAD's copy

`test_nr_xess` removed the device (`DXGI_ERROR_DEVICE_HUNG`) once a test of
the FP16 copies ran before the R11G11B10 exposure test. DRED placed the page
fault on the first page after SHRINK's copy of a 384×256 R11G11B10 output.
That copy is 393,216 bytes, exactly six 64 KiB pages, and the fault named two
recently freed resources at that address. Without the SPREAD dispatch the
fault disappeared. With every address SPREAD computes clamped inside the copy
it remained. A 256-byte tail removed it. The earlier test order had left that
page mapped by chance.

Two fixes followed. Every buffer the proxy creates has a 256-byte tail. A
committed buffer occupies whole 64 KiB pages, so the tail moves such reads
into the buffer's own allocation. SPREAD also stopped reading for threads
outside its extent. `active ? load_texel(at) : 0` evaluates both sides, so
the threads past the last row read up to seven rows beyond the buffer when
the height is not a multiple of 8. Neither change altered the picture. CRCs
of all 1188 replayed frames matched the run before the fix.

## Benchmark after the change

Four more benchmarks without frame generation alternated the 0.0.9 proxy
and the proxy with the FP16 output read in place, under the diagnostic
daemon above. Game settings, render scale and backend were the same as in
the first table. Each run restored the installed proxy and the game's
settings, checked by hash.

| Run | Proxy | Rendered FPS | Mean | p95 | p99 | Frames over 66.7 ms | Network | Daemon work |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 0.0.9 copies | 23.10 | 43.29 | 56.25 | 78.98 | 31 / 1500 | 14.49 | 16.29 |
| 2 | FP16 in place | 26.65 | 37.53 | 50.00 | 64.67 | 13 / 1717 | 13.57 | 15.26 |
| 3 | 0.0.9 copies | 26.01 | 38.45 | 51.31 | 65.26 | 15 / 1676 | 13.72 | 15.46 |
| 4 | FP16 in place | 24.08 | 41.52 | 53.31 | 65.33 | 12 / 1551 | 14.37 | 16.03 |

The proxy with the FP16 output in place averaged 25.36 FPS against 24.55
(+3.3%). The two runs of the 0.0.9 proxy differed by 12.6%, so four runs do
not resolve a change of this size. The first benchmark of the day, 24.98 FPS
with the 0.0.9 proxy, falls inside that range. FPS followed the network
time, which only the GPU's speed changes. Scaled to a 13.6 ms network, the
mean frames were 39.37 ms with the copies and 38.46 ms in place. That 0.9 ms
matches the timestamps, but the scaling is approximate.

Frame time less daemon work and the timed proxy passes was 21.4–21.6 ms in
the two faster runs and 24.8–25.4 ms in the two slower ones, against
20.38 ms without NR in an earlier run. The comparison inside one run below
replaces this reading.

## Why the game's frame grows with NR

Later runs sampled Level Zero's sysman every 10 ms: the busy share of each
engine group, the GPU's actual and requested clock and its throttle reasons.
With OpenCL Xe2 the network runs on the compute engine. The game's queue,
the proxy's passes and the daemon's Vulkan image passes run on the render
engine. frames.csv starts 11.7 s after the proxy's first "XeSS's output" line,
found from the frame times in the switched runs (11.75 and 11.65 s).

Without NR the game alone varied by 20% between two runs, 42.02 and 50.62
FPS. The GPU clock was 1947 and 1904 MHz, so the clock did not explain it.
Level Zero offers no memory clock or bandwidth counters here. With NR the
clock stayed at 1936–1942 MHz, and throttle reasons appeared in at most 4%
of the samples. The GPU was idle at most 1.6 ms a frame with NR and 0.6 ms
without, so NR did not leave the GPU waiting.

Two runs switched NR off and on every 8 s through the setup window's Enable
NR, and 1.5 s after each switch was dropped. Per rendered frame, frame-weighted
over 10 periods without NR and 8 with it:

| NR | Frames | Frame | Render engine | Compute engine |
| --- | ---: | ---: | ---: | ---: |
| Off | 2392 | 20.39 | 19.81 | 4.19 |
| On | 1425 | 37.08 | 22.58 | 17.63 |

NR added 16.69 ms a frame. The compute engine took 13.44 ms more, the
network. The render engine took 2.77 ms more. Of that, the daemon's image
passes took 1.93 ms (prep 1.46, compose 0.47) and the proxy's passes about
0.6 ms. That leaves about 0.2 ms for the game's own work, within the noise.
In the same state of the machine, the game did not slow down. NR's cost is
its own work, about 15.7 ms here, plus about 0.7 ms for the proxy's passes
and the queue hand-off. The game's queue waits for all of it on every frame.
Overlapping NR with the game's next frame, as the Vulkan layer's asynchronous
mode does, or a faster network would lower the cost.

Two more runs switched the render scale between 0.4 and 0.15 every 8 s. Each
switch makes a new session, whose first frame took 4–6 s beside the game
(below). Most of each period then ran without NR, so these runs measure
nothing about the scale.

## Motion vectors in R16G16B16A16_FLOAT

Cyberpunk 2077 hands XeSS its vectors in R16G16B16A16_FLOAT at 640×360, and
the proxy followed only R16G16_FLOAT, so the daemon's history stayed still.
Both formats keep x and y as halves in a texel's first word. The proxy now
lays the vectors' buffers out in their own format, and the passes read the
texel size from the low byte of `motion_pitch`, which a D3D12 row pitch
leaves free. Recordings still hold R16G16_FLOAT vectors. In six benchmarks the
daemon followed the picture on every frame after the first (`history=moved`,
for example 1901 of 1902), at 25.57 FPS on average against 25.36 with the
history still.

## Startup

The first request took 1272 ms of daemon work without frame generation and
1068 ms with frame generation, including 1106 and 868 ms respectively
reported under preparation. The game's queue waited for all of it. Offline,
on the replay, the first frame took 288 ms (prep 257 ms). The proxy now hands
a session's first frame to the daemon without the game's queue waiting for
it (`prime`, on unless `prime=0`), and frames go to XeSS whole until the
daemon's fence shows that frame done. In the benchmark the game then ran on
while the daemon spent 4.1–6.3 s on that frame: it shared the GPU with a
game that kept rendering. NR came on after that, with no stall. Separate
from that, the old
proxy waited for the missing named pipe for 10 seconds before launching
its own daemon. On an offline XeSS replay, the updated proxy started its
daemon in 63 ms and connected 560 ms after the first request. The live
benchmark used a prestarted daemon and therefore did not test autostart.
