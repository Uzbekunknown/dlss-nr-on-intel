#!/usr/bin/env python3
"""The fused feed-forward against the two GEMMs it replaces, on identical inputs.

Reference: the expand into a half hidden buffer with the gate and E4M3 publish, then the
projection with the residual in its epilogue — the graph's own path. Fused: `ffn_fused`.
The outputs must match byte for byte, every element must have been written, and the guards
past the end must survive. Row counts that are and are not whole 64-row blocks take the
projection down both of its GEMM paths.
"""
import pathlib as _nr_pathlib, sys as _nr_sys
_NR_ROOT = _nr_pathlib.Path(__file__).resolve().parents[2]
for _nr_d in ("src/engine", "src/ref", "src/daemon", "src/ipc"):
    if str(_NR_ROOT / _nr_d) not in _nr_sys.path:
        _nr_sys.path.insert(0, str(_NR_ROOT / _nr_d))
import numpy as np
import xmxres as X

GUARD = 64
FILL16 = np.array([0x7E5A], np.uint16).view(np.float16)[0]
FILL32 = np.array([0x7FC0DEAD], np.uint32).view(np.float32)[0]


def filled(values, dtype):
    bits = np.uint16 if np.dtype(dtype) == np.float16 else np.uint32
    fill = FILL16 if np.dtype(dtype) == np.float16 else FILL32
    return np.asarray(values).view(bits) == np.asarray(fill).view(bits)


def main():
    rt = X.Runtime()
    rng = np.random.default_rng(90210)
    cases, channels = 0, 32
    for rows, hidden in ((16, 128), (48, 128), (64, 128), (1024, 128), (1024, 64), (80, 32)):
        buffers = []

        def alloc(n, dtype):
            b = rt.buffer(n, dtype)
            buffers.append(b)
            return b
        try:
            a = alloc(rows * channels, np.float16)
            expand = alloc(channels * hidden, np.float16)
            projection = alloc(hidden * channels, np.float16)
            cosine = alloc(channels, np.float32)
            hidden16 = alloc(rows * hidden, np.float16)
            skip32 = alloc(rows * channels, np.float32)
            skip16 = alloc(rows * channels, np.float16)
            X.host_write(expand, rng.normal(0, 0.25, channels * hidden).astype(np.float16))
            X.host_write(projection, rng.normal(0, 0.1, hidden * channels).astype(np.float16))
            X.host_write(cosine, rng.uniform(-1.5, 1.5, channels).astype(np.float32))
            for spread in (0.05, 1.0, 12.0):
                values = rng.normal(0, spread, rows * channels).astype(np.float16)
                values[:3] = [0, -0.0, 2 ** -24]
                X.host_write(a, values)
                skip = rng.normal(0, spread, rows * channels)
                X.host_write(skip32, skip.astype(np.float32))
                X.host_write(skip16, skip.astype(np.float16))
                for skip_half in (False, True):
                    for epilogue, narrow in ((0, False), (X.EPI_E4M3, True)):
                        dtype = np.float16 if narrow else np.float32
                        want = alloc(rows * channels + GUARD, dtype)
                        got = alloc(rows * channels + GUARD, dtype)
                        source = skip16 if skip_half else skip32
                        for mask in (0, 7):
                            rt.specialize(mask)
                            fill = FILL16 if narrow else FILL32
                            for buf in (want, got):
                                X.host_write(buf, np.full(rows * channels + GUARD, fill, dtype))
                            rt.begin()
                            rt.gemm(a, expand, hidden16, rows, hidden, channels,
                                    epilogue=X.EPI_GATE_E4M3, narrow=True)
                            rt.gemm_residual(hidden16, projection, source, cosine, want, rows,
                                             channels, hidden, epilogue=epilogue, narrow=narrow,
                                             skip_half=skip_half)
                            rt.ffn_fused(a, expand, projection, got, rows, channels, hidden,
                                         skip=source, cosine=cosine, epilogue=epilogue,
                                         narrow=narrow, skip_half=skip_half)
                            rt.submit()
                            w, g = X.host_view(want, dtype), X.host_view(got, dtype)
                            if not np.array_equal(w.view(np.uint8), g.view(np.uint8)):
                                bad = np.flatnonzero(w.view(np.uint8) != g.view(np.uint8))
                                raise AssertionError(
                                    f"{rows}x{hidden} spread {spread} skip_half {skip_half} "
                                    f"epilogue {epilogue} mask {mask}: {bad.size} bytes differ")
                            assert filled(g[rows * channels:], dtype).all(), "guard overwritten"
                            assert not filled(g[:rows * channels], dtype).any(), "left unwritten"
                            cases += 1
            for args in ((a, expand, projection, a, rows, channels, hidden),
                         (a, expand, projection, skip16, rows + 8, channels, hidden),
                         (a, expand, projection, skip16, rows, 64, hidden)):
                try:
                    rt.ffn_fused(*args, skip=skip32, cosine=cosine)
                except ValueError:
                    pass
                else:
                    raise AssertionError("invalid fused feed-forward accepted")
        finally:
            for b in buffers:
                b.free()
    branched = branched_cases(rt, rng)
    col_cases = by_column_cases(rt, rng) if rt.fused_by_column else 0
    before = rt.graph_key()
    rt.fuse_ffn = not rt.fuse_ffn
    assert rt.graph_key() != before
    print(f"fused feed-forward: {cases} narrow, {branched} branched and {col_cases} by-column "
          f"cases bit-exact, both projection paths, guards and graph key OK; staging={rt.staging}")


