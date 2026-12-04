#!/usr/bin/env python3
"""Parity checks for nr_image_c (math tables, prep, compose, follower, stats, full pipeline)."""
from __future__ import annotations

import os
import pathlib
import subprocess
import sys
import tempfile
from types import SimpleNamespace
from unittest.mock import patch

import numpy as np

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "src" / "gpu"))
sys.path.insert(0, str(ROOT / "src" / "ref"))
sys.path.insert(0, str(ROOT / "src" / "layer"))

import gpu_image_compose as GC  # noqa: E402
import gpu_image_preprocess as GP  # noqa: E402
import nr_daemon  # noqa: E402
import nr_frame  # noqa: E402
import nr_image  # noqa: E402
import xmxres  # noqa: E402


def exe_path() -> pathlib.Path:
    return ROOT / "work" / ("test_image_c.exe" if os.name == "nt" else "test_image_c")


def check_host_tables(exe: pathlib.Path) -> None:
    subprocess.run([str(exe)], check=True)
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([str(exe), "--dump-host-tables", tmp], check=True)
        gt_got = np.fromfile(pathlib.Path(tmp) / "gate_table.bin", dtype=np.float32)
        gt_exp = nr_frame.gate_table(nr_frame.BLEND_SCALE)
        nan_mask = np.isnan(gt_exp)
        assert np.all(np.isnan(gt_got) == nan_mask)
        fin = ~nan_mask
        ulps = np.abs(gt_got[fin].view(np.int32) - gt_exp[fin].view(np.int32))
        assert int(ulps.max()) <= 4, f"gate_table ULP diff too large: {ulps.max()}"

        k_got = np.fromfile(pathlib.Path(tmp) / "kernel4.bin", dtype=np.float32)
        k_exp = np.asarray(nr_frame.composition_mod.gaussian_kernel(4.0), dtype=np.float32)
        assert k_got.shape == k_exp.shape
        assert float(np.max(np.abs(k_got - k_exp))) <= 2e-7

        n_got = np.fromfile(pathlib.Path(tmp) / "noise_128_128_19.bin", dtype=np.uint16).reshape(128, 128, 3)
        n_exp = nr_frame.deterministic_noise(128, 128, 19).astype(np.float16).view(np.uint16)
        n_ulps = np.abs(n_got.astype(np.int32) - n_exp.astype(np.int32))
        assert int(n_ulps.max()) <= 1, f"noise max FP16 ULP diff: {n_ulps.max()}"
    print("test_image_c.py: OK host unit tests & table parity")


def check_prep_gpu(exe: pathlib.Path) -> None:
    rng = np.random.default_rng(1420)
    cases = [
        ((50, 90), 37, (20, 36), (128, 128), (5, 45, 9, 81), "standard", 19, False),
        ((64, 80), 44, (64, 80), (128, 128), (0, 64, 0, 80), "hogwarts", 7, True),
    ]
    for (h, w), fmt, (ih, iw), (nh, nw), crop, prof, fidx, has_hist in cases:
        raw = rng.integers(0, 256, (h, w, 4), dtype=np.uint8)
        hist = rng.random((ih, iw, 3), dtype=np.float32) if has_hist else None
        top, bot, left, right = crop
        colour = nr_daemon.decode(raw.tobytes(), w, h, fmt)[top:bot, left:right]
        colour = nr_daemon.resample(colour, (ih, iw))
        geom = nr_frame.NetworkGeometry(iw, ih, nw, nh)
        want = nr_frame.build_features(colour, geometry=geom, history=hist,
                                       frame_index=fidx, **nr_frame.PROFILES[prof]).astype(np.float16)
        with tempfile.TemporaryDirectory() as tmp:
            t = pathlib.Path(tmp)
            raw_p = t / "raw.bin"
            raw.tofile(raw_p)
            hist_p = "-"
            if hist is not None:
                hist_p = str(t / "hist.bin")
                hist.tofile(hist_p)
            out_p = t / "feat.bin"
            subprocess.run([
                str(exe), "--run-prep", str(ROOT / "work"),
                str(w), str(h), str(fmt), str(iw), str(ih), str(nw), str(nh),
                str(top), str(bot), str(left), str(right), prof, str(fidx),
                str(raw_p), hist_p, str(out_p),
            ], check=True)
            got = np.fromfile(out_p, dtype=np.uint16).reshape(want.shape)
        # Channels 3..15 (1.0, scaled colour, history, controls, pad) are bit-exact;
        # channels 0..2 are Box-Muller noise (<= 1 FP16 ULP across C/NumPy libm ties).
        np.testing.assert_array_equal(got[..., 3:], want.view(np.uint16)[..., 3:])
        n_ulps = np.abs(got[..., :3].astype(np.int32) - want.view(np.uint16)[..., :3].astype(np.int32))
        assert int(n_ulps.max()) <= 1
    print("test_image_c.py: OK prep GPU parity")


