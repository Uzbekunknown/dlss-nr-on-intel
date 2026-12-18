#!/usr/bin/env python3
"""Host parity and live native daemon checks for `nr_daemon` (C binary vs Python contracts)."""
from __future__ import annotations

import os
import pathlib
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [
    str(ROOT / "src" / "daemon"),
    str(ROOT / "src" / "ipc"),
    str(ROOT / "src" / "engine"),
    str(ROOT / "src" / "ref"),
]

import nr_daemon  # noqa: E402
import nr_daemon_owner  # noqa: E402
import nr_gpu_transport as T  # noqa: E402


def daemon_exe() -> pathlib.Path:
    return ROOT / "work" / ("nr_daemon.exe" if os.name == "nt" else "nr_daemon")


def test_exe() -> pathlib.Path:
    return ROOT / "work" / ("test_daemon_c.exe" if os.name == "nt" else "test_daemon_c")


def make_endpoint(tmp: pathlib.Path, tag: str) -> str:
    uid = uuid.uuid4().hex[:12]
    if os.name == "nt":
        return f"\\\\.\\pipe\\nr-daemon-c-{tag}-{uid}"
    return str(tmp / f"{tag}-{uid}.sock")


def connect_endpoint(endpoint: str, timeout: float = 10.0, proc: subprocess.Popen | None = None):
    deadline = time.monotonic() + timeout
    if os.name == "nt":
        import nr_pipe
        while time.monotonic() < deadline:
            if proc is not None and proc.poll() is not None:
                out = proc.stdout.read() if proc.stdout else ""
                raise RuntimeError(f"daemon exited early ({proc.returncode}): {out}")
            try:
                return nr_pipe.NamedPipeClient(endpoint, timeout=5.0)
            except OSError:
                time.sleep(0.05)
        raise TimeoutError(f"timed out waiting for pipe {endpoint}")
    while time.monotonic() < deadline:
        if proc is not None and proc.poll() is not None:
            out = proc.stdout.read() if proc.stdout else ""
            raise RuntimeError(f"daemon exited early ({proc.returncode}): {out}")
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            s.settimeout(5.0)
            s.connect(endpoint)
            return s
        except OSError:
            s.close()
            time.sleep(0.05)
    raise TimeoutError(f"timed out waiting for unix socket {endpoint}")


