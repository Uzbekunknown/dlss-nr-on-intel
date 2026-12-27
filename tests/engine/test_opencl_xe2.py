#!/usr/bin/env python3
"""OpenCL Xe2 backend verification on Windows and Linux.

Exercises the opt-in Intel Xe2 OpenCL 3.0 backend (`nr_opencl_xe2.{h,c}` +
`opencl/xe2_kernels.cl`) integrated into `libxmx`:
  - skips cleanly (exit 77) when the OpenCL runtime or required Intel extensions are absent;
  - checks kernel creation and a complete inference in both exact and fast modes;
  - checks that fast mode draws the exact mode's picture, with the vector-engine kernels
    and with the older ones that stand in where a driver refuses inline vISA;
  - verifies exact bit-for-bit head parity (`max_err == 0.0`) between default Vulkan
    and `XMX_OPENCL=1` on Preset B via `work/test_net_c`, including the 1080p
    fields at render scales 0.4 and 0.55;
  - on Linux, verifies end-to-end zero-copy Vulkan DMA-BUF <-> OpenCL execution inside live
    `work/nr_daemon` + `work/libnr_layer.so` under `NR_LAYER_GPU_ASYNC=1` +
    `XMX_OPENCL=1` + `XMX_QUEUE_FAMILY=compute` with Khronos Validation + Sync
    Validation enabled when installed.
"""
from __future__ import annotations

import ctypes
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time

import numpy as np

ROOT = pathlib.Path(__file__).resolve().parents[2]
EXE = ".exe" if sys.platform == "win32" else ""
TEST_NET_C = ROOT / "work" / f"test_net_c{EXE}"
DAEMON = ROOT / "work" / f"nr_daemon{EXE}"
PRESENT = ROOT / "work" / f"test_present{EXE}"
LAYER = ROOT / "work" / "layer-check"
WEIGHTS_B = ROOT / "work" / "mlxw" / "dlssnr-b-logical.safetensors"

VALIDATION_DIRS = ("/usr/share/vulkan/explicit_layer.d",
                   "/usr/local/share/vulkan/explicit_layer.d")
VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation"
SUMMARY_RE = re.compile(
    r"\[nr_layer\] gpu-async summary: (\d+)x(\d+) flow=(\d+) cadence=(\d+) "
    r"interval=(\d+)ms presents=(\d+) applied=(\d+) launches=(\d+) harvests=(\d+) "
    r"avg_submit=([0-9.]+) ms avg_net=([0-9.]+) ms"
)

SKIP = 77
FAILURES = []


def check(name, ok, detail=""):
    print(f"  [{'ok  ' if ok else 'FAIL'}] {name}{'  ' + detail if detail else ''}", flush=True)
    if not ok:
        FAILURES.append(name)


def has_xe2_opencl():
    if sys.platform == "linux":
        try:
            lib = ctypes.CDLL("libOpenCL.so.1")
        except OSError:
            return False, "libOpenCL.so.1 not installed"
    elif sys.platform == "win32":
        try:
            lib = ctypes.WinDLL("OpenCL.dll")
        except OSError:
            return False, "OpenCL.dll not installed"
    else:
        return False, f"unsupported platform {sys.platform}"
    lib.clGetPlatformIDs.argtypes = [ctypes.c_uint, ctypes.c_void_p, ctypes.c_void_p]
    lib.clGetDeviceIDs.argtypes = [ctypes.c_void_p, ctypes.c_ulonglong, ctypes.c_uint,
                                   ctypes.c_void_p, ctypes.c_void_p]
    lib.clGetDeviceInfo.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_size_t,
                                    ctypes.c_void_p, ctypes.c_void_p]
    plats = (ctypes.c_void_p * 16)()
    np_ = ctypes.c_uint(0)
    if lib.clGetPlatformIDs(16, plats, ctypes.byref(np_)) != 0 or np_.value == 0:
        return False, "no OpenCL platforms"
    for i in range(np_.value):
        devs = (ctypes.c_void_p * 16)()
        nd = ctypes.c_uint(0)
        if lib.clGetDeviceIDs(plats[i], 4, 16, devs, ctypes.byref(nd)) != 0:
            continue
        for j in range(nd.value):
            sz = ctypes.c_size_t(0)
            if lib.clGetDeviceInfo(devs[j], 0x1030, 0, None, ctypes.byref(sz)) != 0 or sz.value == 0:
                continue
            buf = ctypes.create_string_buffer(sz.value)
            lib.clGetDeviceInfo(devs[j], 0x1030, sz, buf, None)
            exts = buf.value.decode("utf-8", "replace")
            if ("cl_intel_subgroup_2d_block_io" in exts and
                    "cl_intel_subgroup_matrix_multiply_accumulate" in exts):
                return True, ""
    return False, "no OpenCL GPU with Xe2 2D-Block-IO + DPAS"


