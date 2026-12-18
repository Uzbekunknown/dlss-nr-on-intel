#!/usr/bin/env python3
"""NR's own speed on this PC: the setup window's speed test, and what Save report carries of it.

Synthetic frames at four window sizes, at the render scale a release starts at (0.4) and at full
scale (1.0), along the path a game's frames take (`--path`):
- `gpu`, Windows' default since 2026-12-01: the frames on the GPU, as a game's are with setup's
  GPU path, which a Windows release turns on (NR_GPU_IMAGE and NR_GPU_TRANSPORT: the layer's and
  the DirectX 12 proxy's shared buffers). The daemon's own pipeline runs in this process with the
  settings such a daemon starts with, each frame in a device buffer as a game's arrives, through
  the frame in C (`GPUImagePipeline.process_device`). Until then the test measured `pipe` on
  Windows too, whose round trips read 10-20 ms worse at 1920x1080 than a game waits for.
- `pipe`: the daemon started as the layer starts it, handed each frame over its own transport,
  one connection a frame as nr_layer.c makes them, and its answer back: the path of a game whose
  frames cannot stay on the GPU (setup's GPU path off), and Linux's.
Two times for each:
- the network's (the middle of the daemon's `gpu in+run+out` split on `pipe`, the pipeline's own
  figure on `gpu`): what the network itself takes for a frame;
- the round trip a game waits for: on `pipe` the frame there and back, the passes around the
  network and the network; on `gpu` the frame from its first submission to its answer, which
  leaves out the 144-byte request a game sends over the pipe and the copy into its swapchain.
No game runs, so these are the best NR does on this PC. In a game the game draws on the same
GPU, so its frame rate is lower.

The GPU is warmed first, untimed (WARM_SECONDS of the heaviest case): Intel's Windows driver lowers
its clock in some periods for work on the GPU alone, and a test that began in one read its light
cases 2-3x slow, where a game's load keeps the clock up.

    python src/bench/speed_test.py [--root RELEASE] [--json FILE] [--preset A|B] [--path gpu|pipe]

Writes JSON: the path, the GPU, how long the model took to load and the network preset it runs,
and for each case the network's field and both times. A named pipe on Windows, a Unix socket
elsewhere. live_rates.py measures docs/SETTINGS.md's table, with its own plan; this one is short
enough for a first install.
"""
import argparse
import json
import os
import pathlib
import re
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import uuid

import numpy as np

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
MAGIC = 0x304E524E
FORMAT_B8G8R8A8 = 44
# Where a release starts (windows_wizard_core.install), then full scale, for comparison: the
# numbers are comparable from one PC to the next only if every PC measures them alike.
MIN_EXTENT = 320
SCALES = (0.4, 1.0)
SIZES = ((640, 360), (800, 450), (1280, 720), (1920, 1080))
# More than live_rates.py's nine and three: through the setup window, with the window itself on
# screen, nine put 1280x720 at 38 ms in one run and 50 in the next.
FRAMES, WARMUP = 15, 5
# Before any case: the heaviest one's frames back to back, untimed, for this long and at least
# three of them. One test of six on Intel's Windows driver read its cases at 0.4 2-3x slow, the
# driver's slow state for GPU-only work, where its cases at 1.0 after them came back to within
# 10 % (HANDOFF 2026-12-01); a game's own load holds the clock up (2026-11-22).
WARM_SECONDS = 3.0
WARM_CASE = (1920, 1080, 1.0)


def backend_of(text):
    """Identify the compute backend from libxmx stderr / daemon log text."""
    for line in text.splitlines():
        if "OpenCL Xe2 backend active" in line:
            return "opencl-fast" if "fast/no-e4m3" in line else "opencl"
    return "vulkan"


def network_of(log):
    """The preset and the block count the daemon's start-up line names, or None: `network preset B
    (dlssnr-b-logical.safetensors), 31 blocks, ...` since 346d300, `network preset A, 71 blocks`
    before it. A reading of the old form alone missed the new one, and every report from 0.0.2 to
    0.0.3 named no network."""
    found = re.search(r"network preset (\w+)\b[^\n]*?(\d+) blocks", log)
    return (found.group(1), int(found.group(2))) if found else None
