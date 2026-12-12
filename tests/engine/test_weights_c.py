#!/usr/bin/env python3
"""Parity checks for the C safetensors/weights loader against Python DeviceWeights."""
from __future__ import annotations

import hashlib
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "src" / "engine"))
sys.path.insert(0, str(ROOT / "src" / "ref"))

import nr_frame_resident  # noqa: E402
import nr_model  # noqa: E402
import nr_topology  # noqa: E402
import xmxres  # noqa: E402


def exe_path():
    cand = ROOT / "work" / ("test_weights_c.exe" if os.name == "nt" else "test_weights_c")
    return cand


def hash_buf(rt, buf):
    raw = rt.read(buf, dtype="uint8", count=buf.nbytes).tobytes()
    return f"{buf.nbytes}\t{int(bool(buf.e4m3))}\t{int(bool(buf.by_column))}\t{hashlib.sha256(raw).hexdigest()}"


def dump_python(st_path, rt):
    weights, _ = nr_model.load_logical(st_path)
    dw = nr_frame_resident.DeviceWeights(rt, weights)
    lines = [f"META\tpreset={dw.topology.preset or '?'}\tblock_count={dw.topology.block_count}\tblend_scale={float(weights[f'block{dw.topology.head}.layer0.blend_scale'].reshape(-1)[0]):.9g}"]
    lines.append(f"edge.adapter\t{hash_buf(rt, dw.adapter)}")
    lines.append(f"edge.bottleneck.w0\t{hash_buf(rt, dw.bottleneck.weight0)}")
    lines.append(f"edge.decoder_in.w0\t{hash_buf(rt, dw.decoder_input.weight0)}")
    lines.append(f"edge.decoder_in.sine\t{hash_buf(rt, dw.decoder_input.sine)}")
    lines.append(f"edge.merge_sin\t{hash_buf(rt, dw.merge_sin)}")
    lines.append(f"edge.merge_cos\t{hash_buf(rt, dw.merge_cos)}")
    lines.append(f"edge.merge_sincos\t{hash_buf(rt, dw.merge_sincos)}")
    lines.append(f"edge.head\t{hash_buf(rt, dw.head)}")

    topo = dw.topology
    dw.block(topo.stem, 1)
    for regular, transition, heads in topo.encoder:
        for idx in regular:
            dw.block(idx, heads)
        dw.block(transition, heads)
        edge = dw.edge(transition, "down")
        lines.append(f"down.{transition}.w0\t{hash_buf(rt, edge.weight0)}")
    for idx in topo.split_encoder:
        dw.block(idx, 16, "split")
    for idx in topo.bottleneck:
        dw.block(idx, 32, "global")
    for idx in topo.split_decoder:
        dw.block(idx, 16, "split")
    for upsample, regular, _, heads in topo.decoder:
        edge = dw.edge(upsample, "up")
        lines.append(f"up.{upsample}.w0\t{hash_buf(rt, edge.weight0)}")
        lines.append(f"up.{upsample}.sine\t{hash_buf(rt, edge.sine)}")
        dw.block(upsample, heads)
        for idx in regular:
            dw.block(idx, heads)
    dw.block(topo.head, 1)

    for i in range(topo.block_count):
        if i == topo.merge:
            # Merge has no block object in Python; check skipped in C dump too? No: C has block 0..head
            pass
    blocks_by_id = {}
    for (idx, fam), blk in dw._blocks.items():
        kind = {"window": 1, "split": 2, "global": 3}[fam]
        blocks_by_id[idx] = (kind, blk)
    for i in sorted(blocks_by_id):
        kind, blk = blocks_by_id[i]
        groups = getattr(blk, "groups", 0)
        oy, ox = getattr(blk, "origin", (0, 0))
        lines.append(f"b{i}.meta\t{kind}\t{blk.heads}\t{blk.channels}\t{int(bool(blk.branched))}\t{groups}\t{oy}\t{ox}")
        for attr, field in (("qkv", "qkv"), ("out", "out"), ("bias", "bias"), ("scale", "scale"),
                            ("attn_cos", "attn_cos"), ("ffn_cos", "ffn_cos"), ("expand", "expand"),
                            ("branch", "branch"), ("ffn_out", "ffn_out"), ("first", "first"),
                            ("project", "project"), ("weight3", "weight3"), ("ffn_proj", "ffn_proj")):
            buf = getattr(blk, attr, None)
            if buf is not None:
                lines.append(f"b{i}.{field}\t{hash_buf(rt, buf)}")
    dw.close()
    return lines


def main():
    exe = exe_path()
    if not exe.is_file():
        raise SystemExit(f"missing compiled binary {exe}")
    subprocess.run([str(exe)], check=True)

    presets = [p for p in (ROOT / "work" / "mlxw" / "dlssnr-b-logical.safetensors",
                           ROOT / "work" / "mlxw" / "dlssnr-logical.safetensors") if p.is_file()]
    if not presets:
        print("test_weights_c.py: skipped GPU weight parity (no logical safetensors in work/mlxw)")
        return 0

    rt = xmxres.Runtime()
    caps = [str(int(bool(v))) for v in (
        rt.e4m3_weights, rt.weights_by_column, rt.fused_by_column,
        rt.staged_window_packed, rt.fuse_branched_ffn
    )]
    with tempfile.TemporaryDirectory() as tmp:
        for st_path in presets:
            py_lines = dump_python(st_path, rt)
            out_txt = pathlib.Path(tmp) / f"{st_path.stem}.tsv"
            subprocess.run([str(exe), "--dump-gpu", str(st_path), str(ROOT / "work"), *caps, str(out_txt)],
                           check=True)
            c_lines = out_txt.read_text(encoding="utf-8").splitlines()
            if py_lines != c_lines:
                for idx, (a, b) in enumerate(zip(py_lines, c_lines)):
                    if a != b:
                        raise AssertionError(f"{st_path.name} mismatch at line {idx}:\n  py: {a}\n  c : {b}")
                raise AssertionError(f"{st_path.name} line count mismatch: py={len(py_lines)} c={len(c_lines)}")
            print(f"test_weights_c.py: {st_path.name} bit-exact parity ({len(c_lines)} checks)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