def smooth_picture(height, width):
    """Soft colour blobs, a 6 x 12 random grid stretched over the field."""
    grid = np.random.default_rng(1).random((6, 12, 3)).astype(np.float32)
    y, x = np.linspace(0, 4.999, height), np.linspace(0, 10.999, width)
    j, i = y.astype(int), x.astype(int)
    v, u = (y - j)[:, None, None], (x - i)[None, :, None]
    top = grid[j][:, i] * (1 - u) + grid[j][:, i + 1] * u
    low = grid[j + 1][:, i] * (1 - u) + grid[j + 1][:, i + 1] * u
    return (top * (1 - v) + low * v).astype(np.float32)


def run_net_c(height, width, seed, opencl: str | None, no_extmem=False, *, compact=True, fused=True,
              color=None, xve=True):
    sys.path.insert(0, str(ROOT / "src" / "ref"))
    import nr_frame  # noqa: E402
    if color is None:
        color = np.random.default_rng(seed).random((height, width, 3), dtype=np.float32)
    features = nr_frame.make_features(color, **nr_frame.PROFILES["standard"]).astype(np.float16)
    with tempfile.TemporaryDirectory() as td:
        in_path = pathlib.Path(td) / "in.bin"
        out_path = pathlib.Path(td) / "head.f32"
        features.tofile(in_path)
        env = dict(os.environ)
        env["NR_COMPACT_HEAD"] = "1" if compact else "0"
        env["XMX_CL_NO_MEGA"] = "0" if fused else "1"
        env["XMX_CL_FAST_XVE"] = "1" if xve else "0"
        if opencl:
            env["XMX_OPENCL"] = opencl
        else:
            env.pop("XMX_OPENCL", None)
        if no_extmem:
            env["XMX_OPENCL_NO_EXTMEM"] = "1"
        else:
            env.pop("XMX_OPENCL_NO_EXTMEM", None)
        proc = subprocess.run(
            [str(TEST_NET_C), "--run-head", str(ROOT / "work"), str(WEIGHTS_B),
             str(height), str(width), str(in_path), str(out_path)],
            cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=120,
        )
        if proc.returncode != 0:
            raise RuntimeError(f"test_net_c failed ({proc.returncode}): {proc.stderr}")
        arr = np.fromfile(out_path, dtype=np.float32)
        return arr, proc.stderr


def validation_dir():
    for d in VALIDATION_DIRS:
        if pathlib.Path(d, "VkLayer_khronos_validation.json").exists():
            return d
    return None


def validation_issues(text):
    seen = {}
    for line in (text or "").splitlines():
        m = re.search(r"Validation (?:Error|Warning): \[ ([A-Za-z0-9_-]+) \]", line)
        if m:
            seen[m.group(1)] = seen.get(m.group(1), 0) + 1
    return seen