def check_compose_gpu(exe: pathlib.Path, rt: xmxres.Runtime) -> None:
    rng = np.random.default_rng(2026)
    h, w, fmt = 96, 160, 44
    crop = (8, 88, 0, 160)
    ah, aw = 80, 160
    hh, hw, hrw, hch = 40, 80, 128, 4
    raw = rng.integers(3, 250, (h, w, 4), dtype=np.uint8)
    head = rng.normal(0.0, 0.5, (hh, hrw, hch)).astype(np.float32)
    hist = rng.random((ah, aw, 3), dtype=np.float32)
    prev = rng.random((ah, aw, 3), dtype=np.float32)
    mot = rng.uniform(-3.0, 3.0, (h, w, 2)).astype(np.float32)
    mot[:5, :5, :] = np.nan

    for case_name, prof, det, col, use_hist, use_mot in (
        ("still_detail", "natural", 0.75, 1.25, False, False),
        ("temporal_moved", "cinematic", 1.0, 1.0, True, True),
    ):
        prof_vals = nr_frame.PROFILES[prof]
        grade = nr_frame.grade_for(**prof_vals)
        bs = nr_frame.BLEND_SCALE
        # Python GPUImageComposer reference
        raw_b = rt.buffer(raw.size, np.uint8, kind=xmxres.DEVICE).upload(raw)
        head_b = rt.buffer(head.size, np.float32, kind=xmxres.DEVICE).upload(head)
        hist_b = rt.buffer(hist.size, np.float32, kind=xmxres.DEVICE).upload(hist) if use_hist else None
        prev_b = rt.buffer(prev.size, np.float32, kind=xmxres.DEVICE).upload(prev) if use_hist else None
        mot_b = rt.buffer(mot.size, np.float32, kind=xmxres.DEVICE).upload(mot) if use_mot else None
        comp_py = GC.GPUImageComposer(rt, frame_size=(h, w), head_size=(hh, hw),
                                      vk_format=fmt, crop=crop, head_row_width=hrw,
                                      head_channels=hch)
        try:
            comp_py.configure(intensity=1.25, history_confidence=0.8, history_hold=0.4,
                              history_release=8.0, blend_scale=bs, grade=grade,
                              keep_neural=True, detail_strength=det, colour_strength=col)
            rt.begin()
            enc_b = comp_py.record(
                raw_b, head_b, history=hist_b, previous=prev_b, composed=True,
                moved=(mot_b.address, 0.12) if use_mot else None, previous_raw=False,
            )
            rt.submit()
            exp_enc = enc_b.download(np.uint8)
            exp_neur = comp_py.neural.download(np.float32)
        finally:
            comp_py.close()
            raw_b.free(); head_b.free()
            if hist_b: hist_b.free()
            if prev_b: prev_b.free()
            if mot_b: mot_b.free()

        with tempfile.TemporaryDirectory() as tmp:
            t = pathlib.Path(tmp)
            raw_p, head_p = t / "raw.bin", t / "head.bin"
            raw.tofile(raw_p); head.tofile(head_p)
            hist_p = str(t / "hist.bin") if use_hist else "-"
            prev_p = str(t / "prev.bin") if use_hist else "-"
            mot_p = str(t / "mot.bin") if use_mot else "-"
            if use_hist:
                hist.tofile(hist_p); prev.tofile(prev_p)
            if use_mot:
                mot.tofile(mot_p)
            out_e, out_n = t / "enc.bin", t / "neur.bin"
            subprocess.run([
                str(exe), "--run-compose", str(ROOT / "work"),
                str(w), str(h), str(fmt), str(crop[0]), str(crop[1]), str(crop[2]), str(crop[3]),
                str(hw), str(hh), str(hrw), str(hch),
                repr(bs), "1.25", "0.8", "0.4", "8.0", prof, repr(det), repr(col),
                str(raw_p), str(head_p), hist_p, prev_p, "0", mot_p,
                str(out_e), str(out_n),
            ], check=True)
            got_enc = np.fromfile(out_e, dtype=np.uint8)
            got_neur = np.fromfile(out_n, dtype=np.float32)
        # Allow <= 1 byte/1e-6 tolerance only for tiny gate_table/gaussian libm ULP differences
        max_bdiff = int(np.max(np.abs(got_enc.astype(np.int32) - exp_enc.astype(np.int32))))
        max_fdiff = float(np.max(np.abs(got_neur - exp_neur)))
        assert max_bdiff <= 1, f"{case_name}: enc diff {max_bdiff}"
        assert max_fdiff <= 1e-6, f"{case_name}: neural diff {max_fdiff}"
    print("test_image_c.py: OK compose GPU parity")