def recv_exact(conn, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        if hasattr(conn, "recv"):
            chunk = conn.recv(n - len(buf))
        else:
            chunk = conn.recv_into(bytearray(n - len(buf)))  # pragma: no cover
        if not chunk:
            break
        buf.extend(chunk)
    return bytes(buf)


def send_all(conn, data: bytes) -> None:
    if hasattr(conn, "sendall"):
        conn.sendall(data)
    else:
        raise TypeError(f"unsupported conn {type(conn)}")


def stop_proc(proc: subprocess.Popen, log_path: pathlib.Path | None = None) -> str:
    if proc.poll() is None:
        proc.terminate()
        try:
            out, _ = proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, _ = proc.communicate(timeout=5)
    else:
        out, _ = proc.communicate(timeout=5)
    if log_path is not None:
        return log_path.read_text(encoding="utf-8", errors="replace")
    return out or ""


def check_host_parity(texe: pathlib.Path, dexe: pathlib.Path) -> None:
    subprocess.run([str(texe)], check=True)
    samples = [
        r"\\.\PIPE\DLSS-NR_Test/",
        r"\\.\pipe\dlss-nr",
        "/tmp/./dlss-nr-test.sock",
        # POSIX: '..' inside a part that does not exist, and a trailing slash, as abspath has them
        "dlss-nr-missing/./a/../dlss-nr.sock",
        "/tmp//dlss-nr-missing/x/",
    ]
    for ep in samples:
        out = subprocess.check_output([str(texe), "--endpoint-key", ep], text=True).strip().split()
        c_key, c_name = out[0], out[1]
        py_key = nr_daemon_owner.endpoint_key(ep)
        assert c_key == py_key, f"key mismatch for {ep}: C={c_key} vs Py={py_key}"
        if os.name == "nt":
            py_name = nr_daemon_owner.mutex_name(ep)
            assert c_name == py_name, f"mutex mismatch: C={c_name} vs Py={py_name}"
    help_res = subprocess.run([str(dexe), "--help"], capture_output=True, text=True, check=True)
    assert "--device-probe" in help_res.stdout and "--socket" in help_res.stdout
    print("test_daemon_c.py: OK host parity (--endpoint-key & --help)")


def check_frame_lines(texe: pathlib.Path) -> None:
    """The C daemon's frame lines are the Python daemon's word for word (`print_gpu_frame`, and the
    two parts `gpu_line` gives the steady frames C answers), and setup's status and Save report's
    digest read them: with the lines the C daemon printed before, both counted no frame."""
    import contextlib
    import io
    sys.path.insert(0, str(ROOT / "packaging" / "windows"))
    sys.path.insert(0, str(ROOT / "tests" / "checks"))
    import player_reports
    import windows_wizard_core

    out = subprocess.check_output([str(texe), "--frame-lines"], text=True)
    got = dict(line.split("\t", 1) for line in out.splitlines() if "\t" in line)

    class Live:
        def __init__(self, scale):
            self.render_scale = scale

    def python_line(width, height, fmt, scale, transport, **metrics):
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            nr_daemon.print_gpu_frame(width, height, fmt, Live(scale), metrics, transport)
        return text.getvalue().rstrip("\n")

    d3d12 = dict(network=(768, 448), total_seconds=0.0544, change=None, cut=0.00108, network_ms=42.4,
                 preprocess_ms=4.3734, compose_ms=0.0702, history=True, motion=True, joined=True, in_c=True)
    vulkan = dict(network=(512, 320), total_seconds=0.0171, change=0.0123456, cut=0.0, network_ms=12.0,
                  preprocess_ms=1.2125, compose_ms=1.5)
    want = {
        "d3d12": python_line(1920, 1080, 37, 0.4, "gpu-shared-d3d12", **d3d12),
        "shrunk": python_line(768, 432, 44, 0.45, "gpu-shared-d3d12", network=(768, 448), total_seconds=0.0249,
                              change=None, cut=0.21875, network_ms=9.5, preprocess_ms=0.606, compose_ms=0.185,
                              history=True, game_reset=True, cut_over=True, shrunk=True, joined=True, in_c=True),
        "vulkan": python_line(1280, 720, 64, 1.0, "gpu-shared", **vulkan),
        "fenced": python_line(1280, 720, 64, 1.0, "gpu-shared-fence", **vulkan),
        "host": python_line(1280, 720, 64, 1.0, "gpu-image-host", **vulkan),
        # A host frame's interface mask, held count and active area as the GPU path gives them.
        "masked": python_line(1280, 720, 64, 1.0, "gpu-image-host", interface=(57600, 921600), **vulkan),
        # A letterboxed host frame: the crop, 80 rows of bars, after the network's time.
        "boxed": python_line(1280, 720, 64, 1.0, "gpu-image-host", crop=(40, 680, 0, 1280), **vulkan),
        "boxed_d3d12": python_line(1920, 1080, 37, 0.4, "gpu-shared-d3d12", crop=(0, 1080, 120, 1800), **d3d12),
    }
    for name, line in want.items():
        assert got.get(name) == line, f"{name}:\n  C:      {got.get(name)!r}\n  Python: {line!r}"
    head, middle = nr_daemon.gpu_line(1920, 1080, 37, Live(0.4), d3d12, "gpu-shared-d3d12")
    assert (got["head"], got["middle"]) == (head, middle), (got["head"], got["middle"], head, middle)
    # and pillarboxed: the steady frames' line says the letterbox where the whole line does
    _, boxed = nr_daemon.gpu_line(1920, 1080, 37, Live(0.4), dict(d3d12, crop=(0, 1080, 120, 1800)),
                                  "gpu-shared-d3d12")
    assert got["boxed_middle"] == boxed, (got["boxed_middle"], boxed)
    assert got["boxed_middle"].startswith("letterbox 0px of rows and 240px of columns skipped  network ")
    assert "+0ms  letterbox 80px of rows and 0px of columns skipped  network " in got["boxed"], got["boxed"]

    assert "  interface 6% left alone  cut " in got["masked"], got["masked"]
    order = ["d3d12", "steady", "boxed_d3d12", "boxed_steady", "shrunk", "vulkan", "fenced", "host",
             "masked", "boxed"]
    state = windows_wizard_core._new_log_state()
    for name in order:
        windows_wizard_core._parse_log_line(state, got[name])
    assert state["processed"] == len(order), state
    assert state["network_shape"] == [512, 320], state["network_shape"]
    assert state["last_frame"]["transport"] == "gpu-image-host", state["last_frame"]
    groups = player_reports.frames("\n".join(got[name] for name in order))
    assert sum(g["frames"] for g in groups) == len(order), groups
    steady = [g for g in groups if g["output"] == [1920, 1080]]
    assert len(steady) == 1 and steady[0]["frames"] == 4 and steady[0]["transport"] == "gpu-shared-d3d12", groups
    print("test_daemon_c.py: OK frame lines (Python's word for word; setup and Save report read them)")


def check_live_defaults(texe: pathlib.Path) -> None:
    """The live settings a C daemon starts from are the knobs' own defaults: a knob the settings
    file leaves out runs as in the Python daemon (they differed until 12-11, temporal 0.8 against
    1.0 among them, and every frame with a history came out other than Python's)."""
    import nr_knobs
    out = subprocess.check_output([str(texe), "--live-defaults"], text=True)
    got = dict(line.split(" ", 1) for line in out.splitlines() if line.strip())
    assert set(got) == {k.name for k in nr_knobs.KNOBS}, (sorted(got), [k.name for k in nr_knobs.KNOBS])
    for knob in nr_knobs.KNOBS:
        value = got[knob.name]
        if knob.kind == "number":
            assert abs(float(value) - float(knob.default)) <= 1e-6 * max(1.0, abs(knob.default)), \
                f"{knob.name}: C {value}, nr_knobs {knob.default}"
        else:
            assert value == knob.default, f"{knob.name}: C {value!r}, nr_knobs {knob.default!r}"
    print("test_daemon_c.py: OK live defaults (nr_knobs' own)")


def check_live_daemon(dexe: pathlib.Path) -> None:
    weights_a = ROOT / "work" / "mlxw" / "dlssnr-logical.safetensors"
    if not weights_a.is_file():
        print("test_daemon_c.py: skipped live GPU checks (no work/mlxw/dlssnr-logical.safetensors)")
        return

    probe = subprocess.run([str(dexe), "--device-probe", "--root", str(ROOT)],
                           capture_output=True, text=True)
    if probe.returncode != 0:
        print(f"test_daemon_c.py: skipped live GPU checks (--device-probe returned {probe.returncode}: {probe.stdout.strip()})")
        return

    with tempfile.TemporaryDirectory(prefix="nr_daemon_c_") as tmp_s:
        tmp = pathlib.Path(tmp_s)
        settings = tmp / "nr_settings.json"
        settings.write_text('{"profile": "natural"}', encoding="utf-8")

        # 1. Duplicate owner contention: Python holds endpoint lock -> C daemon must exit 0 immediately
        ep_busy = make_endpoint(tmp, "busy")
        py_owner = nr_daemon_owner.EndpointOwner(ep_busy)
        assert py_owner.acquire() is True
        try:
            dup = subprocess.run(
                [str(dexe), "--socket", ep_busy, "--settings", str(settings), "--root", str(ROOT)],
                capture_output=True, text=True, timeout=15,
            )
            assert dup.returncode == 0, f"duplicate daemon exited {dup.returncode}: {dup.stdout} {dup.stderr}"
            assert "already owned" in dup.stdout, dup.stdout
        finally:
            py_owner.release()

        # 2. Live daemon under NR_GPU_ONLY=1 + NR_LAYER_SPAWNED=<keeper_pid>
        ep_live = make_endpoint(tmp, "live")
        keeper = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
        env = dict(os.environ)
        env["NR_GPU_ONLY"] = "1"
        env["NR_LAYER_SPAWNED"] = str(keeper.pid)
        proc = subprocess.Popen(
            [str(dexe), "--socket", ep_live, "--settings", str(settings), "--root", str(ROOT)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env,
        )
        try:
            conn = connect_endpoint(ep_live, timeout=20.0, proc=proc)
            # While C daemon owns ep_live, Python EndpointOwner must report busy (False)
            contender = nr_daemon_owner.EndpointOwner(ep_live)
            assert contender.acquire() is False, "Python acquired endpoint locked by C daemon!"
            contender.release()

            # Header-only legacy packet must be rejected cleanly by NR_GPU_ONLY=1
            send_all(conn, struct.pack("<4I", nr_daemon.MAGIC, 64, 64, 44))
            assert recv_exact(conn, 1) == b"", "expected EOF for host header under NR_GPU_ONLY=1"
            conn.close()

            # Malformed GPU packet (zero session, bad pid) must be rejected without crashing daemon
            conn2 = connect_endpoint(ep_live, timeout=10.0)
            bad_pkt = T.PACKET.pack(
                T.HELLO, 999999, 64, 64, 44, 0, 0, T.D3D12,
                0, 64 * 64 * 4, 64 * 64 * 4 + 16, 64 * 64 * 4,
                1, 2, 3, 0, b"\x00" * 16, b"\x00" * 16,
            )
            send_all(conn2, struct.pack("<4I", T.MAGIC, 64, 64, 44) + bad_pkt)
            assert recv_exact(conn2, 1) == b"", "expected EOF for malformed GPU control packet"
            conn2.close()

            # Killing keeper process must cause NR_LAYER_SPAWNED daemon to exit 0 promptly
            keeper.kill()
            keeper.wait(timeout=5)
            code = proc.wait(timeout=10)
            out = proc.stdout.read()
            assert code == 0, f"expected clean game-exit shutdown (got {code}): {out}"
            assert "has exited; stopping" in out, out
            assert "blocked by NR_GPU_ONLY=1" in out, out
        finally:
            if keeper.poll() is None:
                keeper.kill()
                keeper.wait()
            stop_proc(proc)

        # 3. End-to-end GPU legacy unmasked SDR round-trip (--once)
        ep_frame = make_endpoint(tmp, "frame")
        env2 = dict(os.environ)
        env2.pop("NR_GPU_ONLY", None)
        env2.pop("NR_LAYER_SPAWNED", None)
        proc2 = subprocess.Popen(
            [str(dexe), "--once", "--socket", ep_frame, "--settings", str(settings), "--root", str(ROOT)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env2,
        )
        try:
            conn3 = connect_endpoint(ep_frame, timeout=20.0, proc=proc2)
            w, h, fmt = 1280, 720, 44  # BGRA8_UNORM
            # Non-trivial gradient frame so network computes finite enhanced pixels
            row = bytearray(w * 4)
            for x in range(w):
                row[x * 4 + 0] = (x * 3) & 0xFF
                row[x * 4 + 1] = ((x * 5) + 40) & 0xFF
                row[x * 4 + 2] = ((x * 7) + 90) & 0xFF
                row[x * 4 + 3] = 255
            payload = bytes(row) * h
            send_all(conn3, struct.pack("<4I", nr_daemon.MAGIC, w, h, fmt) + payload)
            reply_pixels = recv_exact(conn3, len(payload))
            trailer = recv_exact(conn3, 8)
            conn3.close()
            assert len(reply_pixels) == len(payload), f"short pixels {len(reply_pixels)}/{len(payload)}"
            assert len(trailer) == 8, f"missing 8-byte trailer ({len(trailer)})"
            t_magic, t_us = struct.unpack("<2I", trailer)
            assert t_magic == nr_daemon.TRAILER_MAGIC, hex(t_magic)
            assert t_us > 0, f"expected non-zero network_us trailer, got {t_us}"
            assert reply_pixels != payload, "frame was returned unmodified"
            code2 = proc2.wait(timeout=10)
            out2 = proc2.stdout.read()
            assert code2 == 0, f"--once daemon exited {code2}: {out2}"
        finally:
            stop_proc(proc2)

        # 4. End-to-end D3D12 Protocol 3 + xmx_serve + live settings reload (when test_gpu_d3d12 exists)
        d3d12_exe = ROOT / "work" / "test_gpu_d3d12.exe"
        if os.name == "nt" and d3d12_exe.is_file():
            import json
            ep_d3 = make_endpoint(tmp, "d3d12")
            d3_settings = tmp / "d3_settings.json"
            d3_settings.write_text(json.dumps({"render_scale": 0.5, "min_extent": 320}), encoding="utf-8")
            env3 = dict(os.environ)
            env3.pop("NR_GPU_ONLY", None)
            env3.pop("NR_LAYER_SPAWNED", None)
            proc3 = subprocess.Popen(
                [str(dexe), "--socket", ep_d3, "--settings", str(d3_settings), "--root", str(ROOT)],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env3,
            )
            d3_lines: list[str] = []
            import threading

            def _drain_d3():
                assert proc3.stdout is not None
                for line in proc3.stdout:
                    d3_lines.append(line)

            drainer = threading.Thread(target=_drain_d3, daemon=True)
            drainer.start()
            try:
                deadline = time.monotonic() + 30.0
                while time.monotonic() < deadline:
                    if proc3.poll() is not None:
                        raise RuntimeError(f"d3d12 daemon exited early ({proc3.returncode}): {''.join(d3_lines)}")
                    if any("listening on " + ep_d3 in line for line in d3_lines):
                        break
                    time.sleep(0.05)
                assert any("listening on " + ep_d3 in line for line in d3_lines), "".join(d3_lines)

                # Warm up shaders/graphs for 640x360 RGBA8 (fmt=37), matching test_gpu_d3d12.py
                w3, h3 = 640, 360
                warm_hdr = struct.pack("<4I", nr_daemon.MAGIC, w3, h3, 37)
                warm_pay = bytes(range(256)) * (w3 * h3 * 4 // 256)
                for _ in range(2):
                    wc = connect_endpoint(ep_d3, timeout=15.0, proc=proc3)
                    send_all(wc, warm_hdr + warm_pay)
                    got_w = recv_exact(wc, len(warm_pay))
                    tr_w = recv_exact(wc, 8)
                    wc.close()
                    assert len(got_w) == len(warm_pay) and len(tr_w) == 8

                for round_i, strengths in enumerate(({}, {"detail_strength": 0.6, "colour_strength": 1.4})):
                    if strengths:
                        d3_settings.write_text(
                            json.dumps({"render_scale": 0.5, "min_extent": 320, **strengths}),
                            encoding="utf-8",
                        )
                        time.sleep(0.6)
                    r = subprocess.run([str(d3d12_exe), ep_d3, "--network"],
                                       capture_output=True, text=True, timeout=60)
                    assert r.returncode == 0, f"d3d12 round {round_i} failed: {r.stdout}\n{r.stderr}\nLOG:\n{''.join(d3_lines)}"
                joined_c = [l for l in d3_lines if " joined c" in l]
                assert len(joined_c) == 12, f"expected 12 C GPU frames, got {len(joined_c)}: {''.join(d3_lines)}"
                for line in joined_c:
                    timing = re.search(r" in ([\d.]+)s .* ready_wait=([\d.]+)ms work=([\d.]+)ms", line)
                    assert timing, line
                    total, wait, work = map(float, timing.groups())
                    # The legacy total rounds to whole milliseconds.
                    assert work > 0 and abs(total * 1000 - wait - work) <= 0.502, line
                assert any("detail_strength=0.6, colour_strength=1.4" in l for l in d3_lines), "".join(d3_lines)
            finally:
                stop_proc(proc3)
                drainer.join(timeout=2.0)

        # 5. Vulkan layer spawns the native nr_daemon when asked (NR_DAEMON_NATIVE=1), without
        #    NR_PYTHON / NR_DAEMON
        layer_lib = ROOT / "work" / ("nr_layer.dll" if os.name == "nt" else "libnr_layer.so")
        if os.name == "nt" and layer_lib.is_file():
            import json
            ep_layer = make_endpoint(tmp, "layer")
            l_settings = tmp / "layer_settings.json"
            l_settings.write_text('{"profile": "natural"}', encoding="utf-8")
            l_log = tmp / "layer_daemon.log"
            manifest = tmp / "VkLayer_dlss_nr.json"
            manifest.write_text(json.dumps({
                "file_format_version": "1.0.0",
                "layer": {
                    "name": "VK_LAYER_dlssnr_intel",
                    "type": "GLOBAL",
                    "api_version": "1.0.0",
                    "implementation_version": "1",
                    "description": "DLSS-NR",
                    "library_path": str(layer_lib),
                    "functions": {"vkGetInstanceProcAddr": "nr_GetInstanceProcAddr"},
                    "enable_environment": {"ENABLE_NR_LAYER": "1"},
                    "disable_environment": {"DISABLE_NR_LAYER": "1"},
                },
            }), encoding="utf-8")
            env_l = {
                k: v for k, v in os.environ.items()
                if not k.upper().startswith(("NR_", "VK_")) and k.upper() not in ("ENABLE_NR_LAYER", "DISABLE_NR_LAYER")
            }
            env_l.update({
                "VK_LAYER_PATH": str(tmp),
                "VK_INSTANCE_LAYERS": "VK_LAYER_dlssnr_intel",
                "NR_LAYER_SPAWN": "1",
                "NR_DAEMON_NATIVE": "1",
                "NR_LAYER_SOCKET": ep_layer,
                "NR_SETTINGS": str(l_settings),
                "NR_ROOT": str(ROOT),
                "NR_LAYER_LOG": str(l_log),
            })
            vk_child = "\n".join([
                "import ctypes, pathlib, sys, time",
                "vk = ctypes.WinDLL('vulkan-1.dll')",
                "class CI(ctypes.Structure):",
                "    _fields_ = [",
                "        ('s', ctypes.c_int), ('p', ctypes.c_void_p), ('f', ctypes.c_uint32),",
                "        ('a', ctypes.c_void_p), ('lc', ctypes.c_uint32), ('ln', ctypes.c_void_p),",
                "        ('ec', ctypes.c_uint32), ('en', ctypes.c_void_p),",
                "    ]",
                "ci = CI(1, None, 0, None, 0, None, 0, None)",
                "inst = ctypes.c_void_p()",
                "rc = vk.vkCreateInstance(ctypes.byref(ci), None, ctypes.byref(inst))",
                "assert rc == 0, f'vkCreateInstance={rc}'",
                f"logp = pathlib.Path({str(l_log)!r})",
                "deadline = time.monotonic() + 30.0",
                "ok = False",
                "while time.monotonic() < deadline:",
                "    txt = logp.read_text(encoding='utf-8', errors='replace') if logp.is_file() else ''",
                "    if 'listening on' in txt:",
                "        ok = True",
                "        break",
                "    time.sleep(0.1)",
                "assert ok, logp.read_text(encoding='utf-8', errors='replace') if logp.is_file() else 'no log'",
            ])
            r_vk = subprocess.run([sys.executable, "-c", vk_child], env=env_l,
                                  capture_output=True, text=True, timeout=60)
            assert r_vk.returncode == 0, f"layer spawn failed: {r_vk.stdout}\n{r_vk.stderr}\nLOG:\n{l_log.read_text(errors='replace') if l_log.is_file() else ''}"
            # Wait briefly for spawned native daemon to observe vk_child exit and stop cleanly
            for _ in range(50):
                txt = l_log.read_text(encoding="utf-8", errors="replace") if l_log.is_file() else ""
                if "has exited; stopping" in txt:
                    break
                time.sleep(0.1)
            time.sleep(0.2)
            final_log = l_log.read_text(encoding="utf-8", errors="replace")
            assert "ends with the game that started it" in final_log, final_log
            assert "has exited; stopping" in final_log, final_log

    print("test_daemon_c.py: OK live daemon checks (owner, NR_GPU_ONLY, spawn-exit, GPU frame)")


def _frame_bytes(width: int, height: int, index: int) -> bytes:
    """A BGRA frame whose gradient drifts and whose bright square moves with `index`, so the
    history, its hold and its release all have something to do from frame to frame."""
    import numpy as np
    yy, xx = np.mgrid[:height, :width]
    frame = np.empty((height, width, 4), np.uint8)
    frame[..., 0] = (xx * 3 + index * 5) & 0xFF
    frame[..., 1] = (xx * 5 + yy + 40) & 0xFF
    frame[..., 2] = (yy * 2 + xx + 90 + index * 3) & 0xFF
    frame[..., 3] = 255
    top, left = 200 + 6 * index, 300 + 9 * index
    frame[top:top + 120, left:left + 160, :3] = (230, 210, 190)
    return frame.tobytes()


def _answers(endpoint: str, proc: subprocess.Popen, frames: list[bytes], width: int,
             height: int, vk_format: int, motion: dict | None = None) -> list[bytes]:
    """Each frame on a connection of its own, as the layer sends them; a frame `motion` names
    goes with two floats a pixel of motion after its colour."""
    answers = []
    for index, payload in enumerate(frames):
        conn = connect_endpoint(endpoint, timeout=120.0, proc=proc)
        try:
            moved = (motion or {}).get(index)
            magic = nr_daemon.MAGIC_MOTION if moved is not None else nr_daemon.MAGIC
            send_all(conn, struct.pack("<4I", magic, width, height, vk_format) + payload
                     + (moved or b""))
            answers.append(recv_exact(conn, len(payload)))
            trailer = recv_exact(conn, 8)
            assert len(trailer) == 8, f"missing trailer ({len(trailer)} bytes)"
        finally:
            conn.close()
    return answers


def check_device_probe_lines(dexe: pathlib.Path) -> None:
    """The C daemon's start-up check says what the Python daemon's says, line for line but for
    its own counts: the half rounding's three spellings, the matrix shape, and NOT CHECKED where
    a check is skipped. Before, it printed nothing when it passed, and checked other things."""
    import re

    def lines(command, extra=None):
        env = dict(os.environ, NR_ROOT=str(ROOT), **(extra or {}))
        got = subprocess.run(command, capture_output=True, text=True, env=env, timeout=300)
        said = [line for line in got.stdout.splitlines() if not line.startswith("ATTENTION")]
        return got.returncode, said

    def shape(line):
        return re.sub(r"\d+/\d+", "N/N", re.sub(r"exact on \d+ of \d+", "exact on N of N", line))

    c_code, c_said = lines([str(dexe), "--device-probe", str(ROOT / "work")])
    py_code, py_said = lines([sys.executable, str(ROOT / "src" / "daemon" / "nr_daemon.py"),
                              "--device-probe"])
    if py_code != 0:
        print(f"test_daemon_c.py: skipped the start-up check's lines (Python's probe: {py_said})")
        return
    assert c_code == 0, c_said
    assert [shape(line) for line in c_said] == [shape(line) for line in py_said], (c_said, py_said)
    assert any(line.startswith("half rounding: bit-twiddled ") for line in c_said), c_said
    assert any(line.startswith("matrix shape: float16 8x16x16 into float32 exact on ")
               for line in c_said), c_said
    for flag, word in (("NR_SKIP_HALF_CHECK", "half rounding"), ("NR_SKIP_SHAPE_CHECK", "matrix shape")):
        code, said = lines([str(dexe), "--device-probe", str(ROOT / "work")], {flag: "1"})
        assert code == 0 and f"{word}: NOT CHECKED ({flag}=1)" in said, said
    print("test_daemon_c.py: OK the start-up check's lines are the Python daemon's")


def check_same_bytes(dexe: pathlib.Path) -> None:
    """The C daemon's answers are the Python daemon's, byte for byte: the same frames, the same
    settings and preset, one session each. Since the noise, the gate table and the Gaussian come
    from nr_detmath.h in both, nothing in either is its own arithmetic."""
    probe = subprocess.run([str(dexe), "--device-probe", "--root", str(ROOT)],
                           capture_output=True, text=True)
    if probe.returncode != 0:
        print("test_daemon_c.py: skipped the two daemons' bytes (no device for the C daemon)")
        return
    preset = "B" if (ROOT / "work" / "mlxw" / "dlssnr-b-logical.safetensors").is_file() else "A"
    width, height, vk_format = 1280, 720, 44
    frames = [_frame_bytes(width, height, index) for index in range(8)]
    # The last two with motion, which both daemons' GPU image path leaves to the CPU path.
    import numpy as np
    field = np.zeros((height, width, 2), np.float32)
    field[..., 0], field[..., 1] = 9.0, 6.0
    motion = {6: field.tobytes(), 7: field.tobytes()}
    with tempfile.TemporaryDirectory(prefix="nr_daemon_same_") as tmp_s:
        tmp = pathlib.Path(tmp_s)
        settings = tmp / "nr_settings.json"
        settings.write_text('{"profile": "natural", "render_scale": 0.4}', encoding="utf-8")
        env = dict(os.environ)
        for name in ("NR_GPU_ONLY", "NR_LAYER_SPAWNED", "NR_PRESET"):
            env.pop(name, None)
        # On Windows `nr_daemon.py` defaults to the CPU host path unless `NR_GPU_IMAGE=1` is set
        # (which Windows releases set); set it here so both daemons run the GPU image path as on Linux.
        env["NR_GPU_IMAGE"] = "1"
        answers = {}
        for name, command in (
            ("C", [str(dexe)]),
            ("Python", [sys.executable, str(ROOT / "src" / "daemon" / "nr_daemon.py")]),
        ):
            endpoint = make_endpoint(tmp, f"same-{name.lower()}")
            log_path = tmp / f"same-{name.lower()}.log"
            with open(log_path, "w", encoding="utf-8") as log_file:
                proc = subprocess.Popen(
                    command + ["--socket", endpoint, "--settings", str(settings), "--root", str(ROOT),
                               "--preset", preset],
                    stdout=log_file, stderr=subprocess.STDOUT, text=True, env=env)
                try:
                    answers[name] = _answers(endpoint, proc, frames, width, height, vk_format, motion)
                finally:
                    log = stop_proc(proc, log_path)
            assert "rejected" not in log and "failed" not in log, f"{name} daemon:\n{log}"
        for index, (c_answer, py_answer) in enumerate(zip(answers["C"], answers["Python"])):
            assert c_answer != frames[index], f"frame {index} came back unchanged"
            if c_answer != py_answer:
                import numpy as np
                a = np.frombuffer(c_answer, np.uint8).astype(np.int16)
                b = np.frombuffer(py_answer, np.uint8).astype(np.int16)
                raise AssertionError(
                    f"frame {index}: the C daemon's answer is not the Python daemon's: "
                    f"{int((a != b).sum())} bytes differ, {float(np.abs(a - b).mean()):.4f} levels "
                    f"on average, {int(np.abs(a - b).max())} at most")
    print(f"test_daemon_c.py: OK the C and Python daemons answer {len(frames)} frames, two with "
          f"motion, with the same bytes (network {preset}, 1280x720 at render scale 0.4)")


def _ten_bit_frame(width: int, height: int, index: int) -> bytes:
    """An A2B10G10R10 frame, red in the low ten bits: gradients that drift with `index`, the two
    alpha bits at random, and 40 rows of letterbox above (red up to 8, dark: 8/1023 <= 2/255) and
    below (3, 5 and 8)."""
    import numpy as np
    rng = np.random.default_rng(100 + index)
    yy, xx = np.mgrid[:height, :width]
    red = (xx * 1.5 + index * 7) % 1024
    green = (yy * 2.5 + xx) % 1024
    blue = (xx + yy * 3 + index * 11) % 1024
    pixels = (red.astype(np.uint32) | (green.astype(np.uint32) << 10) | (blue.astype(np.uint32) << 20)
              | (rng.integers(0, 4, (height, width)).astype(np.uint32) << 30))
    pixels[:40] = rng.integers(0, 9, (40, width)).astype(np.uint32)
    pixels[-40:] = 3 | (5 << 10) | (8 << 20)
    return pixels.astype(np.uint32).tobytes()


def _interface_mask(width: int, height: int, index: int, cover: bool = False) -> bytes:
    """The layer's interface mask, a byte a pixel: two bars that hold (one marked 200), with a
    hole, over a speckle of 30 % that a 7x7 majority does not hold; `cover`, nearly the whole
    frame, which the daemons drop as the scene standing still."""
    import numpy as np
    rng = np.random.default_rng(7 + index)
    mask = np.zeros((height, width), np.uint8)
    mask[300:350, 20:260] = 255
    mask[10:40, 500:620] = 200
    mask[rng.random((height, width)) < 0.3] = 255
    mask[302:304, 40:60] = 0
    if cover:
        mask[:, :] = 255
        mask[::5, ::7] = 0
    return mask.tobytes()


def check_masks_and_ten_bits(dexe: pathlib.Path) -> None:
    """A frame with the layer's interface mask and an A2B10G10R10 frame on the GPU image path,
    byte for byte the Python daemon's CPU image path: the Python daemon's GPU path and the C
    daemon, which turned masked frames down and passed ten-bit ones through until 2026-12-12.
    Ten-bit frames with a letterbox, masked BGRA frames, a mask that covers the frame (dropped),
    masked ten-bit frames; three settings, the strengths moved in one. The CPU path runs without
    OpenCV, as a release's Python has it: its blur is NumPy's, which the GPU path's is."""
    import re
    import numpy as np
    probe = subprocess.run([str(dexe), "--device-probe", "--root", str(ROOT)],
                           capture_output=True, text=True)
    if probe.returncode != 0:
        print("test_daemon_c.py: skipped masks and ten-bit frames (no device for the C daemon)")
        return
    # The CPU path is the reference where the GPU image path is held to its bytes (Mesa with its
    # division through double, Intel's Windows driver); elsewhere the GPU path and the C daemon
    # are held to each other alone. Asked in a process of its own, which opens the device.
    query = ("import sys; sys.path[:0] = sys.argv[1:]; import xmxres; "
             "print('exact', int(xmxres.image_path_exact()))")
    asked = subprocess.run([sys.executable, "-c", query, str(ROOT / "src" / "engine"), str(ROOT / "src" / "ref")],
                           capture_output=True, text=True)
    exact = asked.returncode == 0 and "exact 1" in asked.stdout
    preset = "B" if (ROOT / "work" / "mlxw" / "dlssnr-b-logical.safetensors").is_file() else "A"
    width, height = 640, 360
    sequence = [(nr_daemon.MAGIC, 64, _ten_bit_frame(width, height, i), b"") for i in range(4)]
    sequence += [(nr_daemon.MAGIC_MASKED, 44, _frame_bytes(width, height, i),
                  _interface_mask(width, height, i)) for i in range(3)]
    sequence += [(nr_daemon.MAGIC_MASKED, 44, _frame_bytes(width, height, 3),
                  _interface_mask(width, height, 3, cover=True))]
    sequence += [(nr_daemon.MAGIC_MASKED, 64, _ten_bit_frame(width, height, 10 + i),
                  _interface_mask(width, height, 10 + i)) for i in range(2)]
    without_opencv = ("import runpy, sys; sys.modules['cv2'] = None; sys.argv = sys.argv[1:]; "
                      "runpy.run_path(sys.argv[0], run_name='__main__')")
    daemons = (
        ("CPU", [sys.executable, "-c", without_opencv, str(ROOT / "src" / "daemon" / "nr_daemon.py")],
         {"NR_GPU_IMAGE": "0"}),
        ("GPU", [sys.executable, str(ROOT / "src" / "daemon" / "nr_daemon.py")], {"NR_GPU_IMAGE": "1"}),
        ("C", [str(dexe)], {}),
    )
    if not exact:
        daemons = daemons[1:]
    reference_name = daemons[0][0]
    left_alone = re.compile(r"  interface (\d+)% left alone|  letterbox (\d+)px of rows and (\d+)px of "
                            r"columns skipped")
    for settings_text in ('{"profile": "natural", "render_scale": 0.5}',
                          '{"profile": "natural", "render_scale": 0.5, "detail_strength": 0.6, '
                          '"colour_strength": 1.4, "intensity": 1.3}',
                          '{"profile": "cinematic", "render_scale": 1.0, "temporal": 0.0, "intensity": 0.7}'):
        answers, logs = {}, {}
        with tempfile.TemporaryDirectory(prefix="nr_daemon_masks_") as tmp_s:
            tmp = pathlib.Path(tmp_s)
            settings = tmp / "nr_settings.json"
            settings.write_text(settings_text, encoding="utf-8")
            for name, command, extra in daemons:
                env = dict(os.environ, **extra)
                for drop in ("NR_GPU_ONLY", "NR_LAYER_SPAWNED", "NR_PRESET"):
                    env.pop(drop, None)
                endpoint = make_endpoint(tmp, f"masks-{name.lower()}")
                log_path = tmp / f"masks-{name.lower()}.log"
                with open(log_path, "w", encoding="utf-8") as log_file:
                    proc = subprocess.Popen(
                        command + ["--socket", endpoint, "--settings", str(settings), "--root", str(ROOT),
                                   "--preset", preset],
                        stdout=log_file, stderr=subprocess.STDOUT, text=True, env=env)
                    got = []
                    try:
                        # and the first frame again, not compared: each daemon prints a frame's line
                        # after its answer, so by this one's answer every line before it is out
                        for magic, vk_format, payload, extra_bytes in sequence + sequence[:1]:
                            conn = connect_endpoint(endpoint, timeout=120.0, proc=proc)
                            try:
                                send_all(conn, struct.pack("<4I", magic, width, height, vk_format)
                                         + payload + extra_bytes)
                                got.append(recv_exact(conn, len(payload)))
                                assert len(recv_exact(conn, 8)) == 8, f"{name}: missing trailer"
                            finally:
                                conn.close()
                    finally:
                        logs[name] = stop_proc(proc, log_path)
                answers[name] = got[:len(sequence)]
                log = logs[name]
                assert "rejected" not in log and "failed" not in log, f"{name} daemon:\n{log}"
                frame_lines = [line for line in log.splitlines()
                               if re.match(r"\d+x\d+ \S+ in [0-9.]+s", line)]
                assert len(frame_lines) >= len(sequence), f"{name} daemon:\n{log}"
                frame_lines = frame_lines[:len(sequence)]
                on_gpu = sum("transport=gpu-image-host" in line for line in frame_lines)
                assert on_gpu == (0 if name == "CPU" else len(sequence)), f"{name} daemon:\n{log}"
                assert "GPU image fallback" not in log, f"{name} daemon:\n{log}"
                assert log.count("mask dropped") == 1, f"{name} daemon:\n{log}"
                logs[name] = [left_alone.findall(line) for line in frame_lines]
        assert all(logs[name] == logs[reference_name] for name in logs), logs
        # each frame's interface share and letterbox, as (share, "", "") and ("", rows, columns)
        said = [[(bool(share), bool(rows)) for share, rows, _ in notes] for notes in logs[reference_name]]
        assert said == [[(False, True)]] * 4 + [[(True, False)]] * 3 + [[]] \
            + [[(True, False), (False, True)]] * 2, logs
        for index, (magic, vk_format, payload, _) in enumerate(sequence):
            reference = answers[reference_name][index]
            assert reference != payload, f"frame {index} came back unchanged"
            for name in answers:
                if name == reference_name:
                    continue
                if answers[name][index] != reference:
                    a = np.frombuffer(answers[name][index], np.uint8).astype(np.int16)
                    b = np.frombuffer(reference, np.uint8).astype(np.int16)
                    raise AssertionError(
                        f"{settings_text}: frame {index} (format {vk_format}, "
                        f"{'masked' if magic == nr_daemon.MAGIC_MASKED else 'unmasked'}): the "
                        f"{name} answer is not the {reference_name} path's: {int((a != b).sum())} bytes differ, "
                        f"{int(np.abs(a - b).max())} at most")
            words = np.frombuffer(reference, np.uint32).reshape(height, width)
            given = np.frombuffer(payload, np.uint32).reshape(height, width)
            if vk_format == 64:
                # the letterbox comes back as it went
                assert (words[:40] == given[:40]).all() and (words[-40:] == given[-40:]).all()
            if magic == nr_daemon.MAGIC_MASKED and index != 7:
                # the bars the mask holds, where each pixel's whole window is marked, come back as
                # the game drew them (the one marked 200 lies in a ten-bit frame's letterbox), the
                # scene under the speckle does not
                assert (words[303:347, 100:250] == given[303:347, 100:250]).all(), f"frame {index}"
                assert (words[13:37, 503:617] == given[13:37, 503:617]).all(), f"frame {index}"
                assert (words[100:200, 100:300] != given[100:200, 100:300]).any(), f"frame {index}"
    held_to = ("the Python daemon's and the C daemon's the CPU path's bytes" if exact else
               "the C daemon's the Python daemon's bytes (this device's GPU image path is not held "
               "to the CPU path's: xmxres.image_path_exact)")
    print(f"test_daemon_c.py: OK masked and ten-bit frames on the GPU image path: {held_to} "
          f"({len(sequence)} frames, three settings, network {preset})")


def main() -> int:
    texe = test_exe()
    dexe = daemon_exe()
    assert texe.is_file(), f"missing {texe}; build test_daemon_c first"
    assert dexe.is_file(), f"missing {dexe}; build nr_daemon first"
    check_host_parity(texe, dexe)
    check_frame_lines(texe)
    check_live_defaults(texe)
    if "--host-only" not in sys.argv:
        check_live_daemon(dexe)
        if (ROOT / "work" / "mlxw" / "dlssnr-logical.safetensors").is_file():
            probe = subprocess.run([str(dexe), "--device-probe", "--root", str(ROOT)],
                                   capture_output=True, text=True)
            if probe.returncode == 0:
                check_device_probe_lines(dexe)
            check_same_bytes(dexe)
            check_masks_and_ten_bits(dexe)
    return 0


if __name__ == "__main__":
    sys.exit(main())
