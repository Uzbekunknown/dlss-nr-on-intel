#!/usr/bin/env python3
"""Parity checks for nr_net_c (runtime init, probes, geometry, and full-frame graph) vs Python."""
from __future__ import annotations

import os
import pathlib
import subprocess
import sys
import tempfile

import numpy as np

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "src" / "engine"))
sys.path.insert(0, str(ROOT / "src" / "ref"))

import nr_frame  # noqa: E402
import nr_frame_resident  # noqa: E402
import nr_model  # noqa: E402
import xmxres  # noqa: E402


def exe_path():
    return ROOT / "work" / ("test_net_c.exe" if os.name == "nt" else "test_net_c")


def run_case(exe, rt, frame_py, weights, height, width, color_seed, extra_env=None, label=""):
    rng = np.random.default_rng(color_seed)
    color = rng.random((height, width, 3), dtype=np.float32)
    features32 = nr_frame.make_features(color, **nr_frame.PROFILES["standard"])
    input_fp16 = (extra_env or {}).get("NR_INPUT_FP16", "1") != "0"
    compact_head = (extra_env or {}).get("NR_COMPACT_HEAD", "1") != "0"
    frame_mode = (extra_env or {}).get("NR_FRAME_MODE", "replay")

    rt.input_fp16 = input_fp16
    rt.compact_head = compact_head
    features_in = features32.astype(np.float16) if input_fp16 else features32
    py_passes = []
    want = frame_py.run(features_in, execution=frame_mode, submits=py_passes)

    env = os.environ.copy()
    if extra_env:
        env.update(extra_env)

    with tempfile.TemporaryDirectory() as tmp:
        in_bin = pathlib.Path(tmp) / "in.bin"
        out_bin = pathlib.Path(tmp) / "out.bin"
        features_in.tofile(in_bin)
        res = subprocess.run(
            [str(exe), "--run-head", str(ROOT / "work"), str(weights),
             str(height), str(width), str(in_bin), str(out_bin)],
            env=env, capture_output=True, text=True,
        )
        if res.returncode != 0:
            raise AssertionError(
                f"{label}: test_net_c exited {res.returncode}\n"
                f"stdout: {res.stdout}\nstderr: {res.stderr}"
            )
        cols = 4 if compact_head else 16
        got = np.fromfile(out_bin, dtype=np.float32).reshape(height, width, cols)
        if not compact_head:
            if not np.all(got[..., 4:] == 0.0):
                raise AssertionError(f"{label}: expected zero padding in columns 4..15 of 16-col head")
            got = np.ascontiguousarray(got[..., :4])
        info = res.stdout.strip()
        meta = dict(kv.split("=") for kv in info.split() if "=" in kv)
        c_passes = int(meta["passes"])
        if c_passes != py_passes[0]:
            raise AssertionError(f"{label}: pass count differs C={c_passes} vs Python={py_passes[0]} ({info})")
        if not np.array_equal(got.view(np.uint32), want.view(np.uint32)):
            diff = np.flatnonzero(got.view(np.uint32).reshape(-1) != want.view(np.uint32).reshape(-1))
            raise AssertionError(
                f"{label}: {diff.size} of {got.size} elements differ; first at {diff[0]}: "
                f"C={got.reshape(-1)[diff[0]]} vs Py={want.reshape(-1)[diff[0]]}"
            )
        print(f"test_net_c.py: OK {label} ({info})")


def main():
    exe = exe_path()
    if not exe.is_file():
        raise SystemExit(f"missing compiled binary {exe}")

    # Pure host unit tests first (including geometry table cross-check against nr_frame)
    subprocess.run([str(exe)], check=True)
    for w, h, m, ew, eh in (
        (320, 320, 320, 320, 320),
        (1024, 576, 320, 1024, 576),
        (1280, 720, 320, 1344, 768),
        (1920, 1080, 320, 1920, 1152),
        (640, 480, 320, 640, 512),
        (100, 100, 128, 128, 128),
    ):
        ng = nr_frame.network_geometry(w, h, m)
        assert (ng.network_width, ng.network_height) == (ew, eh)

    presets = [
        ("presetB", ROOT / "work" / "mlxw" / "dlssnr-b-logical.safetensors"),
        ("presetA", ROOT / "work" / "mlxw" / "dlssnr-logical.safetensors"),
    ]
    available = [(name, path) for name, path in presets if path.is_file()]
    if not available:
        print("test_net_c.py: skipped GPU graph parity (no logical safetensors in work/mlxw)")
        return 0

    subprocess.run([str(exe), "--test-probe", str(ROOT / "work")], check=True)

    rt = xmxres.Runtime()
    for name, st_path in available:
        weights, _ = nr_model.load_logical(st_path)
        for height, width in ((320, 320), (576, 1024)):
            frame_py = nr_frame_resident.ResidentFrame(rt, weights, height, width)
            try:
                run_case(exe, rt, frame_py, st_path, height, width, 101,
                         label=f"{name} {height}x{width} default")
                if name == "presetB" and (height, width) == (320, 320):
                    for tag, env in (
                        ("input_f32", {"NR_INPUT_FP16": "0"}),
                        ("full16_head", {"NR_COMPACT_HEAD": "0"}),
                        ("single_mode", {"NR_FRAME_MODE": "single"}),
                        ("staging", {"XMX_STAGING": "1"}),
                    ):
                        run_case(exe, rt, frame_py, st_path, height, width, 202,
                                 extra_env=env, label=f"{name} {height}x{width} {tag}")
            finally:
                rt.input_fp16 = True
                rt.compact_head = True
                frame_py.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