def check_pipeline_gpu(exe: pathlib.Path) -> None:
    st_path = ROOT / "work" / "mlxw" / "dlssnr-b-logical.safetensors"
    if not st_path.is_file():
        st_path = ROOT / "work" / "mlxw" / "dlssnr-logical.safetensors"
    if not st_path.is_file():
        print("test_image_c.py: skipped full-pipeline parity (no logical safetensors)")
        return
    if nr_image.library() is None:
        print("test_image_c.py: skipped full-pipeline parity (no nr_image library)")
        return

    import gpu_image_pipeline as G
    from test_image_pipeline import cpu_image_step, settings

    noise_cache = {}
    gate_cache = {}
    with tempfile.TemporaryDirectory() as cache_dir:
        cdir = pathlib.Path(cache_dir)

        def c_noise(h, w, frame_index=0):
            key = (int(h), int(w), int(frame_index))
            val = noise_cache.get(key)
            if val is None:
                p = cdir / f"noise_{h}_{w}_{frame_index}.bin"
                subprocess.run([str(exe), "--dump-noise", str(h), str(w), str(frame_index), str(p)], check=True)
                val = np.fromfile(p, dtype=np.uint16).reshape(h, w, 3).view(np.float16).astype(np.float32)
                noise_cache[key] = val
            return val

        def c_gate(blend_scale):
            key = float(blend_scale)
            val = gate_cache.get(key)
            if val is None:
                p = cdir / f"gate_{len(gate_cache)}.bin"
                subprocess.run([str(exe), "--dump-gate", repr(key), str(p)], check=True)
                val = np.fromfile(p, dtype=np.float32)
                gate_cache[key] = val
            return val

        with patch.object(nr_frame, "deterministic_noise", c_noise), \
             patch.object(nr_frame, "gate_table", c_gate):
            _run_pipeline_parity(exe, st_path, G, cpu_image_step, settings)


