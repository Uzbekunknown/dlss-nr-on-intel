#!/usr/bin/env python3
"""A 32-channel window block's attention half in one pass, against the three it replaces.

`window_block` must write what the window-gathered QKV projection with its epilogue — the
image published on the way in, as a 32-channel block's projection reads its feed-forward's
output — merged window attention and the window residual write, byte for byte: whole and cropped
windows, both window origins, a float32 and a half image, and the three publishes the
graph uses — a float32 output, a half one, and E4M3 published as half. Nothing outside the
image may be written.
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


def fill(dtype):
    return FILL16 if np.dtype(dtype) == np.float16 else FILL32


def filled(values, dtype):
    bits = np.uint16 if np.dtype(dtype) == np.float16 else np.uint32
    return np.asarray(values).view(bits) == np.asarray(fill(dtype)).view(bits)


def pool_cases(rt, rng):
    """Block 0's form: the output pooled and published, against gemm_residual_pool."""
    cases = 0
    for height, width in ((8, 8), (16, 24), (20, 36), (40, 56)):
        for origin in ((0, 0), (-4, -4)):
            ph, pw, _ = rt.window_extent(height, width, origin)
            windows, rows, pixels = (ph // 8) * (pw // 8), ph * pw, height * width
            buffers = []

            def alloc(n, dtype):
                b = rt.buffer(n, dtype)
                buffers.append(b)
                return b
            try:
                image32, image16 = alloc(pixels * 32, np.float32), alloc(pixels * 32, np.float16)
                qkv, projection = alloc(32 * 96, np.float16), alloc(32 * 32, np.float16)
                bias, cosine, scale = alloc(64 * 64, np.float32), alloc(32, np.float32), alloc(1, np.float32)
                q, k, v = (alloc(rows * 32, np.float16) for _ in range(3))
                attended = alloc(rows * 32, np.float16)
                values = rng.normal(0, 1.0, pixels * 32)
                X.host_write(image32, values.astype(np.float32))
                X.host_write(image16, values.astype(np.float16))
                X.host_write(qkv, rng.normal(0, 0.25, 32 * 96).astype(np.float16))
                X.host_write(projection, rng.normal(0, 0.25, 32 * 32).astype(np.float16))
                X.host_write(bias, rng.normal(0, 1.0, 64 * 64).astype(np.float32))
                X.host_write(cosine, rng.uniform(-1.5, 1.5, 32).astype(np.float32))
                X.host_write(scale, rng.uniform(2.0, 20.0, 1).astype(np.float32))
                for image, image_half in ((image32, False), (image16, True)):
                    for mask in (0, 7):
                        rt.specialize(mask)
                        outs = []
                        for fused in (False, True):
                            published = alloc(pixels * 32 + GUARD, np.float16)
                            pooled = alloc(pixels // 4 * 32 + GUARD, np.float16)
                            X.host_write(published, np.full(pixels * 32 + GUARD, FILL16, np.float16))
                            X.host_write(pooled, np.full(pixels // 4 * 32 + GUARD, FILL16, np.float16))
                            rt.begin()
                            if fused:
                                rt.window_block(image, qkv, projection, published, bias, cosine,
                                                scale, height, width, origin, narrow=True,
                                                image_half=image_half, pooled=pooled)
                            else:
                                rt.gemm_qkv(image, qkv, q, k, v, scale, rows, 32, 1, 64,
                                            window=(height, width, origin), image_half=image_half,
                                            publish_image=True)
                                rt.window_attention(q, k, v, attended, windows, 1, bias=bias,
                                                    merged=True)
                                rt.gemm_residual_pool(attended, projection, image, cosine,
                                                      published, pooled, rows, 32,
                                                      (height, width, 8, origin),
                                                      skip_half=image_half)
                            rt.submit()
                            outs.append((X.host_view(published, np.float16).copy(),
                                         X.host_view(pooled, np.float16).copy()))
                        name = (f"pooled {height}x{width} origin {origin} "
                                f"{'half' if image_half else 'float'} image mask {mask}")
                        for (want, got, n) in ((outs[0][0], outs[1][0], pixels * 32),
                                               (outs[0][1], outs[1][1], pixels // 4 * 32)):
                            assert np.array_equal(got[:n].view(np.uint16), want[:n].view(np.uint16)), \
                                f"{name}: {np.count_nonzero(got[:n].view(np.uint16) != want[:n].view(np.uint16))} differ"
                            assert filled(got[n:], np.float16).all(), f"{name}: written past"
                            assert not filled(got[:n], np.float16).any(), f"{name}: left unwritten"
                        cases += 1
            finally:
                for b in buffers:
                    b.free()
    return cases


def head_cases(rt, rng):
    """Block 70's form: its output straight into the compact head, never stored."""
    cases = 0
    for height, width in ((8, 8), (16, 24), (20, 36), (40, 56)):
        for origin in ((0, 0), (-4, -4)):
            ph, pw, _ = rt.window_extent(height, width, origin)
            windows, rows, pixels = (ph // 8) * (pw // 8), ph * pw, height * width
            buffers = []

            def alloc(n, dtype):
                b = rt.buffer(n, dtype)
                buffers.append(b)
                return b
            try:
                image32, image16 = alloc(pixels * 32, np.float32), alloc(pixels * 32, np.float16)
                qkv, projection = alloc(32 * 96, np.float16), alloc(32 * 32, np.float16)
                bias, cosine, scale = alloc(64 * 64, np.float32), alloc(32, np.float32), alloc(1, np.float32)
                weights = alloc(32 * 16, np.float16)
                q, k, v = (alloc(rows * 32, np.float16) for _ in range(3))
                attended, out16 = alloc(rows * 32, np.float16), alloc(pixels * 32, np.float16)
                values = rng.normal(0, 1.0, pixels * 32)
                X.host_write(image32, values.astype(np.float32))
                X.host_write(image16, values.astype(np.float16))
                X.host_write(qkv, rng.normal(0, 0.25, 32 * 96).astype(np.float16))
                X.host_write(projection, rng.normal(0, 0.25, 32 * 32).astype(np.float16))
                X.host_write(bias, rng.normal(0, 1.0, 64 * 64).astype(np.float32))
                X.host_write(cosine, rng.uniform(-1.5, 1.5, 32).astype(np.float32))
                X.host_write(scale, rng.uniform(2.0, 20.0, 1).astype(np.float32))
                head = np.zeros((32, 16), np.float32)
                head[:, :4] = rng.normal(0, 0.3, (32, 4))
                X.host_write(weights, head.astype(np.float16))
                for image, image_half in ((image32, False), (image16, True)):
                    for mask in (0, 7):
                        rt.specialize(mask)
                        for columns in (4, 16):
                            outs = []
                            for fused in (False, True):
                                target = alloc(pixels * columns + GUARD, np.float32)
                                X.host_write(target, np.full(pixels * columns + GUARD, FILL32, np.float32))
                                rt.begin()
                                if fused:
                                    rt.window_block(image, qkv, projection, target, bias, cosine,
                                                    scale, height, width, origin,
                                                    image_half=image_half, head=weights,
                                                    head_columns=columns)
                                else:
                                    rt.gemm_qkv(image, qkv, q, k, v, scale, rows, 32, 1, 64,
                                                window=(height, width, origin), image_half=image_half,
                                            publish_image=True)
                                    rt.window_attention(q, k, v, attended, windows, 1, bias=bias,
                                                        merged=True)
                                    rt.gemm_residual(attended, projection, image, cosine, out16, rows,
                                                     32, 32, reverse=(height, width, 8, origin),
                                                     narrow=True, skip_half=image_half)
                                    rt.gemm(out16, weights, target, pixels, 16, 32,
                                            compact_output=columns == 4)
                                rt.submit()
                                outs.append(X.host_view(target).copy())
                            name = (f"head ({columns} columns) {height}x{width} origin {origin} "
                                    f"{'half' if image_half else 'float'} image mask {mask}")
                            n = pixels * columns
                            assert np.array_equal(outs[1][:n].view(np.uint32), outs[0][:n].view(np.uint32)), \
                                f"{name}: {np.count_nonzero(outs[1][:n].view(np.uint32) != outs[0][:n].view(np.uint32))} differ"
                            assert filled(outs[1][n:], np.float32).all(), f"{name}: written past"
                            assert not filled(outs[1][:n], np.float32).any(), f"{name}: left unwritten"
                            cases += 1
            finally:
                for b in buffers:
                    b.free()
    return cases


def main():
    rt = X.Runtime()
    rng = np.random.default_rng(5150)
    cases = 0
    for height, width in ((8, 8), (16, 24), (20, 36), (13, 21), (40, 56)):
        for origin in ((0, 0), (-4, -4)):
            ph, pw, _ = rt.window_extent(height, width, origin)
            windows, rows, pixels = (ph // 8) * (pw // 8), ph * pw, height * width
            buffers = []

            def alloc(n, dtype):
                b = rt.buffer(n, dtype)
                buffers.append(b)
                return b
            try:
                image32, image16 = alloc(pixels * 32, np.float32), alloc(pixels * 32, np.float16)
                qkv, projection = alloc(32 * 96, np.float16), alloc(32 * 32, np.float16)
                bias, cosine, scale = alloc(64 * 64, np.float32), alloc(32, np.float32), alloc(1, np.float32)
                q, k, v = (alloc(rows * 32, np.float16) for _ in range(3))
                attended = alloc(rows * 32, np.float16)
                for spread in (0.3, 2.0):
                    values = rng.normal(0, spread, pixels * 32)
                    X.host_write(image32, values.astype(np.float32))
                    X.host_write(image16, values.astype(np.float16))
                    X.host_write(qkv, rng.normal(0, 0.25, 32 * 96).astype(np.float16))
                    X.host_write(projection, rng.normal(0, 0.25, 32 * 32).astype(np.float16))
                    X.host_write(bias, rng.normal(0, 1.0, 64 * 64).astype(np.float32))
                    X.host_write(cosine, rng.uniform(-1.5, 1.5, 32).astype(np.float32))
                    X.host_write(scale, rng.uniform(2.0, 20.0, 1).astype(np.float32))
                    for image, image_half in ((image32, False), (image16, True)):
                        for epilogue, narrow in ((0, False), (0, True), (X.EPI_E4M3, True)):
                            dtype = np.float16 if narrow else np.float32
                            for mask in (0, 7):
                                rt.specialize(mask)
                                want = alloc(pixels * 32 + GUARD, dtype)
                                got = alloc(pixels * 32 + GUARD, dtype)
                                for b in (want, got):
                                    X.host_write(b, np.full(pixels * 32 + GUARD, fill(dtype), dtype))
                                rt.begin()
                                rt.gemm_qkv(image, qkv, q, k, v, scale, rows, 32, 1, 64,
                                            window=(height, width, origin), image_half=image_half,
                                            publish_image=True)
                                rt.window_attention(q, k, v, attended, windows, 1, bias=bias,
                                                    merged=True)
                                rt.gemm_residual(attended, projection, image, cosine, want, rows,
                                                 32, 32, reverse=(height, width, 8, origin),
                                                 epilogue=epilogue, narrow=narrow,
                                                 skip_half=image_half)
                                rt.window_block(image, qkv, projection, got, bias, cosine, scale,
                                                height, width, origin, epilogue=epilogue,
                                                narrow=narrow, image_half=image_half)
                                rt.submit()
                                name = (f"{height}x{width} origin {origin} spread {spread} "
                                        f"{'half' if image_half else 'float'} image, epilogue "
                                        f"{epilogue}{' narrow' if narrow else ''} mask {mask}")
                                g, w_ = X.host_view(got, dtype), X.host_view(want, dtype)
                                n = pixels * 32
                                if not np.array_equal(g[:n].view(np.uint8), w_[:n].view(np.uint8)):
                                    bad = np.flatnonzero(g[:n].view(np.uint16 if narrow else np.uint32)
                                                         != w_[:n].view(np.uint16 if narrow else np.uint32))
                                    raise AssertionError(f"{name}: {bad.size} of {n} differ, first "
                                                         f"at {bad[0]}: {g[bad[0]]} vs {w_[bad[0]]}")
                                assert filled(g[n:], dtype).all(), f"{name}: written past the image"
                                assert not filled(g[:n], dtype).any(), f"{name}: left unwritten"
                                cases += 1
            finally:
                for b in buffers:
                    b.free()
    pooled_cases = pool_cases(rt, rng)
    head_count = head_cases(rt, rng)
    col_cases = by_column_cases(rt, rng) if rt.fused_by_column else 0
    wide_count = wide_cases(rt, rng)
    before = rt.graph_key()
    rt.fuse_window_block = not rt.fuse_window_block
    assert rt.graph_key() != before, "the window block's switch must change the graph key"
    middle = rt.graph_key()
    rt.fuse_head = not rt.fuse_head
    assert rt.graph_key() not in (before, middle), "the head's switch must change the graph key"
    print(f"window block: {cases} cases, {pooled_cases} pooled, {head_count} with the head, "
          f"{col_cases} by-column and {wide_count} wide bit-identical to the passes they replace, "
          f"graph key OK; staging={rt.staging}")


def by_column_cases(rt, rng):
    """Pre-transposed by-column weights against row-major weights on FUSED_BY_COLUMN devices."""
    height, width, origin, cases = 20, 36, (-4, -4), 0
    pixels = height * width
    qkv_arr = rng.normal(0, 0.25, (32, 96)).astype(np.float16)
    proj_arr = rng.normal(0, 0.25, (32, 32)).astype(np.float16)
    buffers = []

    def keep(b):
        buffers.append(b)
        return b
    try:
        qkv_row = keep(rt.buffer_from(qkv_arr, np.float16))
        proj_row = keep(rt.buffer_from(proj_arr, np.float16))
        qkv_col = keep(rt.weight(qkv_arr, by_column=True))
        proj_col = keep(rt.weight(proj_arr, by_column=True))
        img32 = keep(rt.buffer_from(rng.normal(0, 1.0, pixels * 32).astype(np.float32)))
        img16 = keep(rt.buffer_from(rng.normal(0, 1.0, pixels * 32).astype(np.float16)))
        bias = keep(rt.buffer_from(rng.normal(0, 1.0, 64 * 64).astype(np.float32)))
        cosine = keep(rt.buffer_from(rng.uniform(-1.5, 1.5, 32).astype(np.float32)))
        scale = keep(rt.buffer_from(rng.uniform(2.0, 20.0, 1).astype(np.float32)))
        head_w = keep(rt.buffer_from(rng.normal(0, 0.25, 32 * 16).astype(np.float16)))
        for mask in (0, 7):
            rt.specialize(mask)
            for image, image_half in ((img32, False), (img16, True)):
                want = keep(rt.buffer(pixels * 32, np.float16))
                got = keep(rt.buffer(pixels * 32, np.float16))
                rt.begin()
                rt.window_block(image, qkv_row, proj_row, want, bias, cosine, scale, height, width,
                                origin, epilogue=X.EPI_E4M3, narrow=True, image_half=image_half)
                rt.window_block(image, qkv_col, proj_col, got, bias, cosine, scale, height, width,
                                origin, epilogue=X.EPI_E4M3, narrow=True, image_half=image_half)
                rt.submit()
                assert np.array_equal(X.host_view(want, np.uint16), X.host_view(got, np.uint16)), \
                    f"by-column mismatch (image_half={image_half}, mask={mask})"
                cases += 1
            want_h = keep(rt.buffer(pixels * 16, np.float32))
            got_h = keep(rt.buffer(pixels * 16, np.float32))
            rt.begin()
            rt.window_block(img16, qkv_row, proj_row, want_h, bias, cosine, scale, height, width,
                            origin, image_half=True, head=head_w, head_columns=16)
            rt.window_block(img16, qkv_col, proj_col, got_h, bias, cosine, scale, height, width,
                            origin, image_half=True, head=head_w, head_columns=16)
            rt.submit()
            assert np.array_equal(X.host_view(want_h, np.uint32), X.host_view(got_h, np.uint32)), \
                f"by-column head mismatch (mask={mask})"
            cases += 1
        rt.begin()
        try:
            rt.window_block(img16, qkv_col, proj_row, want, bias, cosine, scale, height, width,
                            origin, epilogue=X.EPI_E4M3, narrow=True, image_half=True)
        except RuntimeError:
            rt.lib.xmx_abort()
        else:
            rt.lib.xmx_abort()
            raise AssertionError("mismatched weight layout accepted")
    finally:
        for b in buffers:
            b.free()
    return cases


def wide_cases(rt, rng):
    """64- and 128-channel window blocks (heads 2 and 4) against the three passes they replace."""
    if not (rt.window_block_wide_ok(2) and rt.window_block_wide_ok(4)):
        return 0
    cases = 0
    for heads in (2, 4):
        channels = heads * 32
        for height, width, origin in ((16, 16, (0, 0)), (20, 36, (-4, -4))):
            ph, pw, _ = rt.window_extent(height, width, origin)
            windows = (ph // 8) * (pw // 8)
            rows, pixels = windows * 64, height * width
            buffers = []
            keep = lambda b: (buffers.append(b), b)[1]
            try:
                img32 = keep(rt.buffer_from(rng.normal(0, 1.0, pixels * channels).astype(np.float32)))
                img16 = keep(rt.buffer_from(rng.normal(0, 1.0, pixels * channels).astype(np.float16)))
                qkv_arr = rng.normal(0, 0.25, (channels, 3 * channels)).astype(np.float16)
                proj_arr = rng.normal(0, 0.25, (channels, channels)).astype(np.float16)
                weight_pairs = [(keep(rt.buffer_from(qkv_arr, np.float16)),
                                 keep(rt.buffer_from(proj_arr, np.float16)))]
                if rt.fused_by_column:
                    weight_pairs.append((keep(rt.weight(qkv_arr, by_column=True)),
                                         keep(rt.weight(proj_arr, by_column=True))))
                bias = keep(rt.buffer_from(rng.normal(0, 1.0, heads * 64 * 64).astype(np.float32)))
                cosine = keep(rt.buffer_from(rng.uniform(-1.5, 1.5, channels).astype(np.float32)))
                scale = keep(rt.buffer_from(rng.uniform(2.0, 20.0, heads).astype(np.float32)))
                q, k, v = (keep(rt.buffer(rows * channels, np.float16)) for _ in range(3))
                attended = keep(rt.buffer(rows * channels, np.float16))
                for qkv_w, proj_w in weight_pairs:
                    for image, image_half, pub in ((img32, False, True),
                                                   (img16, True, False),
                                                   (img16, True, True)):
                        for epilogue, narrow in ((0, False), (X.EPI_E4M3, True)):
                            dtype = np.float16 if narrow else np.float32
                            for mask in (0, 7):
                                rt.specialize(mask)
                                want = keep(rt.buffer(pixels * channels + GUARD, dtype))
                                got = keep(rt.buffer(pixels * channels + GUARD, dtype))
                                for b in (want, got):
                                    X.host_write(b, np.full(pixels * channels + GUARD, fill(dtype), dtype))
                                rt.begin()
                                rt.gemm_qkv(image, qkv_w, q, k, v, scale, rows, channels, heads, 64,
                                            window=(height, width, origin), image_half=image_half,
                                            publish_image=pub)
                                rt.window_attention(q, k, v, attended, windows * heads, heads,
                                                    bias=bias, merged=True)
                                rt.gemm_residual(attended, proj_w, image, cosine, want, rows,
                                                 channels, channels, reverse=(height, width, 8, origin),
                                                 epilogue=epilogue, narrow=narrow, skip_half=image_half)
                                rt.window_block_wide(image, qkv_w, proj_w, got, bias, cosine, scale,
                                                     heads, height, width, origin, epilogue=epilogue,
                                                     narrow=narrow, image_half=image_half,
                                                     publish_image=pub)
                                rt.submit()
                                g, w_ = X.host_view(got, dtype), X.host_view(want, dtype)
                                n = pixels * channels
                                if not np.array_equal(g[:n].view(np.uint8), w_[:n].view(np.uint8)):
                                    bad = np.flatnonzero(g[:n].view(np.uint16 if narrow else np.uint32)
                                                         != w_[:n].view(np.uint16 if narrow else np.uint32))
                                    raise AssertionError(
                                        f"wide C={channels} {height}x{width} origin={origin} "
                                        f"half={image_half} pub={pub} epi={epilogue} narrow={narrow} "
                                        f"mask={mask}: {bad.size} elements differ; first at {bad[0]} "
                                        f"got={g[bad[0]]} want={w_[bad[0]]}")
                                assert filled(g[n:], dtype).all(), f"wide C={channels}: wrote past target"
                                cases += 1
            finally:
                for b in buffers:
                    b.free()
    rt.specialize(7)
    return cases


if __name__ == "__main__":
    main()
