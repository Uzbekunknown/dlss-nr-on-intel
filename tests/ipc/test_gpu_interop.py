"""Controlled same-Intel external memory/semaphore smoke, without a game.

Default launches one private importer process and the C exporter fixture. The
importer executes GPU copies only; diagnostic pixel readback belongs to the C
fixture. --server is private to the test. Never run concurrently with GPU tests.
Windows: opaque Win32 handles over a named pipe. Linux (since 2026-12-12): opaque
file descriptors, which HELLO carries over a socket (SCM_RIGHTS).
"""
from __future__ import annotations
import argparse
import ctypes
import os
from pathlib import Path
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "src/engine"), str(ROOT / "src/ref"), str(ROOT / "src/daemon"), str(ROOT / "src/ipc"), str(ROOT / "tests/daemon")]


def receive(connection, count):
    result = bytearray()
    while len(result) < count:
        piece = connection.recv(count - len(result))
        if not piece:
            raise EOFError("exporter closed a control request")
        result += piece
    return bytes(result)


def receive_packet(connection, count):
    """Linux: the packet and the descriptors that came with it."""
    import socket
    result, fds = bytearray(), []
    while len(result) < count:
        piece, more, _, _ = socket.recv_fds(connection, count - len(result), 4)
        if not piece:
            raise EOFError("exporter closed a control request")
        result += piece
        fds += more
    return bytes(result), fds


def peer_pid(connection):
    import socket
    pid, _, _ = struct.unpack("3i", connection.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED,
                                                          struct.calcsize("3i")))
    return pid


def serve_unix(path, marker):
    """Linux's importer: as Windows', the exports by the descriptors HELLO brings."""
    import socket
    import xmxres as X
    import nr_gpu_transport as T

    runtime = X.Runtime()
    lib = runtime.lib
    if not lib.xmx_external_available():
        raise RuntimeError("driver does not support file-descriptor GPU external memory/semaphores")
    identity = (ctypes.c_ubyte * 32)()
    if lib.xmx_device_ids(identity):
        raise X.failure(lib, "interop identity query")
    contexts = {}
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(path)
    server.listen(4)
    Path(marker).touch()
    released = frames = 0
    while released < 2:
        connection, _ = server.accept()
        fds = []
        with connection:
            try:
                magic, width, height, fmt = struct.unpack("<4I", receive(connection, 16))
                if magic != T.MAGIC:
                    raise ValueError("unexpected GPU magic")
                raw, fds = receive_packet(connection, 128)
                p = T.unpack_packet(raw, width, height, fmt)
                if peer_pid(connection) != p["pid"]:
                    raise ValueError("exporter PID did not match the socket's peer")
                if p["device_uuid"] + p["driver_uuid"] != bytes(identity):
                    raise ValueError("exporter selected a different Intel device or driver")
                key = p["pid"], p["session"]
                if p["action"] == T.HELLO:
                    if key in contexts:
                        raise ValueError("unexpected reused session")
                    if len(fds) != (4 if p["version"] == 1 else 2):
                        raise ValueError(f"HELLO brought {len(fds)} descriptors")
                    # Each import takes its descriptor, as it consumes it or closes it.
                    taken, fds = fds, []
                    inp = X.Buffer.import_fd(taken[0], p["bytes"], p["input_alloc"], p["input_memory_type"])
                    out = X.Buffer.import_fd(taken[1], p["bytes"], p["output_alloc"], p["output_memory_type"])
                    ready = done = -1
                    if p["version"] == 1:
                        ready = lib.xmx_sem_import_fd(taken[2])
                        done = lib.xmx_sem_import_fd(taken[3])
                        if ready < 0 or done < 0:
                            raise X.failure(lib, "interop semaphore import")
                    if not inp.address or not out.address or lib.xmx_buf_host_visible(inp.id) or lib.xmx_buf_host_visible(out.id):
                        raise ValueError("imported shared image buffers must remain unmapped")
                    contexts[key] = inp, out, ready, done
                    detail = os.getpid()
                elif p["action"] == T.FRAME:
                    if fds:
                        raise ValueError("a FRAME brought descriptors")
                    inp, out, ready, done = contexts[key]
                    if lib.xmx_external_acquire(inp.id, out.id, ready):
                        raise X.failure(lib, "interop acquire")
                    runtime.begin()
                    runtime.copy(inp, out, p["bytes"])
                    runtime.submit()
                    if lib.xmx_external_release(inp.id, out.id, done):
                        raise X.failure(lib, "interop release")
                    frames += 1
                    detail = 0
                else:
                    inp, out, ready, done = contexts.pop(key)
                    if (ready >= 0 and lib.xmx_sem_destroy(ready)) or (done >= 0 and lib.xmx_sem_destroy(done)):
                        raise X.failure(lib, "interop destroy semaphore")
                    inp.free()
                    out.free()
                    released += 1
                    detail = 0
                connection.sendall(T.REPLY.pack(0, detail, p["session"] & 0xffffffff, p["session"] >> 32))
            finally:
                for fd in fds:
                    os.close(fd)
    server.close()
    os.unlink(path)
    if contexts or frames != 6:
        raise AssertionError("interop sessions did not finish cleanly")
    print("Importer: six GPU-only copies, two sessions, identity, descriptors and unmapped buffers verified",
          flush=True)