def _run_pipeline_parity(exe: pathlib.Path, st_path: pathlib.Path, G, _cpu_unused, settings) -> None:
    backend = nr_frame.ResidentBackend(weights_path=st_path, max_cached_frames=4)
    try:
        rng = np.random.default_rng(735)
        alt = next(n for n in nr_frame.PROFILES if n != "standard")
        scenes = {}
        seq = (
            (96, 160, 37, 8, 88, {}),
            (96, 160, 37, 8, 88, {}),
            (96, 160, 37, 8, 88, {}),
            (96, 160, 37, 8, 88, {"profile": alt, "intensity": 1.7}),
            (112, 176, 44, 8, 104, {"profile": "standard"}),
            (112, 176, 44, 8, 104, {"render_scale": 1.0}),
            (112, 176, 50, 0, 112, {}),
            (112, 176, 50, 0, 112, {"temporal": 0.0}),
        )
        phase_a = []
        live_a = settings(render_scale=0.5)
        for h, w, fmt, top, bot, changes in seq:
            for k, v in changes.items():
                setattr(live_a, k, v)
            key = (h, w, fmt, top, bot)
            if key not in scenes:
                s = rng.integers(3, 250, (h, w, 4), dtype=np.uint8)
                if len(scenes) % 2:
                    s[..., :3] = 255 - s[..., :3]
                s[:top, :, :3] = 0
                s[bot:, :, :3] = 2
                scenes[key] = s
            phase_a.append((h, w, fmt, scenes[key].copy(), SimpleNamespace(**vars(live_a))))

        base = rng.integers(3, 250, (96, 160, 4), dtype=np.uint8)
        offsets = np.zeros((96, 160, 2), np.float32)
        offsets[..., 0] = -2.0
        offsets[:, :2] = np.nan

        for mode_name, extra_env in (
            ("default_seq", {}),
            ("change_on", {"NR_CHANGE_METRIC": "1"}),
            ("staging", {"XMX_STAGING": "1"}),
        ):
            pipe_py = G.GPUImagePipeline(backend)
            pipe_py.change_metric = (extra_env.get("NR_CHANGE_METRIC", "0") != "0")
            try:
                with tempfile.TemporaryDirectory() as tmp:
                    t = pathlib.Path(tmp)
                    spec_lines = []
                    expected_list = []

                    if mode_name == "default_seq":
                        for h, w, fmt, raw, lv in phase_a:
                            dev = backend.runtime.buffer(raw.size, np.uint8, kind=xmxres.DEVICE).upload(raw)
                            try:
                                ans = pipe_py.process_device(dev, w, h, fmt, lv)
                                exp_b = ans.download(np.uint8).tobytes()
                                exp_n = (pipe_py.previous_neural.download().copy()
                                         if lv.temporal > 0 else None)
                                exp_meta = dict(pipe_py.last)
                            finally:
                                dev.free()
                            rf = t / f"raw_{len(expected_list)}.bin"
                            raw.tofile(rf)
                            spec_lines.append(
                                f"{w} {h} {fmt} {lv.profile} {lv.intensity} {lv.temporal} "
                                f"{lv.hold} {lv.release} {lv.render_scale} {lv.min_extent} "
                                f"{lv.detail_strength} {lv.colour_strength} {lv.cut_limit} "
                                f"-1 0 0 0 0 {rf} -"
                            )
                            expected_list.append((exp_b, exp_n, exp_meta))

                        spec_lines.append("RESET")
                        pipe_py.reset_history()

                    mf = t / "mot.bin"
                    offsets.tofile(mf)
                    mot_b = backend.runtime.buffer(offsets.size, np.float32, kind=xmxres.DEVICE).upload(offsets)
                    try:
                        live_m = settings(render_scale=0.5)
                        schedule = (
                            (True, False),
                            (True, False),
                            (True, mode_name != "change_on"),
                            (False, False),
                            (False, mode_name != "change_on"),
                            (True, False),
                        )
                        kept = backend.runtime.buffer(96 * 160 * 4, np.uint8, kind=xmxres.DEVICE)
                        try:
                            for mturn, (moving, use_serve) in enumerate(schedule):
                                raw = np.roll(base, 2 * mturn, axis=1).copy()
                                raw[20:30, 30 + 5 * mturn:50 + 5 * mturn, :3] = 250
                                kept.upload(raw)
                                ans = pipe_py.process_device(
                                    kept, 160, 96, 44, live_m,
                                    motion=mot_b.address if moving else None,
                                    motion_session=True, own=G.LocalSubmits(),
                                )
                                exp_b = ans.download(np.uint8).tobytes()
                                exp_n = pipe_py.previous_neural.download().copy()
                                exp_meta = dict(pipe_py.last)
                                rf = t / f"raw_{len(expected_list)}.bin"
                                raw.tofile(rf)
                                prefix = "SERVE " if use_serve else ""
                                spec_lines.append(
                                    f"{prefix}160 96 44 {live_m.profile} {live_m.intensity} {live_m.temporal} "
                                    f"{live_m.hold} {live_m.release} {live_m.render_scale} {live_m.min_extent} "
                                    f"{live_m.detail_strength} {live_m.colour_strength} {live_m.cut_limit} "
                                    f"-1 1 {1 if moving else 0} 1 1 {rf} {mf if moving else '-'}"
                                )
                                expected_list.append((exp_b, exp_n, exp_meta))
                        finally:
                            kept.free()
                    finally:
                        mot_b.free()

                    spec_p = t / "spec.txt"
                    spec_p.write_text("\n".join(spec_lines) + "\n", encoding="utf-8")
                    env = os.environ.copy()
                    env.update(extra_env)
                    res = subprocess.run(
                        [str(exe), "--run-pipeline", str(ROOT / "work"),
                         str(st_path), str(spec_p), str(t)],
                        env=env, capture_output=True, text=True,
                    )
                    if res.returncode != 0:
                        raise AssertionError(
                            f"{mode_name} failed ({res.returncode}):\n{res.stdout}\n{res.stderr}"
                        )
                    meta_lines = (t / "meta.txt").read_text(encoding="utf-8").splitlines()
                    assert len(meta_lines) == len(expected_list)
                    for idx, (mline, (exp_b, exp_n, exp_meta)) in enumerate(
                        zip(meta_lines, expected_list)
                    ):
                        meta = dict(kv.split("=") for kv in mline.split())
                        got_b = (t / f"enc_{idx}.bin").read_bytes()
                        assert got_b == exp_b, f"{mode_name} frame {idx} wire mismatch ({mline})"
                        got_crop = tuple(int(v) for v in meta["crop"].split(","))
                        assert got_crop == exp_meta["crop"], f"{mode_name} frame {idx} crop mismatch"
                        assert bool(int(meta["hist"])) == bool(exp_meta["history"])
                        assert bool(int(meta["mot"])) == bool(exp_meta["motion"])
                        assert abs(float(meta["cut"]) - float(exp_meta["cut"])) <= 1e-6
                        if exp_meta.get("change") is None:
                            assert meta["chg"] == "off", f"{mode_name} frame {idx} expected chg=off, got {meta['chg']}"
                        else:
                            assert abs(float(meta["chg"]) - float(exp_meta["change"])) <= 1e-6
                        if exp_n is not None:
                            got_n = np.fromfile(t / f"neur_{idx}.bin", dtype=np.float32).reshape(exp_n.shape)
                            np.testing.assert_array_equal(
                                got_n.view(np.uint32), exp_n.view(np.uint32),
                                err_msg=f"{mode_name} frame {idx} neural mismatch",
                            )
                print(f"test_image_c.py: OK pipeline {mode_name} ({len(expected_list)} frames exact)")
            finally:
                pipe_py.close()
    finally:
        backend.close()


def main() -> int:
    exe = exe_path()
    if not exe.is_file():
        raise SystemExit(f"missing compiled binary {exe}")
    check_host_tables(exe)
    if not xmxres.image_path_exact():
        print(f"test_image_c.py: skipped GPU parity ({xmxres.IMAGE_PATH_EXACT_ONLY})")
        return 0
    check_prep_gpu(exe)
    rt = xmxres.Runtime()
    check_compose_gpu(exe, rt)
    check_pipeline_gpu(exe)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
