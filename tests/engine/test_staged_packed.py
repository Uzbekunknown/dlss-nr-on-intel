#!/usr/bin/env python3
"""Packed staged loads, and the blocks read from a Y-major walk, must preserve every output
bit and alignment fallback.

Use separate processes because both specializations are fixed at device creation. Compare
the old and packed loaders, each with the X-major and the Y-major walk, with the same
installed shaders, changing inputs, all simple epilogues, batches, partial tiles and output
guards.
"""
import pathlib as _nr_pathlib, sys as _nr_sys
_NR_ROOT = _nr_pathlib.Path(__file__).resolve().parents[2]
for _nr_d in ("src/engine", "src/ref", "src/daemon", "src/ipc"):
    if str(_NR_ROOT / _nr_d) not in _nr_sys.path:
        _nr_sys.path.insert(0, str(_NR_ROOT / _nr_d))
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
FILL = -123.125
GUARD = 64


def worker(destination):
    import xmxres as X

    rt = X.Runtime()
    walk = rt.lib.xmx_staged_walk_y()
    assert walk == int(os.environ['XMX_STAGED_WALK_Y']), f'XMX_STAGED_WALK_Y not taken: {walk}'
    X.profile(True)
    rng = np.random.default_rng(81723)
    results = {}
    families = set()
    # m, n, k, batch, A/B row padding, A/B offsets, A/B batch padding.
    # Four-half offsets and strides are legal for the old 64-bit loader, but
    # must not reach the packed 128-bit loader. Odd values take the scalar path.
    cases = (
        (128, 128, 128, 1, (0, 0), (0, 0), (0, 0)),
        (88, 64, 256, 1, (0, 0), (0, 0), (0, 0)),
        (32, 1056, 128, 1, (0, 0), (0, 0), (0, 0)),
        (24, 128, 96, 1, (0, 0), (0, 0), (0, 0)),
        (32, 128, 1024, 1, (0, 0), (0, 0), (0, 0)),
        (64, 128, 1024, 1, (0, 0), (0, 0), (0, 0)),
        (96, 64, 96, 3, (4, 4), (0, 0), (0, 0)),
        (88, 64, 128, 2, (0, 0), (4, 0), (0, 0)),
        (24, 128, 96, 2, (0, 0), (0, 4), (0, 0)),
        (32, 128, 1024, 3, (0, 0), (0, 0), (4, 4)),
        (88, 64, 128, 3, (0, 4), (0, 0), (4, 0)),
        (96, 64, 96, 2, (7, 5), (1, 3), (16, 16)),
    )
    for specialization in (0, 7):
        rt.specialize(specialization)
        for case, (m, n, k, batch, padding, offsets, gaps) in enumerate(cases):
            for transposed in (False, True):
                lda = k + padding[0]
                ldb = (k if transposed else n) + padding[1]
                ldc = n + 13
                sa = m * lda + gaps[0]
                sb = (n if transposed else k) * ldb + gaps[1]
                sc = m * ldc + 16
                oa, ob = offsets
                oc = 5
                a = rt.buffer(batch * sa + GUARD, np.float16)
                b = rt.buffer(batch * sb + GUARD, np.float16)
                count = batch * sc + GUARD
                outputs = [rt.buffer(count, dtype) for dtype in (np.float32, np.float16)]
                written = np.zeros(count, bool)
                for item in range(batch):
                    for row in range(m):
                        start = oc + item * sc + row * ldc
                        written[start:start + n] = True
                try:
                    for change in range(2):
                        for buf, size in ((a, batch * sa + GUARD), (b, batch * sb + GUARD)):
                            X.host_write(buf, rng.normal(0, .2 + .1 * change, size).astype(np.float16))
                        for epilogue in range(5):
                            for narrow, c in enumerate(outputs):
                                dtype = np.float16 if narrow else np.float32
                                X.host_write(c, np.full(count, FILL, dtype))
                                X.profile_reset()
                                rt.begin()
                                rt.gemm(a, b, c, m, n, k, batch=batch, transpose_b=transposed,
                                        leading=(lda, ldb, ldc), strides=(sa, sb, sc),
                                        offsets=(oa, ob, oc), epilogue=epilogue, narrow=bool(narrow))
                                rt.submit()
                                families.update(int(kind) // 32 for kind in X.profile_each_kinds())
                                values = X.host_view(c, dtype).copy()
                                key = f'{specialization}/{case}/{int(transposed)}/{change}/{epilogue}/{narrow}'
                                assert np.all(values[~written] == FILL), (key, 'guard overwritten')
                                assert np.isfinite(values[written]).all(), (key, 'nonfinite output')
                                assert np.all(values[written] != FILL), (key, 'unwritten output')
                                results[key] = values.view(np.uint8)
                finally:
                    for buf in (a, b, *outputs):
                        buf.free()
        print(f'mask {specialization}: {len(results)} outputs, guards intact', flush=True)
    assert families == {2}, f'calls bypassed the staged kernel: {families}'
    assert rt.lib.xmx_staged32_calls() > 0, '32-row variants were not exercised'
    np.savez(destination, **results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--worker', type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.worker:
        worker(args.worker)
        return
    modes = ((0, 0), (1, 0), (0, 1), (1, 1))       # (packed loader, Y-major walk)
    with tempfile.TemporaryDirectory(prefix='staged-packed-', dir=ROOT / 'work') as folder:
        archives = [Path(folder) / f'{packed}{walk}.npz' for packed, walk in modes]
        for (packed, walk), archive in zip(modes, archives):
            env = dict(os.environ)
            for name in ('XMX_STAGED_SPV', 'XMX_STAGED32_SPV', 'XMX_STAGED32_DEEP_SPV'):
                env.pop(name, None)
            env.update(XMX_STAGED_PACKED=str(packed), XMX_STAGED_WALK_Y=str(walk),
                       XMX_STAGE_K='32', XMX_STAGED32='1', XMX_STAGED_PARTIAL='1', PYTHONUTF8='1')
            subprocess.run([sys.executable, str(Path(__file__).resolve()), '--worker', str(archive)],
                           env=env, cwd=ROOT, check=True, timeout=120)
        with np.load(archives[0]) as old:
            for (packed, walk), archive in zip(modes[1:], archives[1:]):
                with np.load(archive) as other:
                    assert old.files == other.files
                    for name in old.files:
                        np.testing.assert_array_equal(old[name], other[name],
                                                      err_msg=f'packed {packed} walk {walk} {name}')
            print(f'{len(old.files)} outputs byte-identical with the packed loader and the '
                  f'Y-major walk, each and both')


if __name__ == '__main__':
    main()
