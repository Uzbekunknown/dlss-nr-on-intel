#!/usr/bin/env python3
"""Host parity and live native daemon checks for `nr_daemon` (C binary vs Python contracts)."""
from __future__ import annotations

import os
import pathlib
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [
    str(ROOT / "src" / "layer"),
    str(ROOT / "src" / "gpu"),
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


def stop_proc(proc: subprocess.Popen) -> str:
    if proc.poll() is None:
        proc.terminate()
        try:
            out, _ = proc.communicate(timeout=5)
            return out
        except subprocess.TimeoutExpired:
            proc.kill()
            out, _ = proc.communicate(timeout=5)
            return out
    out, _ = proc.communicate(timeout=5)
    return out


def check_host_parity(texe: pathlib.Path, dexe: pathlib.Path) -> None:
    subprocess.run([str(texe)], check=True)
    samples = [
        r"\\.\PIPE\DLSS-NR_Test/",
        r"\\.\pipe\dlss-nr",
        "/tmp/./dlss-nr-test.sock",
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
                assert any("detail_strength=0.6, colour_strength=1.4" in l for l in d3_lines), "".join(d3_lines)
            finally:
                stop_proc(proc3)
                drainer.join(timeout=2.0)

        # 5. Vulkan layer auto-spawns native nr_daemon without NR_PYTHON / NR_DAEMON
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


def main() -> int:
    texe = test_exe()
    dexe = daemon_exe()
    assert texe.is_file(), f"missing {texe}; build test_daemon_c first"
    assert dexe.is_file(), f"missing {dexe}; build nr_daemon first"
    check_host_parity(texe, dexe)
    if "--host-only" not in sys.argv:
        check_live_daemon(dexe)
    return 0


if __name__ == "__main__":
    sys.exit(main())