def main():
    ok, reason = has_xe2_opencl()
    if not ok:
        print(f"test_opencl_xe2: skip ({reason})")
        return SKIP
    reqs = (TEST_NET_C, DAEMON, PRESENT, WEIGHTS_B) if sys.platform == "linux" else (TEST_NET_C, WEIGHTS_B)
    for req in reqs:
        if not req.is_file():
            print(f"test_opencl_xe2: skip (missing {req.name})")
            return SKIP

    print("test_opencl_xe2: OpenCL Xe2 backend bit-exactness & live daemon checks")
    vk_ref = {}
    # 768x448 exercises the 96-row split-K dispatch. 1088x640 reaches
    # 256 rows, where the long projection switches to 32x32 tiles.
    for h, w in ((320, 320), (288, 512), (448, 768), (640, 1088)):
        vk_arr, _ = run_net_c(h, w, 101, opencl=None)
        vk_ref[(h, w)] = vk_arr
        cl_arr, cl_err = run_net_c(h, w, 101, opencl="1")
        active = "OpenCL Xe2 backend active" in cl_err
        check(f"Preset B {w}x{h} activates OpenCL Xe2", active)
        diff = np.abs(vk_arr - cl_arr)
        max_err = float(diff.max()) if diff.size else -1.0
        exact = 100.0 * float(np.mean(diff == 0)) if diff.size else 0.0
        check(f"Preset B {w}x{h} bit-exact vs Vulkan",
              vk_arr.shape == cl_arr.shape and max_err == 0.0,
              f"max_err={max_err:.6f} exact={exact:.3f}%")

    # The shifted last window clips four pixels at either side of the field.
    # Check both widths of the block store and the separate window kernels
    # used when fusion is unavailable, including every border pixel.
    ref = vk_ref[(288, 512)].reshape(288, 512, 4)
    for fused in (True, False):
        full, log = run_net_c(288, 512, 101, opencl="1", compact=False, fused=fused)
        full = full.reshape(288, 512, 16)
        name = "fused" if fused else "unfused"
        check(f"Preset B {name} C32 head matches compact Vulkan and zero-fills columns 4..15",
              "OpenCL Xe2 backend active" in log and
              np.array_equal(full[..., :4].view(np.uint32), ref.view(np.uint32)) and
              not np.any(full[..., 4:]))

    # Fast mode builds a separate pair of programs. Each must supply all kernels
    # selected for its register mode, even when an individual frame uses only some.
    fast, log = run_net_c(320, 320, 101, opencl="fast")
    check("Preset B fast mode loads both OpenCL programs",
          "OpenCL Xe2 backend active" in log and "fast/no-e4m3" in log)
    check("Preset B fast mode returns a complete finite head",
          fast.shape == vk_ref[(320, 320)].shape and np.isfinite(fast).all() and np.any(fast))

    # The rounding to E4M3 between the layers decides which picture the network draws. Fast mode
    # left it out until 2026-12-27, and on this field its red, green and blue then followed the
    # exact ones at 0.50, 0.72 and -0.18, as on many game frames; noise and hard edges hid it.
    # The C engine also hands the kernels' buffers around, so this goes through test_net_c.
    for h, w in ((448, 768), (640, 1088)):
        soft = smooth_picture(h, w)
        want, _ = run_net_c(h, w, 0, opencl="1", color=soft)
        for xve in (True, False):
            got, log = run_net_c(h, w, 0, opencl="fast", color=soft, xve=xve)
            follows = [float(np.corrcoef(want[c::4], got[c::4])[0, 1]) for c in range(3)]
            kernels = "vector-engine" if xve and "xve=on" in log else "older"
            check(f"Preset B {w}x{h} fast mode draws the exact picture ({kernels} kernels)",
                  min(follows) > 0.95, "correlation " + " ".join(f"{f:.3f}" for f in follows))

    # Verify Tier 2 shadow-sync fallback (used on drivers without external memory import)
    sh_arr, sh_err = run_net_c(288, 512, 101, opencl="1", no_extmem=True)
    check("Preset B 512x288 activates OpenCL Xe2 (host-shadow fallback)",
          "OpenCL Xe2 backend active" in sh_err and "interop=host-shadow" in sh_err)
    sh_diff = np.abs(vk_ref[(288, 512)] - sh_arr)
    sh_max = float(sh_diff.max()) if sh_diff.size else -1.0
    sh_exact = 100.0 * float(np.mean(sh_diff == 0)) if sh_diff.size else 0.0
    check("Preset B 512x288 bit-exact vs Vulkan (host-shadow fallback)",
          vk_ref[(288, 512)].shape == sh_arr.shape and sh_max == 0.0,
          f"max_err={sh_max:.6f} exact={sh_exact:.3f}%")

    if sys.platform != "linux":
        if FAILURES:
            print(f"\n{len(FAILURES)} FAILED: " + ", ".join(FAILURES))
            return 1
        print("\nall OpenCL Xe2 checks passed")
        return 0

    # Live daemon + layer check with XMX_OPENCL=1 + NR_LAYER_GPU_ASYNC=1 + XMX_QUEUE_FAMILY=compute
    with tempfile.TemporaryDirectory() as td:
        sock = str(pathlib.Path(td) / "nr.sock")
        settings = str(pathlib.Path(td) / "nr_settings.json")
        denv = dict(os.environ, XMX_OPENCL="1", XMX_QUEUE_FAMILY="compute")
        d = subprocess.Popen(
            [str(DAEMON), "--socket", sock, "--settings", settings, "--root", str(ROOT),
             "--preset", "B", "--render-scale", "0.4", "--temporal", "0", "--quiet"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=denv,
        )
        try:
            deadline = time.monotonic() + 30.0
            while time.monotonic() < deadline and not os.path.exists(sock):
                if d.poll() is not None:
                    raise RuntimeError(f"nr_daemon exited early: {d.stderr.read()}")
                time.sleep(0.05)
            check("nr_daemon started with XMX_OPENCL=1", os.path.exists(sock))

            env = dict(os.environ,
                       VK_LAYER_PATH=str(LAYER),
                       ENABLE_NR_LAYER="1",
                       NR_LAYER_SOCKET=sock,
                       NR_LAYER_LIVE="1",
                       NR_GPU_TRANSPORT="1",
                       NR_LAYER_GPU_ASYNC="1",
                       NR_TEST_PRESENT_EXTENT="1280x720",
                       NR_TEST_STALL="8000",
                       NR_TEST_PRESENT_QUEUE="same")
            # The daemon builds its pipelines on its first frame. With an empty Mesa shader
            # cache (after a driver update, or MESA_SHADER_CACHE_DISABLE=true) that outlasts
            # the async run below, which then launches once and harvests nothing. A short sync
            # run first, as test_gpu_async.py's, waits for each answer and so takes that frame.
            warm = subprocess.run([str(PRESENT), "3"],
                                  env=dict(env, NR_LAYER_GPU_ASYNC="0", NR_TEST_STALL="10"),
                                  capture_output=True, text=True, timeout=120)
            check("sync warm-up presents cleanly before async", warm.returncode == 0,
                  f"rc={warm.returncode}")
            vdir = validation_dir()
            if vdir:
                env["VK_LAYER_PATH"] = os.pathsep.join([env["VK_LAYER_PATH"], vdir])
                env["VK_LOADER_LAYERS_ENABLE"] = VALIDATION_LAYER
                env["VK_LAYER_VALIDATE_SYNC"] = "1"
                env["NR_TEST_TRANSFER_USAGE"] = "1"

            proc = subprocess.run([str(PRESENT), "20"], env=env,
                                  capture_output=True, text=True, timeout=60)
            m = SUMMARY_RE.search(proc.stderr or "")
            check("live async+OpenCL present exits cleanly", proc.returncode == 0 and m is not None,
                  f"rc={proc.returncode}")
            if m:
                applied, launches, harvests = int(m.group(7)), int(m.group(8)), int(m.group(9))
                avg_sub, avg_net = float(m.group(10)), float(m.group(11))
                check("live async+OpenCL launches, harvests, and applies",
                      launches >= 2 and harvests >= 1 and applied >= 1 and avg_sub < 5.0,
                      f"applied={applied} launches={launches} harvests={harvests} "
                      f"avg_submit={avg_sub:.2f}ms avg_net={avg_net:.2f}ms")
            if vdir:
                issues = validation_issues(proc.stderr)
                check("Khronos validation + sync validation (async+OpenCL): 0 issues",
                      not issues, str(issues) if issues else "clean")
        finally:
            d.terminate()
            try:
                d.wait(timeout=5)
            except subprocess.TimeoutExpired:
                d.kill()

    if FAILURES:
        print(f"\n{len(FAILURES)} FAILED: " + ", ".join(FAILURES))
        return 1
    print("\nall OpenCL Xe2 checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