# The daemon's line for each frame (nr_daemon.process_connection).
LINE = re.compile(r"^(\d+)x(\d+) \S+ in [0-9.]+s .*?gpu (\d+)\+(\d+)\+(\d+)ms.*?"
                  r"network (\d+)x(\d+) scale ([0-9.]+)", re.M)


def frames(width, height, count=3):
    """A few different frames of noise with structure at several scales (live_rates.frame),
    so each is a fresh frame, as in a game that moves, and no bars are found."""
    made = []
    for seed in range(count):
        rng = np.random.default_rng(seed)
        small = rng.random((max(2, -(-height // 16)), max(2, -(-width // 16)), 3))
        coarse = np.repeat(np.repeat(small, 16, axis=0), 16, axis=1)[:height, :width]
        image = np.clip(coarse * 0.7 + rng.random((height, width, 3)) * 0.3, 0, 1)
        out = np.empty((height, width, 4), np.uint8)
        out[..., :3] = (image * 255).astype(np.uint8)
        out[..., 3] = 255
        made.append(out.tobytes())
    return made


def connect(endpoint, deadline):
    """One connection to the daemon, as the layer opens one for each frame."""
    while True:
        try:
            if os.name == "nt":
                return open(endpoint, "r+b", buffering=0)
            import socket
            client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            client.settimeout(600)
            client.connect(endpoint)
            return client
        except OSError as error:
            # All of the pipe's instances busy, or not made yet: the layer waits too.
            if time.monotonic() > deadline:
                raise RuntimeError(f"no answer on {endpoint}: {error}") from error
            time.sleep(0.05)


def round_trip(endpoint, header, payload, want):
    started = time.perf_counter()
    link = connect(endpoint, time.monotonic() + 60)
    try:
        data = memoryview(header + payload)
        if os.name == "nt":
            while data:
                data = data[link.write(data):]
            got = 0
            while got < want:
                piece = link.read(want - got)
                if not piece:
                    break
                got += len(piece)
        else:
            link.sendall(data)
            got = 0
            while got < want:
                piece = link.recv(want - got)
                if not piece:
                    break
                got += len(piece)
    finally:
        link.close()
    if got != want:
        raise RuntimeError(f"the daemon answered {got} of {want} bytes: it refused the frame, "
                           "and its log says why")
    return time.perf_counter() - started


def tail(path, size=4000):
    try:
        return path.read_bytes()[-size:].decode("utf-8", errors="replace")
    except OSError:
        return ""


def warmed(run_frame, seconds=WARM_SECONDS):
    """`run_frame(i)`, the heaviest case's i-th frame, back to back for `seconds` and at least three
    times, untimed: what it ran, for the result."""
    took = []
    started = time.perf_counter()
    while len(took) < 3 or time.perf_counter() - started < seconds:
        took.append(run_frame(len(took)))
    width, height, scale = WARM_CASE
    return {"width": width, "height": height, "render_scale": scale, "frames": len(took),
            "seconds": round(time.perf_counter() - started, 1), "first_ms": round(1000 * took[0], 1),
            "last_ms": round(1000 * took[-1], 1)}


def say_warming():
    width, height, scale = WARM_CASE
    print(f"warming the GPU: {width}x{height} at {scale:g} for {WARM_SECONDS:g} s, untimed",
          file=sys.stderr, flush=True)


def measure(endpoint, log, width, height, scale, count, warmup):
    """One case: the round trips, and the daemon's own lines for the same frames."""
    header = struct.pack("<4I", MAGIC, width, height, FORMAT_B8G8R8A8)
    made, want = frames(width, height), 4 * width * height
    start = log.stat().st_size
    times = []
    for i in range(warmup + count):
        took = round_trip(endpoint, header, made[i % len(made)], want)
        if i >= warmup:
            times.append(took)
    with log.open("rb") as handle:
        handle.seek(start)
        text = handle.read().decode("utf-8", errors="replace")
    lines = [found for found in LINE.findall(text)
             if (int(found[0]), int(found[1])) == (width, height) and float(found[7]) == scale][-count:]
    network_ms = statistics.median(int(found[3]) for found in lines) if lines else None
    times.sort()
    middle = times[len(times) // 2]
    return {"width": width, "height": height, "render_scale": scale,
            "network": [int(lines[-1][5]), int(lines[-1][6])] if lines else None,
            "network_ms": network_ms, "network_fps": round(1000 / network_ms, 1) if network_ms else None,
            "round_trip_ms": round(1000 * middle, 1), "round_trip_min_ms": round(1000 * times[0], 1),
            "round_trip_max_ms": round(1000 * times[-1], 1), "round_trip_fps": round(1 / middle, 1)}


def settings_for(daemon, scale):
    """The knobs a game's daemon starts with (nr_daemon's own defaults, no settings file), at
    `scale` and the release's minimum extent."""
    args = argparse.Namespace(settings=None, profile="standard", intensity=1.0, detail_strength=1.0,
                              colour_strength=1.0, render_scale=scale, temporal=1.0, hold=1.0,
                              release=24.0, cut_limit=0.15, min_extent=float(MIN_EXTENT), dump=None,
                              meter=None)
    return daemon.Settings(args)


def measure_on_gpu(pipe, backend, xmxres, submits, daemon, keeping, width, height, scale, count, warmup):
    """One case on `gpu`: each frame put into a device buffer first, untimed, as a game's frame is
    already on the GPU; then the frame from its first submission to its answer, and the
    pipeline's own times for the network and the passes around it."""
    live = settings_for(daemon, scale)
    raw = backend.runtime.buffer(width * height * 4, np.uint8, kind=xmxres.DEVICE)
    made = [np.frombuffer(frame, np.uint8) for frame in frames(width, height)]
    times, networks, preps, composes = [], [], [], []
    try:
        for i in range(warmup + count):
            raw.upload(made[i % len(made)])
            took = time.perf_counter()
            pipe.process_device(raw, width, height, FORMAT_B8G8R8A8, live, own=submits())
            took = time.perf_counter() - took
            if keeping:
                keeping.frame_done()
            if i >= warmup:
                last = pipe.last
                times.append(took)
                networks.append(float(last["network_ms"]))
                preps.append(float(last["preprocess_ms"]))
                composes.append(float(last["compose_ms"]))
        field = [int(side) for side in pipe.last["network"]]
    finally:
        raw.free()
    times.sort()
    middle = times[len(times) // 2]
    network_ms = round(statistics.median(networks), 1)
    return {"width": width, "height": height, "render_scale": scale, "network": field,
            "network_ms": network_ms, "network_fps": round(1000 / network_ms, 1) if network_ms else None,
            "round_trip_ms": round(1000 * middle, 1), "round_trip_min_ms": round(1000 * times[0], 1),
            "round_trip_max_ms": round(1000 * times[-1], 1), "round_trip_fps": round(1 / middle, 1),
            "prep_ms": round(statistics.median(preps), 2), "compose_ms": round(statistics.median(composes), 2)}


def warm_on_gpu(pipe, backend, xmxres, submits, daemon, keeping):
    """`gpu`'s warm-up: the heaviest case's frames on the GPU, as `measure_on_gpu` runs them."""
    width, height, scale = WARM_CASE
    live = settings_for(daemon, scale)
    raw = backend.runtime.buffer(width * height * 4, np.uint8, kind=xmxres.DEVICE)
    made = [np.frombuffer(frame, np.uint8) for frame in frames(width, height)]

    def run_frame(i):
        raw.upload(made[i % len(made)])
        took = time.perf_counter()
        pipe.process_device(raw, width, height, FORMAT_B8G8R8A8, live, own=submits())
        took = time.perf_counter() - took
        if keeping:
            keeping.frame_done()
        return took
    try:
        return warmed(run_frame)
    finally:
        raw.free()


def run_gpu(root, args, result):
    """`gpu`: the frames on the GPU, as the module's docstring says."""
    started = time.perf_counter()
    # The settings a release's game daemon starts with on this path
    # (windows_wizard_core.layer_environment), and none of this process's own.
    for key in [key for key in os.environ if key.upper().startswith("NR_")]:
        del os.environ[key]
    os.environ.update(NR_ROOT=str(root), NR_GPU_IMAGE="1", NR_GPU_TRANSPORT="1", NR_KEEP_BLOCKS="1")
    if args.preset:
        os.environ["NR_PRESET"] = args.preset
    sys.path.insert(0, str(root / "src" / "daemon"))
    sys.path.insert(0, str(root / "src" / "ipc"))
    try:
        import nr_daemon   # puts src/ref and src/gpu on the path, under NR_ROOT
        import nr_frame
        import nr_weight_models
        import xmx
        import xmxres
        from gpu_image_pipeline import GPUImagePipeline, LocalSubmits
        preset = nr_weight_models.preset_of(args.preset)
        weights = nr_weight_models.weights_path(root / "work", preset)
        if not weights.is_file():
            raise RuntimeError(f"network {preset}'s weights are not in this release ({weights}): "
                               "install NR first")
        # As the daemon starts: a GPU that rounds half or multiplies NR's matrices wrong stops
        # here with the reason (issue #48), before any number is taken for NR's.
        nr_daemon.check_device()
        loading = time.perf_counter()
        backend = nr_frame.ResidentBackend(weights)
        result["model_ready_s"] = round(time.perf_counter() - loading, 1)
        result["daemon_ready_s"] = round(time.perf_counter() - started, 1)
        result["device"] = xmx.device_name()
        result["preset"], result["blocks"] = preset, backend.topology.block_count
        result["memory"] = xmx.memory_note()
        result["backend"] = {1: "opencl", 2: "opencl-fast"}.get(
            getattr(backend.runtime, "opencl_mode", 0), "vulkan")
        # As the daemon's frames do on Windows: NumPy's large blocks kept from frame to frame.
        keeping = None
        if os.name == "nt":
            import nr_alloc
            keeping = nr_alloc if nr_alloc.install() else None
        pipe = GPUImagePipeline(backend)
        try:
            say_warming()
            result["warm"] = warm_on_gpu(pipe, backend, xmxres, LocalSubmits, nr_daemon, keeping)
            for scale in SCALES:
                for width, height in SIZES:
                    case = measure_on_gpu(pipe, backend, xmxres, LocalSubmits, nr_daemon, keeping,
                                          width, height, scale, args.frames, args.warmup)
                    result["cases"].append(case)
                    print(f"{width}x{height} at {scale:g}: network {case['network_ms']} ms, frame on the GPU "
                          f"{case['round_trip_ms']} ms, field {case['network']}", file=sys.stderr, flush=True)
        finally:
            pipe.close()
        result["ok"] = True
    except SystemExit as stop:   # check_device's refusal
        result["error"] = str(stop)
    except (OSError, RuntimeError, ValueError) as error:
        result["error"] = str(error)
    finally:
        result["seconds"] = round(time.perf_counter() - started, 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=pathlib.Path, default=ROOT, help="the release or checkout")
    parser.add_argument("--json", type=pathlib.Path, help="write the result here as well as to stdout")
    parser.add_argument("--frames", type=int, default=FRAMES)
    parser.add_argument("--warmup", type=int, default=WARMUP)
    # The test takes no NR_ setting from its own environment (below), so the preset is asked for.
    parser.add_argument("--preset", type=str.upper, choices=("A", "B"),
                        help="the network the daemon runs (NR_PRESET); A if left out")
    parser.add_argument("--path", choices=("gpu", "pipe"), default="gpu" if os.name == "nt" else "pipe",
                        help="gpu: the frames on the GPU, as setup's GPU path keeps a game's (Windows' "
                             "default); pipe: each frame over the daemon's transport and back")
    args = parser.parse_args()
    root = args.root.resolve()
    result = {"ok": False, "error": None, "path": args.path, "min_extent": MIN_EXTENT, "scales": list(SCALES),
              "frames": args.frames, "warmup": args.warmup, "python": sys.version.split()[0], "cases": []}
    (run_gpu if args.path == "gpu" else run_pipe)(root, args, result)
    text = json.dumps(result, indent=2)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(text, encoding="utf-8")
    print(text)
    return 0 if result["ok"] else 1


def run_pipe(root, args, result):
    """`pipe`: the daemon as the layer starts it, each frame over its transport and back."""
    # The daemon's log and settings stay in the release, overwritten by the next test. On
    # Windows a virtual environment's python.exe starts the interpreter as a child, which ends
    # with this test (NR_LAYER_SPAWNED below) and holds its log open until then.
    room = root / "work" / "speed-test"
    room.mkdir(parents=True, exist_ok=True)
    log = room / "daemon.log"
    settings = room / "settings.json"
    settings.write_text(json.dumps({"render_scale": SCALES[0], "min_extent": MIN_EXTENT}), encoding="utf-8")
    if os.name == "nt":
        endpoint = rf"\\.\pipe\nr_speed_test_{uuid.uuid4().hex[:12]}"
    else:
        endpoint = str(pathlib.Path(tempfile.gettempdir()) / f"nr-speed-test-{uuid.uuid4().hex[:12]}.sock")
    # The daemon as the layer starts it: its keeping of NumPy's blocks, without the layer named
    # in its own Vulkan instance, and marked with this process, so it ends with this test.
    environment = {key: value for key, value in os.environ.items()
                   if not key.upper().startswith("NR_") and key.upper() != "VK_INSTANCE_LAYERS"}
    environment.update(NR_KEEP_BLOCKS="1", PYTHONUTF8="1", PYTHONDONTWRITEBYTECODE="1",
                       NR_LAYER_SPAWNED=str(os.getpid()))
    if args.preset:
        environment["NR_PRESET"] = args.preset
    hidden = {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}
    started = time.perf_counter()
    sys.path.insert(0, str(root / "src/daemon"))
    from nr_paths import windows_daemon
    native = windows_daemon(root)
    command = [native] if native else [sys.executable, str(root / "src/daemon/nr_daemon.py")]
    result["daemon"] = "native" if native else "python"
    with log.open("wb") as output:
        daemon = subprocess.Popen(
            [*command, "--socket", endpoint,
             "--settings", str(settings), "--root", str(root)],
            stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT, env=environment,
            cwd=root, **hidden)
    try:
        # Ready once it listens: the model loads first, and the first start on a PC also builds
        # the driver's shader cache.
        while "listening on" not in tail(log, 1 << 16):
            if daemon.poll() is not None:
                raise RuntimeError(f"the daemon ended (code {daemon.returncode}) before it listened")
            if time.perf_counter() - started > 600:
                raise RuntimeError("the daemon did not listen within 600 s")
            time.sleep(0.2)
        result["daemon_ready_s"] = round(time.perf_counter() - started, 1)
        text = tail(log, 1 << 16)
        result["backend"] = backend_of(text)
        ready = re.search(r"model ready in ([0-9.]+)s on (.+)", text)
        if ready:
            result["model_ready_s"], result["device"] = float(ready.group(1)), ready.group(2).strip()
        network = network_of(text)
        if network:
            result["preset"], result["blocks"] = network
        memory = re.search(r"buffers in (.+)", text)
        if memory:
            result["memory"] = memory.group(1).strip()
        # The warm-up over the pipe, the daemon at the heaviest case's scale; each case below
        # writes its own, which its warm-up frames take.
        say_warming()
        width, height, scale = WARM_CASE
        settings.write_text(json.dumps({"render_scale": scale, "min_extent": MIN_EXTENT}), encoding="utf-8")
        header = struct.pack("<4I", MAGIC, width, height, FORMAT_B8G8R8A8)
        heavy = frames(width, height)
        result["warm"] = warmed(lambda i: round_trip(endpoint, header, heavy[i % len(heavy)],
                                                     4 * width * height))
        for scale in SCALES:
            # The daemon reads its settings between frames; the warm-up frames take the change.
            settings.write_text(json.dumps({"render_scale": scale, "min_extent": MIN_EXTENT}), encoding="utf-8")
            for width, height in SIZES:
                case = measure(endpoint, log, width, height, scale, args.frames, args.warmup)
                result["cases"].append(case)
                print(f"{width}x{height} at {scale:g}: network {case['network_ms']} ms, round trip "
                      f"{case['round_trip_ms']} ms, field {case['network']}", file=sys.stderr, flush=True)
        result["ok"] = True
    except (OSError, RuntimeError) as error:
        result["error"] = str(error)
        result["daemon_log_tail"] = tail(log)
    finally:
        daemon.terminate()
        try:
            daemon.wait(timeout=30)
        except subprocess.TimeoutExpired:
            daemon.kill()
        result["seconds"] = round(time.perf_counter() - started, 1)
        if os.name != "nt":
            try:
                os.unlink(endpoint)
            except OSError:
                pass


if __name__ == "__main__":
    sys.exit(main())