def serve(path, marker):
    if os.name != "nt":
        return serve_unix(path, marker)
    import xmxres as X
    import nr_pipe
    import nr_gpu_transport as T

    runtime = X.Runtime()
    lib = runtime.lib
    if not lib.xmx_external_available():
        raise RuntimeError("driver does not support Win32 GPU external memory/semaphores")
    identity = (ctypes.c_ubyte * 32)()
    if lib.xmx_device_ids(identity):
        raise X.failure(lib, "interop identity query")
    contexts = {}
    server = nr_pipe.server(path, backlog=4)
    flush = nr_pipe._k32.FlushFileBuffers
    flush.argtypes = (ctypes.c_void_p,)
    flush.restype = ctypes.c_int
    Path(marker).touch()
    released = frames = 0
    while released < 2:
        connection, _ = server.accept()
        with connection:
            magic, width, height, fmt = struct.unpack("<4I", receive(connection, 16))
            if magic != T.MAGIC:
                raise ValueError("unexpected GPU magic")
            p = T.unpack_packet(receive(connection, 128), width, height, fmt)
            if T.peer_pid(connection) != p["pid"]:
                raise ValueError("exporter PID did not match the pipe")
            if p["device_uuid"] + p["driver_uuid"] != bytes(identity):
                raise ValueError("exporter selected a different Intel device or driver")
            key = p["pid"], p["session"]
            if p["action"] == T.HELLO:
                if key in contexts:
                    raise ValueError("unexpected reused session")
                # Accept both packet field spellings during the staged rename;
                # the v1 wire fields always carry actual exporter memory indices.
                input_type = p.get("input_memory_type", p.get("input_type"))
                output_type = p.get("output_memory_type", p.get("output_type"))
                inp = X.Buffer.import_win32(p["pid"], p["input_memory"], p["bytes"], p["input_alloc"], input_type)
                out = X.Buffer.import_win32(p["pid"], p["output_memory"], p["bytes"], p["output_alloc"], output_type)
                ready = done = -1
                if p["version"] == 1:
                    ready = lib.xmx_sem_import_win32(p["pid"], p["ready_sem"])
                    done = lib.xmx_sem_import_win32(p["pid"], p["done_sem"])
                    if ready < 0 or done < 0:
                        raise X.failure(lib, "interop semaphore import")
                if not inp.address or not out.address or lib.xmx_buf_host_visible(inp.id) or lib.xmx_buf_host_visible(out.id):
                    raise ValueError("imported shared image buffers must remain unmapped")
                contexts[key] = inp, out, ready, done
                detail = os.getpid()
            elif p["action"] == T.FRAME:
                inp, out, ready, done = contexts[key]
                if lib.xmx_external_acquire(inp.id, out.id, ready):
                    raise X.failure(lib, "interop acquire")
                runtime.begin()
                runtime.copy(inp, out, p["bytes"])
                runtime.submit()
                if lib.xmx_external_release(inp.id, out.id, done):
                    raise X.failure(lib, "interop release")
                frames += 1
                detail = 0
            else:
                inp, out, ready, done = contexts.pop(key)
                if (ready >= 0 and lib.xmx_sem_destroy(ready)) or (done >= 0 and lib.xmx_sem_destroy(done)):
                    raise X.failure(lib, "interop destroy semaphore")
                inp.free()
                out.free()
                released += 1
                detail = 0
            connection.sendall(T.REPLY.pack(0, detail, p["session"] & 0xffffffff, p["session"] >> 32))
            # Match production server semantics: finish delivering the reply
            # before closing the synchronous server pipe endpoint.
            if not flush(ctypes.c_void_p(connection._handle)):
                error = ctypes.get_last_error()
                if error not in (109, 232):  # client may close after reading the entire reply
                    raise OSError(error, "FlushFileBuffers")
    server.close()
    if contexts or frames != 6:
        raise AssertionError("interop sessions did not finish cleanly")
    print("Importer: six GPU-only copies, two sessions, identity and unmapped buffers verified", flush=True)