def branched_cases(rt, rng):
    """The branched blocks' two grouped GEMMs, called exactly as `_ffn_groups` calls them,
    against the fused kernel with one group per grid row and no residual."""
    cases, width = 0, 128
    for rows, channels in ((64, 64), (48, 128), (64, 256), (1024, 64)):
        groups = channels // 32
        buffers = []

        def alloc(n, dtype):
            b = rt.buffer(n, dtype)
            buffers.append(b)
            return b
        try:
            a = alloc(rows * channels, np.float16)
            expand = alloc(groups * channels * width, np.float16)
            branch = alloc(groups * width * 32, np.float16)
            hidden16 = alloc(rows * groups * width, np.float16)
            want = alloc(rows * channels + GUARD, np.float16)
            got = alloc(rows * channels + GUARD, np.float16)
            X.host_write(expand, rng.normal(0, 0.2, groups * channels * width).astype(np.float16))
            X.host_write(branch, rng.normal(0, 0.1, groups * width * 32).astype(np.float16))
            for spread in (0.05, 1.0, 12.0):
                X.host_write(a, rng.normal(0, spread, rows * channels).astype(np.float16))
                for mask in (0, 7):
                    rt.specialize(mask)
                    for buf in (want, got):
                        X.host_write(buf, np.full(rows * channels + GUARD, FILL16, np.float16))
                    rt.begin()
                    rt.gemm(a, expand, hidden16, rows, width, channels, batch=groups,
                            strides=(0, channels * width, width), leading=(0, 0, groups * width),
                            epilogue=X.EPI_GATE_E4M3, narrow=True)
                    rt.gemm(hidden16, branch, want, rows, 32, width, batch=groups,
                            strides=(width, width * 32, 32), leading=(groups * width, 0, channels),
                            epilogue=X.EPI_E4M3, narrow=True)
                    rt.ffn_fused(a, expand, branch, got, rows, channels, width, groups=groups,
                                 epilogue=X.EPI_E4M3, narrow=True)
                    rt.submit()
                    w, g = X.host_view(want, np.float16), X.host_view(got, np.float16)
                    if not np.array_equal(w.view(np.uint16), g.view(np.uint16)):
                        bad = np.flatnonzero(w.view(np.uint16) != g.view(np.uint16))
                        raise AssertionError(f"branched {rows}x{channels} spread {spread} mask "
                                             f"{mask}: {bad.size} of {w.size} differ")
                    assert filled(g[rows * channels:], np.float16).all(), "guard overwritten"
                    assert not filled(g[:rows * channels], np.float16).any(), "left unwritten"
                    cases += 1
        finally:
            for b in buffers:
                b.free()
    return cases


def by_column_cases(rt, rng):
    """Pre-transposed by-column weights (staged 128 and non-staged 64 hidden) against row-major."""
    cases = 0
    for rows, channels, hidden in ((64, 32, 128), (80, 32, 64), (64, 64, 128),
                                 (48, 128, 128), (80, 256, 128)):
        groups = channels // 32
        exp_shape = (groups, channels, hidden) if groups > 1 else (channels, hidden)
        proj_shape = (groups, hidden, 32) if groups > 1 else (hidden, 32)
        exp_arr = rng.normal(0, 0.25, exp_shape).astype(np.float16)
        proj_arr = rng.normal(0, 0.1, proj_shape).astype(np.float16)
        buffers = []

        def keep(b):
            buffers.append(b)
            return b
        try:
            a = keep(rt.buffer_from(rng.normal(0, 1.0, rows * channels).astype(np.float16)))
            exp_r = keep(rt.buffer_from(exp_arr, np.float16))
            proj_r = keep(rt.buffer_from(proj_arr, np.float16))
            exp_c = keep(rt.weight(exp_arr, by_column=True))
            proj_c = keep(rt.weight(proj_arr, by_column=True))
            skip = keep(rt.buffer_from(rng.normal(0, 1.0, rows * channels).astype(np.float16))) if groups == 1 else None
            cos = keep(rt.buffer_from(rng.uniform(-1.5, 1.5, channels).astype(np.float32))) if groups == 1 else None
            for mask in (0, 7):
                rt.specialize(mask)
                want = keep(rt.buffer(rows * channels, np.float16))
                got = keep(rt.buffer(rows * channels, np.float16))
                rt.begin()
                rt.ffn_fused(a, exp_r, proj_r, want, rows, channels, hidden, groups=groups,
                             skip=skip, cosine=cos, epilogue=X.EPI_E4M3, narrow=True, skip_half=skip is not None)
                rt.ffn_fused(a, exp_c, proj_c, got, rows, channels, hidden, groups=groups,
                             skip=skip, cosine=cos, epilogue=X.EPI_E4M3, narrow=True, skip_half=skip is not None)
                rt.submit()
                assert np.array_equal(X.host_view(want, np.uint16), X.host_view(got, np.uint16)), \
                    f"by-column mismatch {rows}x{channels}x{hidden} mask={mask}"
                cases += 1
        finally:
            for b in buffers:
                b.free()
    return cases


if __name__ == "__main__":
    main()