def run(executable):
    work = ROOT / "work"
    marker = work / f"gpu-interop-ready-{os.getpid()}"
    log = work / f"gpu-interop-importer-{os.getpid()}.log"
    path = (rf"\\.\pipe\nr-gpu-interop-{os.getpid()}" if os.name == "nt"
            else f"/tmp/nr-gpu-interop-{os.getpid()}.sock")
    hidden = {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}
    marker.unlink(missing_ok=True)
    env = os.environ.copy()
    env.update(NR_GPU_TRANSPORT="1", NR_LAYER_ENABLE="0", PYTHONDONTWRITEBYTECODE="1", PYTHONUTF8="1")
    child = None
    try:
        with log.open("wb") as output:
            child = subprocess.Popen([sys.executable, str(Path(__file__).resolve()), "--server", path,
                                      "--marker", str(marker)], cwd=ROOT, env=env, stdout=output,
                                     stderr=subprocess.STDOUT, **hidden)
            deadline = time.monotonic() + 15
            while not marker.exists() and child.poll() is None and time.monotonic() < deadline:
                time.sleep(.05)
            if not marker.exists():
                raise RuntimeError("importer did not become ready: " + log.read_text(encoding="utf-8", errors="replace"))
            result = subprocess.run([str(executable), path], cwd=ROOT, env=env,
                                    text=True, encoding="utf-8", errors="replace", capture_output=True,
                                    timeout=40, **hidden)
            (work / f"gpu-interop-exporter-{os.getpid()}.log").write_text(result.stderr + result.stdout, encoding="utf-8")
            print(result.stdout, end="")
            if result.returncode:
                raise RuntimeError(f"exporter exited {result.returncode}: {result.stderr}\n" +
                                   log.read_text(encoding="utf-8", errors="replace"))
            if child.wait(timeout=5):
                raise RuntimeError(log.read_text(encoding="utf-8", errors="replace"))
        print(log.read_text(encoding="utf-8", errors="replace"), end="")
    finally:
        if child is not None and child.poll() is None:
            child.terminate()
            child.wait(timeout=5)
        marker.unlink(missing_ok=True)
        if os.name != "nt":
            Path(path).unlink(missing_ok=True)


def parity(executable, count=8, width=1280, height=720):
    """Each daemon's answers to the same frames through its GPU transport (the fixture's --frames,
    the bridge the layer uses) and as host frames over its socket: the same bytes, and the C and
    Python daemons' the same as each other. Each run is a fresh daemon, so the histories agree."""
    import tempfile
    import test_daemon_c as D

    preset = "B" if (ROOT / "work/mlxw/dlssnr-b-logical.safetensors").is_file() else "A"
    daemons = (("C", [str(ROOT / "work" / ("nr_daemon.exe" if os.name == "nt" else "nr_daemon"))]),
               ("Python", [sys.executable, str(ROOT / "src/daemon/nr_daemon.py")]))
    env = {key: value for key, value in os.environ.items()
           if key not in ("NR_GPU_ONLY", "NR_LAYER_SPAWNED", "NR_PRESET", "NR_GPU_IMAGE")}
    env.update(NR_GPU_TRANSPORT="1", NR_ROOT=str(ROOT))
    if os.name == "nt":
        env["NR_GPU_IMAGE"] = "1"   # the transport runs on the GPU image path, which Windows asks for
    answers = {}
    with tempfile.TemporaryDirectory(prefix="nr_gpu_parity_") as tmp_s:
        tmp = Path(tmp_s)
        frames = [D._frame_bytes(width, height, i) for i in range(count)]
        for i, frame in enumerate(frames):
            (tmp / f"frame_{i}.bin").write_bytes(frame)
        settings = tmp / "settings.json"
        settings.write_text('{"render_scale": 0.4}', encoding="utf-8")
        for name, command in daemons:
            for path in ("gpu", "host"):
                endpoint = D.make_endpoint(tmp, f"{name.lower()}-{path}")
                proc = subprocess.Popen(command + ["--socket", endpoint, "--settings", str(settings),
                                                   "--root", str(ROOT), "--preset", preset],
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
                try:
                    if path == "gpu":
                        D.connect_endpoint(endpoint, timeout=120.0, proc=proc).close()
                        result = subprocess.run([str(executable), endpoint, "--frames", str(tmp), str(width),
                                                 str(height), str(count)], capture_output=True, text=True,
                                                timeout=300, env=env)
                        if result.returncode:
                            raise AssertionError(f"{name}: the fixture failed ({result.returncode}):\n"
                                                 f"{result.stdout}{result.stderr}")
                        answers[name, path] = [(tmp / f"answer_{i}.bin").read_bytes() for i in range(count)]
                    else:
                        answers[name, path] = D._answers(endpoint, proc, frames, width, height, 44)
                finally:
                    log = D.stop_proc(proc)
                lines = [line for line in log.splitlines() if line.startswith(f"{width}x{height} ")]
                if "rejected" in log or "failed" in log or len(lines) != count:
                    raise AssertionError(f"{name} daemon, {path}: {len(lines)} frame lines\n{log[-3000:]}")
                shared = sum("transport=gpu-shared" in line for line in lines)
                if shared != (count if path == "gpu" else 0):
                    raise AssertionError(f"{name} daemon, {path}: {shared} frames on the GPU transport\n{log[-3000:]}")
    reference = answers["C", "host"]
    for key, got in answers.items():
        for i, (a, b) in enumerate(zip(got, reference)):
            if a == frames[i]:
                raise AssertionError(f"{key} frame {i} came back unchanged")
            if a != b:
                import numpy as np
                x = np.frombuffer(a, np.uint8).astype(np.int16)
                y = np.frombuffer(b, np.uint8).astype(np.int16)
                raise AssertionError(f"{key} frame {i} is not the C daemon's host answer: "
                                     f"{int((x != y).sum())} bytes differ, {float(np.abs(x - y).mean()):.4f} on average")
    print(f"Parity: {count} frames of {width}x{height} (network {preset}), the GPU transport and host frames, "
          f"the C and Python daemons: the same bytes", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--server")
    parser.add_argument("--marker")
    parser.add_argument("--executable", type=Path,
                        default=ROOT / ("work/test_gpu_interop.exe" if os.name == "nt" else "work/test_gpu_interop"))
    parser.add_argument("--no-parity", action="store_true",
                        help="the export and import alone, without the real daemons' frames")
    args = parser.parse_args()
    if args.server:
        serve(args.server, args.marker)
    else:
        run(args.executable)
        if not args.no_parity and os.name != "nt":
            parity(args.executable)
