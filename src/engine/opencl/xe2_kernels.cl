/*
 * opencl_xmx_kernels.cl — High-Performance Bit-Exact Intel Xe2 OpenCL Backend for DLSS-NR
 *
 * Uses cl_intel_subgroup_2d_block_io + cl_intel_subgroup_matrix_multiply_accumulate (DPAS)
 * with Subgroup-16 native register-chaining (DPAS output float8 == DPAS input-A short8).
 *
 * Compiled into two programs:
 *   - 256-GRF (-cl-intel-256-GRF-per-thread): GEMMs, 32x32-tile QKV, Fused FFNs
 *   - 128-GRF (default auto): Specialized window_block_c32 (reg/pool/head), window_attention,
 *                             global_attention, vectorized unary fast paths
 * Optional -DNO_E4M3=1 disables runtime E4M3 activation quantization (keeps clamp +-448).
 */
#pragma OPENCL EXTENSION cl_khr_fp16 : enable
#pragma OPENCL FP_CONTRACT OFF

#define COSINE_NORM_FLOOR 0.00006198883056640625f
#define VIT_ROOT 5.65625f

/* ============================================================================
 * 1. Bit-Exact Vendor Rounding & Activation Primitives (publish.glsl / cosine_tree.glsl)
 *    Using native half sub_group_shuffle identity barrier: 2.5x faster than magic_f16,
 *    zero stack, completely immune to IGC's fpext(fptrunc(x)) folding (0/65536 diffs)!
 * ============================================================================ */

inline float half_round(float x) {
    return convert_float(sub_group_shuffle(convert_half_rte(x), get_sub_group_local_id()));
}

inline float8 half_round8(float8 x) {
    uint lane = get_sub_group_local_id();
    half8 h = convert_half8_rte(x);
    return (float8)(
        convert_float(sub_group_shuffle(h.s0, lane)),
        convert_float(sub_group_shuffle(h.s1, lane)),
        convert_float(sub_group_shuffle(h.s2, lane)),
        convert_float(sub_group_shuffle(h.s3, lane)),
        convert_float(sub_group_shuffle(h.s4, lane)),
        convert_float(sub_group_shuffle(h.s5, lane)),
        convert_float(sub_group_shuffle(h.s6, lane)),
        convert_float(sub_group_shuffle(h.s7, lane)));
}

inline float hmul(float l, float r) { return half_round(l * r); }
inline float hadd(float l, float r) { return half_round(l + r); }
inline float hfma(float l, float r, float acc) {
    float p = l * r;
    return half_round(p + acc);
}

inline float e4m3_1(float x) {
#ifdef NO_E4M3
    return clamp(x, -448.0f, 448.0f);
#else
    float mag = min(fabs(x), 448.0f);
    uint bits = as_uint(mag) & 0x7F800000u;
    float magic = as_float(max(bits, 0x3C800000u) + 0x0A400000u);
    float sum = mag + magic;
    float rounded = sum - magic;
    return (x < 0.0f) ? -rounded : rounded;
#endif
}

inline float4 e4m3_4(float4 x) {
#ifdef NO_E4M3
    return clamp(x, -448.0f, 448.0f);
#else
    float4 mag = min(fabs(x), (float4)(448.0f));
    uint4 bits = as_uint4(mag) & 0x7F800000u;
    float4 magic = as_float4(max(bits, (uint4)(0x3C800000u)) + 0x0A400000u);
    float4 sum = mag + magic;
    float4 rounded = sum - magic;
    return select(rounded, -rounded, isless(x, (float4)(0.0f)));
#endif
}

inline float8 e4m3_8(float8 x) {
#ifdef NO_E4M3
    return clamp(x, -448.0f, 448.0f);
#else
    float8 mag = min(fabs(x), (float8)(448.0f));
    uint8 bits = as_uint8(mag) & 0x7F800000u;
    float8 magic = as_float8(max(bits, (uint8)(0x3C800000u)) + 0x0A400000u);
    float8 sum = mag + magic;
    float8 rounded = sum - magic;
    return select(rounded, -rounded, isless(x, (float8)(0.0f)));
#endif
}

inline float gate_1(float x) {
    float wide = half_round(x);
    float cl = clamp(wide, -4.0f, 4.0f);
    float lin = fabs(cl) * (-0.055908203125f);
    lin = half_round(lin + 0.447265625f);
    lin = lin * cl;
    lin = half_round(lin + 0.89453125f);
    return half_round(wide * lin);
}

inline float8 gate_8(float8 x) {
    float8 wide = half_round8(x);
    float8 cl = clamp(wide, -4.0f, 4.0f);
    float8 lin = fabs(cl) * (-0.055908203125f);
    lin = half_round8(lin + 0.447265625f);
    lin = lin * cl;
    lin = half_round8(lin + 0.89453125f);
    return half_round8(wide * lin);
}

inline float apply_epi_1(uint epi, float v) {
    if (epi == 2u || epi == 3u) v = gate_1(v);
    if (epi == 1u || epi == 3u) v = e4m3_1(v);
    if (epi == 4u) v = half_round(v);
    return v;
}

inline float4 apply_epi_4(uint epi, float4 v) {
    if (epi == 1u) return e4m3_4(v);
    if (epi == 0u) return v;
    return (float4)(apply_epi_1(epi, v.x), apply_epi_1(epi, v.y),
                    apply_epi_1(epi, v.z), apply_epi_1(epi, v.w));
}

inline float8 apply_epi_8(uint epi, float8 v) {
    if (epi == 2u || epi == 3u) v = gate_8(v);
    if (epi == 1u || epi == 3u) v = e4m3_8(v);
    if (epi == 4u) v = half_round8(v);
    return v;
}

inline uint pack2h(half lo, half hi) {
    return (uint)as_ushort(lo) | ((uint)as_ushort(hi) << 16);
}

inline int8 unpack_e4m3_vnni8(ushort8 raw) {
    uint8 r = convert_uint8(raw);
    uint8 lo = ((r & 0x0080u) << 8)  | ((r & 0x007Fu) << 7);
    uint8 hi = ((r & 0x8000u) << 16) | ((r & 0x7F00u) << 15);
    return as_int8(lo | hi);
}

inline float cosine_rcp_sg16(float h0, float h1) {
    float h0_o = sub_group_shuffle_xor(h0, 8u);
    float h1_o = sub_group_shuffle_xor(h1, 8u);
    float first  = hfma(h0_o, h0_o, hmul(h0, h0));
    float second = hfma(h1_o, h1_o, hmul(h1, h1));
    float partial = hadd(first, second);
    float two  = hadd(partial, sub_group_shuffle_xor(partial, 4u));
    float one0 = hadd(two, sub_group_shuffle_xor(two, 2u));
    float one1 = sub_group_shuffle_xor(one0, 1u);
    float norm = max(hadd(one0, one1), half_round(COSINE_NORM_FLOOR));
    return sub_group_broadcast(half_round(rsqrt(norm)), 0);
}

inline float vit_rcp_sg16(float h0, float h1) {
    float r = hfma(h0, h0, hmul(h1, h1));
    r = hadd(r, sub_group_shuffle_xor(r, 8u));
    r = hadd(r, sub_group_shuffle_xor(r, 4u));
    float pair_even = hadd(r, sub_group_shuffle_xor(r, 2u));
    float pair_odd  = sub_group_shuffle_xor(pair_even, 1u);
    float norm      = max(hadd(pair_even, pair_odd), half_round(COSINE_NORM_FLOOR));
    return sub_group_broadcast(half_round(1.0f / sqrt(norm)), 0);
}

inline half8 window_weight_h8(float8 logit) {
    float8 scaled = half_round8(logit) * 0.044921875f;
    scaled += 1.30078125f;
    float8 affine = clamp(scaled, 1.03125f, 1.5693359375f);
    ushort8 bits = as_ushort8(convert_half8_rte(affine));
    ushort8 exp_bits = (bits << (ushort)5) + (ushort)0x8000;
    return as_half8(exp_bits);
}

inline float vit_weight_1(float logit) {
    float affine = half_round(logit) * 0.08953857421875f;
    affine += 1.708984375f;
    affine = clamp(half_round(affine), 1.439453125f, 1.9775390625f);
    ushort bits = as_ushort(convert_half_rte(affine));
    ushort exp_bits = (ushort)((bits << 4) + 0x4000u);
    return convert_float(as_half(exp_bits));
}

inline float8 sg_reduce_add8(float8 v) {
    return (float8)(
        sub_group_reduce_add(v.s0), sub_group_reduce_add(v.s1),
        sub_group_reduce_add(v.s2), sub_group_reduce_add(v.s3),
        sub_group_reduce_add(v.s4), sub_group_reduce_add(v.s5),
        sub_group_reduce_add(v.s6), sub_group_reduce_add(v.s7));
}

/* ============================================================================
 * 2. Lean Store Helpers (separated: plain/res vs window-reverse -> zero code bloat!)
 * ============================================================================ */

inline void store_tile_plain_res(
    float8 acc, int row0, int col0, int M, int N, int lane,
    global uchar *C_raw, global uchar *Skip_raw, global float *Cos, uint flags)
{
    if (row0 >= M || col0 >= N) return;
    bool has_res = (flags & 0x20000u) != 0u;
    bool skip_h  = (flags & 0x40000u) != 0u;
    uint epi     = (flags >> 8) & 0xFu;
    bool narrow  = (flags & 0x1000u) != 0u;

    if (has_res) {
        float cv = Cos[col0 + lane];
        float8 sk;
        if (skip_h) {
            ushort8 s16;
            intel_sub_group_2d_block_read_16b_8r16x1c((global half *)Skip_raw, N * 2, M, N * 2, (int2)(col0, row0), (ushort *)&s16);
            sk = convert_float8(as_half8(s16));
        } else {
            uint8 s32;
            intel_sub_group_2d_block_read_32b_8r16x1c((global float *)Skip_raw, N * 4, M, N * 4, (int2)(col0, row0), (uint *)&s32);
            sk = as_float8(s32);
        }
        acc = fma(sk, cv, acc);
    }
    if (epi != 0u) acc = apply_epi_8(epi, acc);

    if (narrow) {
        ushort8 o16 = as_ushort8(convert_half8_rte(acc));
        intel_sub_group_2d_block_write_16b_8r16x1c((global half *)C_raw, N * 2, M, N * 2, (int2)(col0, row0), (ushort *)&o16);
    } else {
        uint8 o32 = as_uint8(acc);
        intel_sub_group_2d_block_write_32b_8r16x1c((global float *)C_raw, N * 4, M, N * 4, (int2)(col0, row0), (uint *)&o32);
    }
}

inline void store_tile_rev_res(
    float8 acc, int row0, int col0, int M, int N, int lane,
    global uchar *C_raw, global uchar *Skip_raw, global float *Cos,
    uint flags, int H, int W, int win_cols, int pad_top, int pad_left)
{
    if (row0 >= M || col0 >= N) return;
    int win = row0 / 64;
    int sub_y = (row0 % 64) / 8;
    int wy = (win / win_cols) * 8 + sub_y - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    if (wy < 0 || wy >= H) return;

    bool skip_h = (flags & 0x40000u) != 0u;
    uint epi    = (flags >> 8) & 0xFu;
    bool narrow = (flags & 0x1000u) != 0u;
    int col = col0 + lane;
    float cv = Cos[col];

    if (wx0 >= 0 && wx0 + 8 <= W) {
        size_t base_px = (size_t)wy * (size_t)W + (size_t)wx0;
        float8 sk;
        if (skip_h) {
            ushort8 s16;
            global half *sp = ((global half *)Skip_raw) + base_px * (size_t)N;
            intel_sub_group_2d_block_read_16b_8r16x1c(sp, N * 2, 8, N * 2, (int2)(col0, 0), (ushort *)&s16);
            sk = convert_float8(as_half8(s16));
        } else {
            uint8 s32;
            global float *sp = ((global float *)Skip_raw) + base_px * (size_t)N;
            intel_sub_group_2d_block_read_32b_8r16x1c(sp, N * 4, 8, N * 4, (int2)(col0, 0), (uint *)&s32);
            sk = as_float8(s32);
        }
        acc = fma(sk, cv, acc);
        if (epi != 0u) acc = apply_epi_8(epi, acc);
        if (narrow) {
            ushort8 o16 = as_ushort8(convert_half8_rte(acc));
            global half *dp = ((global half *)C_raw) + base_px * (size_t)N;
            intel_sub_group_2d_block_write_16b_8r16x1c(dp, N * 2, 8, N * 2, (int2)(col0, 0), (ushort *)&o16);
        } else {
            uint8 o32 = as_uint8(acc);
            global float *dp = ((global float *)C_raw) + base_px * (size_t)N;
            intel_sub_group_2d_block_write_32b_8r16x1c(dp, N * 4, 8, N * 4, (int2)(col0, 0), (uint *)&o32);
        }
    } else {
        float v[8] = { acc.s0, acc.s1, acc.s2, acc.s3, acc.s4, acc.s5, acc.s6, acc.s7 };
        #pragma unroll
        for (int t = 0; t < 8; ++t) {
            int x = wx0 + t;
            if (x >= 0 && x < W) {
                size_t idx = ((size_t)wy * (size_t)W + (size_t)x) * (size_t)N + (size_t)col;
                float sk = skip_h ? (float)(((global half *)Skip_raw)[idx]) : ((global float *)Skip_raw)[idx];
                float val = fma(sk, cv, v[t]);
                if (epi != 0u) val = apply_epi_1(epi, val);
                if (narrow) ((global half *)C_raw)[idx] = convert_half_rte(val);
                else        ((global float *)C_raw)[idx] = val;
            }
        }
    }
}

/* ============================================================================
 * 3. FP16 GEMMs (256-GRF): plain/batched, residual, window-reverse residual
 * ============================================================================ */

__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_fp16(
    global half *A,
    global half *B,
    global uchar *C_raw,
    int M, int N, int K,
    int sa, int sb, int sc,
    int lda, int ldb, int ldc,
    int off_a, int off_b, int off_c,
    uint flags, int sg_n_count)
{
    int sg = get_sub_group_id();
    int sg_x = (sg_n_count == 1) ? 0 : (sg & (sg_n_count - 1));
    int sg_y = (sg_n_count == 1) ? sg : (sg / sg_n_count);
    int b = get_group_id(2);
    int wg_m = (get_local_size(0) * get_local_size(1) / 16) / sg_n_count;
    int tile_n = (get_group_id(0) * sg_n_count + sg_x) * 32;
    int tile_m = (get_group_id(1) * wg_m + sg_y) * 32;
    if (tile_m >= M || tile_n >= N) return;

    global half *Ab = A + (size_t)off_a + (size_t)b * (size_t)sa;
    global half *Bb = B + (size_t)off_b + (size_t)b * (size_t)sb;

    float8 acc00 = 0.0f, acc01 = 0.0f;
    float8 acc10 = 0.0f, acc11 = 0.0f;
    float8 acc20 = 0.0f, acc21 = 0.0f;
    float8 acc30 = 0.0f, acc31 = 0.0f;

    int wa = K * 2, pa = lda * 2;
    int wb = N * 2, pb = ldb * 2;
    bool a_2d = (K >= 32) && (((ulong)Ab & 63ul) == 0ul) && ((pa & 15) == 0);
    bool b_2d = (N >= 32) && (((ulong)Bb & 63ul) == 0ul) && ((pb & 15) == 0);

    if (a_2d && b_2d) {
        for (int p = 0; p < 2; ++p) {
            int kp = p * 16;
            if (kp < K) {
                intel_sub_group_2d_block_prefetch_16b_32r16x1c(Ab, wa, M, pa, (int2)(kp, tile_m));
                intel_sub_group_2d_block_prefetch_16b_16r16x2c(Bb, wb, K, pb, (int2)(tile_n, kp));
            }
        }
        for (int k = 0; k < K; k += 16) {
            if (k + 32 < K) {
                intel_sub_group_2d_block_prefetch_16b_32r16x1c(Ab, wa, M, pa, (int2)(k + 32, tile_m));
                intel_sub_group_2d_block_prefetch_16b_16r16x2c(Bb, wb, K, pb, (int2)(tile_n, k + 32));
            }
            ushort8 a0, a1, a2, a3;
            intel_sub_group_2d_block_read_16b_8r16x1c(Ab, wa, M, pa, (int2)(k, tile_m + 0),  (ushort *)&a0);
            intel_sub_group_2d_block_read_16b_8r16x1c(Ab, wa, M, pa, (int2)(k, tile_m + 8),  (ushort *)&a1);
            intel_sub_group_2d_block_read_16b_8r16x1c(Ab, wa, M, pa, (int2)(k, tile_m + 16), (ushort *)&a2);
            intel_sub_group_2d_block_read_16b_8r16x1c(Ab, wa, M, pa, (int2)(k, tile_m + 24), (ushort *)&a3);
            uint8 b0, b1;
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(Bb, wb, K, pb, (int2)(tile_n,      k), (uint *)&b0);
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(Bb, wb, K, pb, (int2)(tile_n + 16, k), (uint *)&b1);

            acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b0), acc00);
            acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b1), acc01);
            acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b0), acc10);
            acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b1), acc11);
            acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b0), acc20);
            acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b1), acc21);
            acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b0), acc30);
            acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b1), acc31);
        }
    } else {
        int lane = get_sub_group_local_id();
        for (int k = 0; k < K; k += 16) {
            short a0v[8], a1v[8], a2v[8], a3v[8];
            #pragma unroll
            for (int r = 0; r < 8; ++r) {
                int r0 = tile_m + r, r1 = tile_m + 8 + r, r2 = tile_m + 16 + r, r3 = tile_m + 24 + r;
                a0v[r] = (r0 < M) ? as_short(Ab[(size_t)r0 * (size_t)lda + k + lane]) : (short)0;
                a1v[r] = (r1 < M) ? as_short(Ab[(size_t)r1 * (size_t)lda + k + lane]) : (short)0;
                a2v[r] = (r2 < M) ? as_short(Ab[(size_t)r2 * (size_t)lda + k + lane]) : (short)0;
                a3v[r] = (r3 < M) ? as_short(Ab[(size_t)r3 * (size_t)lda + k + lane]) : (short)0;
            }
            short8 a0 = (short8)(a0v[0], a0v[1], a0v[2], a0v[3], a0v[4], a0v[5], a0v[6], a0v[7]);
            short8 a1 = (short8)(a1v[0], a1v[1], a1v[2], a1v[3], a1v[4], a1v[5], a1v[6], a1v[7]);
            short8 a2 = (short8)(a2v[0], a2v[1], a2v[2], a2v[3], a2v[4], a2v[5], a2v[6], a2v[7]);
            short8 a3 = (short8)(a3v[0], a3v[1], a3v[2], a3v[3], a3v[4], a3v[5], a3v[6], a3v[7]);
            uint b0v[8], b1v[8];
            int c0 = tile_n + lane, c1 = tile_n + 16 + lane;
            #pragma unroll
            for (int kp = 0; kp < 8; ++kp) {
                int k0 = k + kp * 2, k1 = k0 + 1;
                b0v[kp] = (c0 < N) ? pack2h(Bb[(size_t)k0 * (size_t)ldb + c0], Bb[(size_t)k1 * (size_t)ldb + c0]) : 0u;
                b1v[kp] = (c1 < N) ? pack2h(Bb[(size_t)k0 * (size_t)ldb + c1], Bb[(size_t)k1 * (size_t)ldb + c1]) : 0u;
            }
            int8 b0 = as_int8((uint8)(b0v[0], b0v[1], b0v[2], b0v[3], b0v[4], b0v[5], b0v[6], b0v[7]));
            int8 b1 = as_int8((uint8)(b1v[0], b1v[1], b1v[2], b1v[3], b1v[4], b1v[5], b1v[6], b1v[7]));
            acc00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, b0, acc00);
            acc01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, b1, acc01);
            acc10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, b0, acc10);
            acc11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, b1, acc11);
            acc20 = intel_sub_group_f16_f16_matrix_mad_k16(a2, b0, acc20);
            acc21 = intel_sub_group_f16_f16_matrix_mad_k16(a2, b1, acc21);
            acc30 = intel_sub_group_f16_f16_matrix_mad_k16(a3, b0, acc30);
            acc31 = intel_sub_group_f16_f16_matrix_mad_k16(a3, b1, acc31);
        }
    }

    uint epi = (flags >> 8) & 0xFu;
    bool narrow = (flags & 0x1000u) != 0u;
    bool compact = (flags & 0x10000u) != 0u;
    if (epi != 0u) {
        acc00 = apply_epi_8(epi, acc00); acc01 = apply_epi_8(epi, acc01);
        acc10 = apply_epi_8(epi, acc10); acc11 = apply_epi_8(epi, acc11);
        acc20 = apply_epi_8(epi, acc20); acc21 = apply_epi_8(epi, acc21);
        acc30 = apply_epi_8(epi, acc30); acc31 = apply_epi_8(epi, acc31);
    }

    int lane = get_sub_group_local_id();
    if (narrow) {
        global half *Cb = ((global half *)C_raw) + (size_t)off_c + (size_t)b * (size_t)sc;
        int wc = N * 2, pc = ldc * 2;
        if (!compact && (N >= 32) && (((ulong)Cb & 63ul) == 0ul) && ((pc & 15) == 0) && (tile_n + 32 <= N)) {
            ushort8 h;
            #define STH2D(acc, rm, cn) do { \
                if (tile_m + (rm) < M) { \
                    h = as_ushort8(convert_half8_rte(acc)); \
                    intel_sub_group_2d_block_write_16b_8r16x1c(Cb, wc, M, pc, (int2)(tile_n + (cn), tile_m + (rm)), (ushort *)&h); \
                } \
            } while (0)
            STH2D(acc00, 0, 0); STH2D(acc01, 0, 16); STH2D(acc10, 8, 0); STH2D(acc11, 8, 16);
            STH2D(acc20, 16, 0); STH2D(acc21, 16, 16); STH2D(acc30, 24, 0); STH2D(acc31, 24, 16);
            #undef STH2D
        } else {
            #define STH(acc, rm, cn) do { \
                int col = tile_n + (cn) + lane; \
                if (col < N) { \
                    half8 hv = convert_half8_rte(acc); \
                    half v[8] = { hv.s0, hv.s1, hv.s2, hv.s3, hv.s4, hv.s5, hv.s6, hv.s7 }; \
                    for (int r = 0; r < 8; ++r) { int row = tile_m + (rm) + r; if (row < M) Cb[(size_t)row * (size_t)ldc + col] = v[r]; } \
                } \
            } while (0)
            STH(acc00, 0, 0); STH(acc01, 0, 16); STH(acc10, 8, 0); STH(acc11, 8, 16);
            STH(acc20, 16, 0); STH(acc21, 16, 16); STH(acc30, 24, 0); STH(acc31, 24, 16);
            #undef STH
        }
    } else {
        global float *Cb = ((global float *)C_raw) + (size_t)off_c + (size_t)b * (size_t)sc;
        int out_n = compact ? 4 : N;
        int wc = N * 4, pc = ldc * 4;
        if (!compact && (N >= 16) && (((ulong)Cb & 63ul) == 0ul) && ((pc & 15) == 0) && (tile_n + 32 <= N)) {
            uint8 u;
            #define STF2D(acc, rm, cn) do { \
                if (tile_m + (rm) < M) { \
                    u = as_uint8(acc); \
                    intel_sub_group_2d_block_write_32b_8r16x1c(Cb, wc, M, pc, (int2)(tile_n + (cn), tile_m + (rm)), (uint *)&u); \
                } \
            } while (0)
            STF2D(acc00, 0, 0); STF2D(acc01, 0, 16); STF2D(acc10, 8, 0); STF2D(acc11, 8, 16);
            STF2D(acc20, 16, 0); STF2D(acc21, 16, 16); STF2D(acc30, 24, 0); STF2D(acc31, 24, 16);
            #undef STF2D
        } else {
            #define STF(acc, rm, cn) do { \
                int col = tile_n + (cn) + lane; \
                if (col < out_n) { \
                    float v[8] = { (acc).s0, (acc).s1, (acc).s2, (acc).s3, (acc).s4, (acc).s5, (acc).s6, (acc).s7 }; \
                    for (int r = 0; r < 8; ++r) { int row = tile_m + (rm) + r; if (row < M) Cb[(size_t)row * (size_t)ldc + col] = v[r]; } \
                } \
            } while (0)
            STF(acc00, 0, 0); STF(acc01, 0, 16); STF(acc10, 8, 0); STF(acc11, 8, 16);
            STF(acc20, 16, 0); STF(acc21, 16, 16); STF(acc30, 24, 0); STF(acc31, 24, 16);
            #undef STF
        }
    }
}

__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_residual_fp16(
    global half *A, global half *B, global uchar *C_raw, global uchar *Skip_raw, global float *Cos,
    int M, int N, int K, uint flags, int sg_n_count)
{
    int sg = get_sub_group_id();
    int sg_x = (sg_n_count == 1) ? 0 : (sg & (sg_n_count - 1));
    int sg_y = (sg_n_count == 1) ? sg : (sg / sg_n_count);
    int wg_m = (get_local_size(0) * get_local_size(1) / 16) / sg_n_count;
    int tile_n = (get_group_id(0) * sg_n_count + sg_x) * 32;
    int tile_m = (get_group_id(1) * wg_m + sg_y) * 32;
    if (tile_m >= M || tile_n >= N) return;

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;
    float8 acc20 = 0.0f, acc21 = 0.0f, acc30 = 0.0f, acc31 = 0.0f;
    int wa = K * 2, wb = N * 2;
    for (int p = 0; p < 2; ++p) {
        int kp = p * 16;
        if (kp < K) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(kp, tile_m));
            intel_sub_group_2d_block_prefetch_16b_16r16x2c(B, wb, K, wb, (int2)(tile_n, kp));
        }
    }
    for (int k = 0; k < K; k += 16) {
        if (k + 32 < K) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(k + 32, tile_m));
            intel_sub_group_2d_block_prefetch_16b_16r16x2c(B, wb, K, wb, (int2)(tile_n, k + 32));
        }
        ushort8 a0, a1, a2, a3;
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 0),  (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 8),  (ushort *)&a1);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 16), (ushort *)&a2);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 24), (ushort *)&a3);
        uint8 b0, b1;
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(B, wb, K, wb, (int2)(tile_n,      k), (uint *)&b0);
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(B, wb, K, wb, (int2)(tile_n + 16, k), (uint *)&b1);

        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b0), acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b1), acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b0), acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b1), acc11);
        acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b0), acc20);
        acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b1), acc21);
        acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b0), acc30);
        acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b1), acc31);
    }
    int lane = get_sub_group_local_id();
    store_tile_plain_res(acc00, tile_m + 0,  tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc01, tile_m + 0,  tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc10, tile_m + 8,  tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc11, tile_m + 8,  tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc20, tile_m + 16, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc21, tile_m + 16, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc30, tile_m + 24, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc31, tile_m + 24, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
}

__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_residual_rev_fp16(
    global half *A, global half *B, global uchar *C_raw, global uchar *Skip_raw, global float *Cos,
    int M, int N, int K, uint flags,
    int H, int W, int win_cols, int pad_top, int pad_left, int sg_n_count)
{
    int sg = get_sub_group_id();
    int sg_x = (sg_n_count == 1) ? 0 : (sg & (sg_n_count - 1));
    int sg_y = (sg_n_count == 1) ? sg : (sg / sg_n_count);
    int wg_m = (get_local_size(0) * get_local_size(1) / 16) / sg_n_count;
    int tile_n = (get_group_id(0) * sg_n_count + sg_x) * 32;
    int tile_m = (get_group_id(1) * wg_m + sg_y) * 32;
    if (tile_m >= M || tile_n >= N) return;

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;
    float8 acc20 = 0.0f, acc21 = 0.0f, acc30 = 0.0f, acc31 = 0.0f;
    int wa = K * 2, wb = N * 2;
    for (int p = 0; p < 2; ++p) {
        int kp = p * 16;
        if (kp < K) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(kp, tile_m));
            intel_sub_group_2d_block_prefetch_16b_16r16x2c(B, wb, K, wb, (int2)(tile_n, kp));
        }
    }
    for (int k = 0; k < K; k += 16) {
        if (k + 32 < K) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(k + 32, tile_m));
            intel_sub_group_2d_block_prefetch_16b_16r16x2c(B, wb, K, wb, (int2)(tile_n, k + 32));
        }
        ushort8 a0, a1, a2, a3;
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 0),  (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 8),  (ushort *)&a1);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 16), (ushort *)&a2);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 24), (ushort *)&a3);
        uint8 b0, b1;
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(B, wb, K, wb, (int2)(tile_n,      k), (uint *)&b0);
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(B, wb, K, wb, (int2)(tile_n + 16, k), (uint *)&b1);

        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b0), acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b1), acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b0), acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b1), acc11);
        acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b0), acc20);
        acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b1), acc21);
        acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b0), acc30);
        acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b1), acc31);
    }
    int lane = get_sub_group_local_id();
    store_tile_rev_res(acc00, tile_m + 0,  tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc01, tile_m + 0,  tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc10, tile_m + 8,  tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc11, tile_m + 8,  tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc20, tile_m + 16, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc21, tile_m + 16, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc30, tile_m + 24, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc31, tile_m + 24, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
}

/* ============================================================================
 * 4. Pre-VNNI E4M3 Weight GEMMs (256-GRF): plain/res/Split-K AND window-reverse
 * ============================================================================ */

__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_e4m3(
    global half *A, global ushort *B_vnni, global uchar *C_raw, global uchar *Skip_raw, global float *Cos,
    int M, int N, int K, uint flags, int sg_n_count, int SK)
{
    int sg = get_sub_group_id();
    int sg_x = (sg_n_count == 1) ? 0 : (sg & (sg_n_count - 1));
    int sg_y = (sg_n_count == 1) ? sg : (sg / sg_n_count);
    int wg_m = (get_local_size(0) * get_local_size(1) / 16) / sg_n_count;
    int tile_n = (get_group_id(0) * sg_n_count + sg_x) * 32;
    int tile_m = (get_group_id(1) * wg_m + sg_y) * 32;
    int sk = get_group_id(2);
    if (tile_m >= M || tile_n >= N) return;

    int k_per = ((K / SK) + 15) & ~15;
    int k0 = sk * k_per;
    int k1 = min(k0 + k_per, K);

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;
    float8 acc20 = 0.0f, acc21 = 0.0f, acc30 = 0.0f, acc31 = 0.0f;
    int wa = K * 2, wb = N * 2, kh = K >> 1;
    for (int p = 0; p < 2; ++p) {
        int kp = k0 + p * 16;
        if (kp < k1) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(kp, tile_m));
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(tile_n, kp >> 1));
        }
    }
    for (int k = k0; k < k1; k += 16) {
        if (k + 32 < k1) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(k + 32, tile_m));
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(tile_n, (k + 32) >> 1));
        }
        ushort8 a0, a1, a2, a3;
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 0),  (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 8),  (ushort *)&a1);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 16), (ushort *)&a2);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 24), (ushort *)&a3);
        ushort16 braw;
        intel_sub_group_2d_block_read_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(tile_n, k >> 1), (ushort *)&braw);
        int8 b0 = unpack_e4m3_vnni8(braw.lo);
        int8 b1 = unpack_e4m3_vnni8(braw.hi);

        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc11);
        acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), b0, acc20);
        acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), b1, acc21);
        acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), b0, acc30);
        acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), b1, acc31);
    }

    acc00 *= 256.0f; acc01 *= 256.0f; acc10 *= 256.0f; acc11 *= 256.0f;
    acc20 *= 256.0f; acc21 *= 256.0f; acc30 *= 256.0f; acc31 *= 256.0f;

    if (SK > 1) {
        global float *dst = ((global float *)C_raw) + (size_t)sk * (size_t)M * (size_t)N;
        int wc = N * 4;
        uint8 u;
        #define STPK(acc, rm, cn) do { \
            if (tile_m + (rm) < M) { \
                u = as_uint8(acc); \
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(tile_n + (cn), tile_m + (rm)), (uint *)&u); \
            } \
        } while (0)
        STPK(acc00, 0, 0); STPK(acc01, 0, 16); STPK(acc10, 8, 0); STPK(acc11, 8, 16);
        STPK(acc20, 16, 0); STPK(acc21, 16, 16); STPK(acc30, 24, 0); STPK(acc31, 24, 16);
        #undef STPK
        return;
    }

    int lane = get_sub_group_local_id();
    store_tile_plain_res(acc00, tile_m + 0,  tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc01, tile_m + 0,  tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc10, tile_m + 8,  tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc11, tile_m + 8,  tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc20, tile_m + 16, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc21, tile_m + 16, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc30, tile_m + 24, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc31, tile_m + 24, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
}

__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_e4m3_rev(
    global half *A, global ushort *B_vnni, global uchar *C_raw, global uchar *Skip_raw, global float *Cos,
    int M, int N, int K, uint flags,
    int H, int W, int win_cols, int pad_top, int pad_left, int sg_n_count)
{
    int sg = get_sub_group_id();
    int sg_x = (sg_n_count == 1) ? 0 : (sg & (sg_n_count - 1));
    int sg_y = (sg_n_count == 1) ? sg : (sg / sg_n_count);
    int wg_m = (get_local_size(0) * get_local_size(1) / 16) / sg_n_count;
    int tile_n = (get_group_id(0) * sg_n_count + sg_x) * 32;
    int tile_m = (get_group_id(1) * wg_m + sg_y) * 32;
    if (tile_m >= M || tile_n >= N) return;

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;
    float8 acc20 = 0.0f, acc21 = 0.0f, acc30 = 0.0f, acc31 = 0.0f;
    int wa = K * 2, wb = N * 2, kh = K >> 1;
    for (int p = 0; p < 2; ++p) {
        int kp = p * 16;
        if (kp < K) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(kp, tile_m));
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(tile_n, kp >> 1));
        }
    }
    for (int k = 0; k < K; k += 16) {
        if (k + 32 < K) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(k + 32, tile_m));
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(tile_n, (k + 32) >> 1));
        }
        ushort8 a0, a1, a2, a3;
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 0),  (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 8),  (ushort *)&a1);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 16), (ushort *)&a2);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 24), (ushort *)&a3);
        ushort16 braw;
        intel_sub_group_2d_block_read_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(tile_n, k >> 1), (ushort *)&braw);
        int8 b0 = unpack_e4m3_vnni8(braw.lo);
        int8 b1 = unpack_e4m3_vnni8(braw.hi);

        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc11);
        acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), b0, acc20);
        acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), b1, acc21);
        acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), b0, acc30);
        acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), b1, acc31);
    }

    acc00 *= 256.0f; acc01 *= 256.0f; acc10 *= 256.0f; acc11 *= 256.0f;
    acc20 *= 256.0f; acc21 *= 256.0f; acc30 *= 256.0f; acc31 *= 256.0f;

    int lane = get_sub_group_local_id();
    store_tile_rev_res(acc00, tile_m + 0,  tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc01, tile_m + 0,  tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc10, tile_m + 8,  tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc11, tile_m + 8,  tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc20, tile_m + 16, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc21, tile_m + 16, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc30, tile_m + 24, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
    store_tile_rev_res(acc31, tile_m + 24, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
}

/* Vectorized float4 Split-K reduction + residual + epilogue! */
kernel void splitk_reduce(
    global float4 *Partials,
    global uchar *C_raw,
    global uchar *Skip_raw,
    global float4 *Cos4,
    int M, int N4, int SK, uint flags)
{
    int idx = get_global_id(0);
    int total4 = M * N4;
    if (idx >= total4) return;
    float4 sum = Partials[idx];
    for (int s = 1; s < SK; ++s) sum += Partials[(size_t)s * (size_t)total4 + (size_t)idx];
    bool has_res = (flags & 0x20000u) != 0u;
    bool skip_h  = (flags & 0x40000u) != 0u;
    uint epi     = (flags >> 8) & 0xFu;
    bool narrow  = (flags & 0x1000u) != 0u;
    if (has_res) {
        float4 sk = skip_h ? convert_float4(((global half4 *)Skip_raw)[idx]) : ((global float4 *)Skip_raw)[idx];
        sum = fma(sk, Cos4[idx % N4], sum);
    }
    if (epi != 0u) sum = apply_epi_4(epi, sum);
    if (narrow) ((global half4 *)C_raw)[idx] = convert_half4_rte(sum);
    else        ((global float4 *)C_raw)[idx] = sum;
}

/* ============================================================================
 * 5. HIGH-REUSE 32x32-TILE FUSED QKV PROJECTION (4x weight reuse vs 8x32!)
 *    Each SG16 owns 32 rows (4 strips of 8 pixels) x 32 cols (= 1 exact head)!
 *    Dedicated kernels for FP16 window-gather, E4M3 window-gather, and E4M3 ViT!
 * ============================================================================ */

inline void qkv_epilogue_strip(
    float8 acc0, float8 acc1,
    int row0, int col0, int M, int channels, int heads, int tokens,
    global half *Q, global half *K_out, global half *V, global float *Scale,
    int is_vit)
{
    if (row0 >= M) return;
    int lane = get_sub_group_local_id();
    int part = col0 / channels;
    int head = (col0 % channels) / 32;
    global half *dst = (part == 0) ? Q : ((part == 1) ? K_out : V);

    half8 out0, out1;
    if (part < 2) {
        float sc = (part == 0) ? half_round(Scale[head]) : 1.0f;
        float8 h0v = half_round8(acc0);
        float8 h1v = half_round8(acc1);
        float a0[8] = { h0v.s0, h0v.s1, h0v.s2, h0v.s3, h0v.s4, h0v.s5, h0v.s6, h0v.s7 };
        float a1[8] = { h1v.s0, h1v.s1, h1v.s2, h1v.s3, h1v.s4, h1v.s5, h1v.s6, h1v.s7 };
        float rcp[8];
        #pragma unroll
        for (int r = 0; r < 8; ++r)
            rcp[r] = is_vit ? vit_rcp_sg16(a0[r], a1[r]) : cosine_rcp_sg16(a0[r], a1[r]);
        float8 rv = (float8)(rcp[0], rcp[1], rcp[2], rcp[3], rcp[4], rcp[5], rcp[6], rcp[7]);
        float8 q0 = half_round8(h0v * rv), q1 = half_round8(h1v * rv);
        if (part == 0) {
            if (is_vit) { q0 = half_round8(q0 * VIT_ROOT); q1 = half_round8(q1 * VIT_ROOT); }
            q0 = half_round8(q0 * sc);
            q1 = half_round8(q1 * sc);
        }
        out0 = convert_half8_rte(e4m3_8(q0));
        out1 = convert_half8_rte(e4m3_8(q1));
    } else {
        out0 = convert_half8_rte(e4m3_8(acc0));
        out1 = convert_half8_rte(e4m3_8(acc1));
    }

    int win = row0 / tokens;
    int tok0 = row0 % tokens;
    if (tok0 + 8 <= tokens && row0 + 8 <= M) {
        size_t base_row = ((size_t)win * (size_t)heads + (size_t)head) * (size_t)tokens + (size_t)tok0;
        global half *dp = dst + base_row * 32u;
        ushort8 u0 = as_ushort8(out0), u1 = as_ushort8(out1);
        intel_sub_group_2d_block_write_16b_8r16x1c(dp, 64, 8, 64, (int2)(0,  0), (ushort *)&u0);
        intel_sub_group_2d_block_write_16b_8r16x1c(dp, 64, 8, 64, (int2)(16, 0), (ushort *)&u1);
    } else {
        half a0[8] = { out0.s0, out0.s1, out0.s2, out0.s3, out0.s4, out0.s5, out0.s6, out0.s7 };
        half a1[8] = { out1.s0, out1.s1, out1.s2, out1.s3, out1.s4, out1.s5, out1.s6, out1.s7 };
        for (int r = 0; r < 8; ++r) {
            int rr = row0 + r;
            if (rr < M) {
                int w = rr / tokens, t = rr % tokens;
                size_t at = (((size_t)w * (size_t)heads + (size_t)head) * (size_t)tokens + (size_t)t) * 32u;
                dst[at + lane]      = a0[r];
                dst[at + 16 + lane] = a1[r];
            }
        }
    }
}

/* Helper to load one 8x16 window-gathered A-strip (fast 2D-block if interior, bounds-checked if border) */
inline short8 load_win_strip_a(
    global half *Img, int wy, int wx0, bool interior, global half *strip_ptr,
    int H, int W, int channels, int k, int lane)
{
    if (interior) {
        ushort8 a_u;
        intel_sub_group_2d_block_read_16b_8r16x1c(strip_ptr, channels * 2, 8, channels * 2, (int2)(k, 0), (ushort *)&a_u);
        return as_short8(a_u);
    }
    if (wy >= 0 && wy < H) {
        half av[8];
        #pragma unroll
        for (int t = 0; t < 8; ++t) {
            int x = wx0 + t;
            av[t] = (x >= 0 && x < W) ? Img[((size_t)wy * (size_t)W + (size_t)x) * (size_t)channels + (size_t)(k + lane)] : (half)0.0f;
        }
        return as_short8((half8)(av[0], av[1], av[2], av[3], av[4], av[5], av[6], av[7]));
    }
    return (short8)(0);
}

/* 5a. Bottleneck ViT QKV (E4M3 weights, 32x32 per SG16 -> 4x weight reuse!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_qkv_vit_e4m3(
    global half *A, global ushort *B_vnni,
    global half *Q, global half *K_out, global half *V, global float *Scale,
    int M, int channels, int heads, int tokens, int sg_n_count)
{
    int sg = get_sub_group_id();
    int sg_x = (sg_n_count == 1) ? 0 : (sg & (sg_n_count - 1));
    int sg_y = (sg_n_count == 1) ? sg : (sg / sg_n_count);
    int wg_m = (get_local_size(0) * get_local_size(1) / 16) / sg_n_count;
    int col0 = (get_group_id(0) * sg_n_count + sg_x) * 32;
    int row0 = (get_group_id(1) * wg_m + sg_y) * 32;
    int N = channels * 3;
    if (row0 >= M || col0 >= N) return;

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;
    float8 acc20 = 0.0f, acc21 = 0.0f, acc30 = 0.0f, acc31 = 0.0f;
    int wa = channels * 2, wb = N * 2, kh = channels >> 1;

    for (int p = 0; p < 2; ++p) {
        int kp = p * 16;
        if (kp < channels) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(kp, row0));
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, kp >> 1));
        }
    }
    for (int k = 0; k < channels; k += 16) {
        if (k + 32 < channels) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(k + 32, row0));
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, (k + 32) >> 1));
        }
        ushort8 a0, a1, a2, a3;
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 0),  (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 8),  (ushort *)&a1);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 16), (ushort *)&a2);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 24), (ushort *)&a3);
        ushort16 braw;
        intel_sub_group_2d_block_read_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, k >> 1), (ushort *)&braw);
        int8 b0 = unpack_e4m3_vnni8(braw.lo);
        int8 b1 = unpack_e4m3_vnni8(braw.hi);

        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc11);
        acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), b0, acc20);
        acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), b1, acc21);
        acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), b0, acc30);
        acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), b1, acc31);
    }

    acc00 *= 256.0f; acc01 *= 256.0f; acc10 *= 256.0f; acc11 *= 256.0f;
    acc20 *= 256.0f; acc21 *= 256.0f; acc30 *= 256.0f; acc31 *= 256.0f;

    qkv_epilogue_strip(acc00, acc01, row0 + 0,  col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
    qkv_epilogue_strip(acc10, acc11, row0 + 8,  col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
    qkv_epilogue_strip(acc20, acc21, row0 + 16, col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
    qkv_epilogue_strip(acc30, acc31, row0 + 24, col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
}

/* 5b. Window-Gathered FP16 QKV (C=64, 128, 256; 16x32 per SG16, WG=(8x2) -> zero spills, 3x faster!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_qkv_win_fp16(
    global half *Img, global half *W_qkv,
    global half *Q, global half *K_out, global half *V, global float *Scale,
    int M, int channels, int heads, int H, int W, int win_cols, int pad_top, int pad_left, int sg_n_count)
{
    int sg = get_sub_group_id();
    int sg_x = (sg_n_count == 1) ? 0 : (sg & (sg_n_count - 1));
    int sg_y = (sg_n_count == 1) ? sg : (sg / sg_n_count);
    int wg_m = (get_local_size(0) * get_local_size(1) / 16) / sg_n_count;
    int col0 = (get_group_id(0) * sg_n_count + sg_x) * 32;
    int row0 = (get_group_id(1) * wg_m + sg_y) * 16;
    int N = channels * 3;
    if (row0 >= M || col0 >= N) return;

    int win = row0 / 64;
    int sub_y0 = (row0 % 64) / 8;
    int wy0 = (win / win_cols) * 8 + sub_y0 - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;

    bool all_interior = (wy0 >= 0 && wy0 + 2 <= H && wx0 >= 0 && wx0 + 8 <= W);
    int wa = channels * 2, wb = N * 2;
    int lane = get_sub_group_local_id();

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;

    if (all_interior) {
        size_t row_stride = (size_t)W * (size_t)channels;
        global half *p0 = Img + ((size_t)wy0 * (size_t)W + (size_t)wx0) * (size_t)channels;
        global half *p1 = p0 + row_stride;

        for (int k = 0; k < channels; k += 16) {
            if (k + 32 < channels)
                intel_sub_group_2d_block_prefetch_16b_16r16x2c(W_qkv, wb, channels, wb, (int2)(col0, k + 32));
            ushort8 a0, a1;
            intel_sub_group_2d_block_read_16b_8r16x1c(p0, wa, 8, wa, (int2)(k, 0), (ushort *)&a0);
            intel_sub_group_2d_block_read_16b_8r16x1c(p1, wa, 8, wa, (int2)(k, 0), (ushort *)&a1);
            uint8 b0, b1;
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, wb, channels, wb, (int2)(col0,      k), (uint *)&b0);
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, wb, channels, wb, (int2)(col0 + 16, k), (uint *)&b1);

            acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b0), acc00);
            acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b1), acc01);
            acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b0), acc10);
            acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b1), acc11);
        }
    } else {
        for (int k = 0; k < channels; k += 16) {
            short8 a0 = load_win_strip_a(Img, wy0 + 0, wx0, false, Img, H, W, channels, k, lane);
            short8 a1 = load_win_strip_a(Img, wy0 + 1, wx0, false, Img, H, W, channels, k, lane);
            uint8 b0, b1;
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, wb, channels, wb, (int2)(col0,      k), (uint *)&b0);
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, wb, channels, wb, (int2)(col0 + 16, k), (uint *)&b1);

            acc00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(b0), acc00);
            acc01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(b1), acc01);
            acc10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(b0), acc10);
            acc11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(b1), acc11);
        }
    }

    qkv_epilogue_strip(acc00, acc01, row0 + 0, col0, M, channels, heads, 64, Q, K_out, V, Scale, 0);
    qkv_epilogue_strip(acc10, acc11, row0 + 8, col0, M, channels, heads, 64, Q, K_out, V, Scale, 0);
}

/* 5c. Window-Gathered E4M3 QKV (C=512 Split blocks; 32x32 per SG16 -> 4x weight reuse!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_qkv_win_e4m3(
    global half *Img, global ushort *B_vnni,
    global half *Q, global half *K_out, global half *V, global float *Scale,
    int M, int channels, int heads, int H, int W, int win_cols, int pad_top, int pad_left, int sg_n_count)
{
    int sg = get_sub_group_id();
    int sg_x = (sg_n_count == 1) ? 0 : (sg & (sg_n_count - 1));
    int sg_y = (sg_n_count == 1) ? sg : (sg / sg_n_count);
    int wg_m = (get_local_size(0) * get_local_size(1) / 16) / sg_n_count;
    int col0 = (get_group_id(0) * sg_n_count + sg_x) * 32;
    int row0 = (get_group_id(1) * wg_m + sg_y) * 32;
    int N = channels * 3;
    if (row0 >= M || col0 >= N) return;

    int win = row0 / 64;
    int sub_y0 = (row0 % 64) / 8;
    int wy0 = (win / win_cols) * 8 + sub_y0 - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    bool all_interior = (wy0 >= 0 && wy0 + 4 <= H && wx0 >= 0 && wx0 + 8 <= W);
    int wa = channels * 2, wb = N * 2, kh = channels >> 1;
    int lane = get_sub_group_local_id();

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;
    float8 acc20 = 0.0f, acc21 = 0.0f, acc30 = 0.0f, acc31 = 0.0f;

    if (all_interior) {
        size_t row_stride = (size_t)W * (size_t)channels;
        global half *p0 = Img + ((size_t)wy0 * (size_t)W + (size_t)wx0) * (size_t)channels;
        global half *p1 = p0 + row_stride;
        global half *p2 = p1 + row_stride;
        global half *p3 = p2 + row_stride;

        for (int p = 0; p < 2; ++p) {
            int kp = p * 16;
            if (kp < channels)
                intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, kp >> 1));
        }
        for (int k = 0; k < channels; k += 16) {
            if (k + 32 < channels)
                intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, (k + 32) >> 1));
            ushort8 a0, a1, a2, a3;
            intel_sub_group_2d_block_read_16b_8r16x1c(p0, wa, 8, wa, (int2)(k, 0), (ushort *)&a0);
            intel_sub_group_2d_block_read_16b_8r16x1c(p1, wa, 8, wa, (int2)(k, 0), (ushort *)&a1);
            intel_sub_group_2d_block_read_16b_8r16x1c(p2, wa, 8, wa, (int2)(k, 0), (ushort *)&a2);
            intel_sub_group_2d_block_read_16b_8r16x1c(p3, wa, 8, wa, (int2)(k, 0), (ushort *)&a3);
            ushort16 braw;
            intel_sub_group_2d_block_read_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, k >> 1), (ushort *)&braw);
            int8 b0 = unpack_e4m3_vnni8(braw.lo);
            int8 b1 = unpack_e4m3_vnni8(braw.hi);

            acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc00);
            acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc01);
            acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc10);
            acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc11);
            acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), b0, acc20);
            acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), b1, acc21);
            acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), b0, acc30);
            acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), b1, acc31);
        }
    } else {
        for (int k = 0; k < channels; k += 16) {
            short8 a0 = load_win_strip_a(Img, wy0 + 0, wx0, false, Img, H, W, channels, k, lane);
            short8 a1 = load_win_strip_a(Img, wy0 + 1, wx0, false, Img, H, W, channels, k, lane);
            short8 a2 = load_win_strip_a(Img, wy0 + 2, wx0, false, Img, H, W, channels, k, lane);
            short8 a3 = load_win_strip_a(Img, wy0 + 3, wx0, false, Img, H, W, channels, k, lane);
            ushort16 braw;
            intel_sub_group_2d_block_read_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, k >> 1), (ushort *)&braw);
            int8 b0 = unpack_e4m3_vnni8(braw.lo);
            int8 b1 = unpack_e4m3_vnni8(braw.hi);

            acc00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, b0, acc00);
            acc01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, b1, acc01);
            acc10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, b0, acc10);
            acc11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, b1, acc11);
            acc20 = intel_sub_group_f16_f16_matrix_mad_k16(a2, b0, acc20);
            acc21 = intel_sub_group_f16_f16_matrix_mad_k16(a2, b1, acc21);
            acc30 = intel_sub_group_f16_f16_matrix_mad_k16(a3, b0, acc30);
            acc31 = intel_sub_group_f16_f16_matrix_mad_k16(a3, b1, acc31);
        }
    }

    acc00 *= 256.0f; acc01 *= 256.0f; acc10 *= 256.0f; acc11 *= 256.0f;
    acc20 *= 256.0f; acc21 *= 256.0f; acc30 *= 256.0f; acc31 *= 256.0f;

    qkv_epilogue_strip(acc00, acc01, row0 + 0,  col0, M, channels, heads, 64, Q, K_out, V, Scale, 0);
    qkv_epilogue_strip(acc10, acc11, row0 + 8,  col0, M, channels, heads, 64, Q, K_out, V, Scale, 0);
    qkv_epilogue_strip(acc20, acc21, row0 + 16, col0, M, channels, heads, 64, Q, K_out, V, Scale, 0);
    qkv_epilogue_strip(acc30, acc31, row0 + 24, col0, M, channels, heads, 64, Q, K_out, V, Scale, 0);
}

/* ============================================================================
 * 6. Fused FFN Kernels (256-GRF, ZERO SLM, lean specialized epilogues!)
 * ============================================================================ */

__attribute__((intel_reqd_sub_group_size(16)))
kernel void ffn_fused_c32(
    global half *X, global half *W1, global half *W2,
    global uchar *Skip_raw, global float *Cos, global float *Out_f32,
    int M, int skip_half)
{
    int sg = get_sub_group_id();
    int tile_m = (get_group_id(0) * 8 + sg) * 32;
    if (tile_m >= M) return;

    int wx = 64, ww1 = 256, ww2 = 64;
    ushort8 x00, x01, x10, x11, x20, x21, x30, x31;
    intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(0,  tile_m + 0),  (ushort *)&x00);
    intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(16, tile_m + 0),  (ushort *)&x01);
    intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(0,  tile_m + 8),  (ushort *)&x10);
    intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(16, tile_m + 8),  (ushort *)&x11);
    intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(0,  tile_m + 16), (ushort *)&x20);
    intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(16, tile_m + 16), (ushort *)&x21);
    intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(0,  tile_m + 24), (ushort *)&x30);
    intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(16, tile_m + 24), (ushort *)&x31);

    float8 out00 = 0.0f, out01 = 0.0f, out10 = 0.0f, out11 = 0.0f;
    float8 out20 = 0.0f, out21 = 0.0f, out30 = 0.0f, out31 = 0.0f;

    #pragma unroll
    for (int hc = 0; hc < 128; hc += 16) {
        uint8 w1_k0, w1_k1;
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1, ww1, 32, ww1, (int2)(hc, 0),  (uint *)&w1_k0);
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1, ww1, 32, ww1, (int2)(hc, 16), (uint *)&w1_k1);

        float8 h0 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x00), as_int8(w1_k0), (float8)(0.0f));
        h0        = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x01), as_int8(w1_k1), h0);
        float8 h1 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x10), as_int8(w1_k0), (float8)(0.0f));
        h1        = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x11), as_int8(w1_k1), h1);
        float8 h2 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x20), as_int8(w1_k0), (float8)(0.0f));
        h2        = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x21), as_int8(w1_k1), h2);
        float8 h3 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x30), as_int8(w1_k0), (float8)(0.0f));
        h3        = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x31), as_int8(w1_k1), h3);

        short8 a0 = as_short8(convert_half8_rte(e4m3_8(gate_8(h0))));
        short8 a1 = as_short8(convert_half8_rte(e4m3_8(gate_8(h1))));
        short8 a2 = as_short8(convert_half8_rte(e4m3_8(gate_8(h2))));
        short8 a3 = as_short8(convert_half8_rte(e4m3_8(gate_8(h3))));

        uint8 w2_c0, w2_c1;
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W2, ww2, 128, ww2, (int2)(0,  hc), (uint *)&w2_c0);
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W2, ww2, 128, ww2, (int2)(16, hc), (uint *)&w2_c1);

        out00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c0), out00);
        out01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c1), out01);
        out10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c0), out10);
        out11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c1), out11);
        out20 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c0), out20);
        out21 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c1), out21);
        out30 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c0), out30);
        out31 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c1), out31);
    }

    int lane = get_sub_group_local_id();
    float c0 = Cos[lane], c1 = Cos[16 + lane];
    if (skip_half == 2) {
        /* skip == X: ZERO memory traffic, reuse x00..x31 already hot in registers! */
        out00 = fma(convert_float8(as_half8(x00)), c0, out00); out01 = fma(convert_float8(as_half8(x01)), c1, out01);
        out10 = fma(convert_float8(as_half8(x10)), c0, out10); out11 = fma(convert_float8(as_half8(x11)), c1, out11);
        out20 = fma(convert_float8(as_half8(x20)), c0, out20); out21 = fma(convert_float8(as_half8(x21)), c1, out21);
        out30 = fma(convert_float8(as_half8(x30)), c0, out30); out31 = fma(convert_float8(as_half8(x31)), c1, out31);
    } else if (skip_half == 1) {
        ushort8 s00, s01, s10, s11, s20, s21, s30, s31;
        intel_sub_group_2d_block_read_16b_8r16x1c((global half *)Skip_raw, wx, M, wx, (int2)(0,  tile_m + 0),  (ushort *)&s00);
        intel_sub_group_2d_block_read_16b_8r16x1c((global half *)Skip_raw, wx, M, wx, (int2)(16, tile_m + 0),  (ushort *)&s01);
        intel_sub_group_2d_block_read_16b_8r16x1c((global half *)Skip_raw, wx, M, wx, (int2)(0,  tile_m + 8),  (ushort *)&s10);
        intel_sub_group_2d_block_read_16b_8r16x1c((global half *)Skip_raw, wx, M, wx, (int2)(16, tile_m + 8),  (ushort *)&s11);
        intel_sub_group_2d_block_read_16b_8r16x1c((global half *)Skip_raw, wx, M, wx, (int2)(0,  tile_m + 16), (ushort *)&s20);
        intel_sub_group_2d_block_read_16b_8r16x1c((global half *)Skip_raw, wx, M, wx, (int2)(16, tile_m + 16), (ushort *)&s21);
        intel_sub_group_2d_block_read_16b_8r16x1c((global half *)Skip_raw, wx, M, wx, (int2)(0,  tile_m + 24), (ushort *)&s30);
        intel_sub_group_2d_block_read_16b_8r16x1c((global half *)Skip_raw, wx, M, wx, (int2)(16, tile_m + 24), (ushort *)&s31);
        out00 = fma(convert_float8(as_half8(s00)), c0, out00); out01 = fma(convert_float8(as_half8(s01)), c1, out01);
        out10 = fma(convert_float8(as_half8(s10)), c0, out10); out11 = fma(convert_float8(as_half8(s11)), c1, out11);
        out20 = fma(convert_float8(as_half8(s20)), c0, out20); out21 = fma(convert_float8(as_half8(s21)), c1, out21);
        out30 = fma(convert_float8(as_half8(s30)), c0, out30); out31 = fma(convert_float8(as_half8(s31)), c1, out31);
    } else {
        uint8 s00, s01, s10, s11, s20, s21, s30, s31;
        intel_sub_group_2d_block_read_32b_8r16x1c((global float *)Skip_raw, 128, M, 128, (int2)(0,  tile_m + 0),  (uint *)&s00);
        intel_sub_group_2d_block_read_32b_8r16x1c((global float *)Skip_raw, 128, M, 128, (int2)(16, tile_m + 0),  (uint *)&s01);
        intel_sub_group_2d_block_read_32b_8r16x1c((global float *)Skip_raw, 128, M, 128, (int2)(0,  tile_m + 8),  (uint *)&s10);
        intel_sub_group_2d_block_read_32b_8r16x1c((global float *)Skip_raw, 128, M, 128, (int2)(16, tile_m + 8),  (uint *)&s11);
        intel_sub_group_2d_block_read_32b_8r16x1c((global float *)Skip_raw, 128, M, 128, (int2)(0,  tile_m + 16), (uint *)&s20);
        intel_sub_group_2d_block_read_32b_8r16x1c((global float *)Skip_raw, 128, M, 128, (int2)(16, tile_m + 16), (uint *)&s21);
        intel_sub_group_2d_block_read_32b_8r16x1c((global float *)Skip_raw, 128, M, 128, (int2)(0,  tile_m + 24), (uint *)&s30);
        intel_sub_group_2d_block_read_32b_8r16x1c((global float *)Skip_raw, 128, M, 128, (int2)(16, tile_m + 24), (uint *)&s31);
        out00 = fma(as_float8(s00), c0, out00); out01 = fma(as_float8(s01), c1, out01);
        out10 = fma(as_float8(s10), c0, out10); out11 = fma(as_float8(s11), c1, out11);
        out20 = fma(as_float8(s20), c0, out20); out21 = fma(as_float8(s21), c1, out21);
        out30 = fma(as_float8(s30), c0, out30); out31 = fma(as_float8(s31), c1, out31);
    }

    uint8 u;
    #define STF32(v, rm, cn) do { \
        if (tile_m + (rm) < M) { \
            u = as_uint8(v); \
            intel_sub_group_2d_block_write_32b_8r16x1c(Out_f32, 128, M, 128, (int2)((cn), tile_m + (rm)), (uint *)&u); \
        } \
    } while (0)
    STF32(out00, 0, 0); STF32(out01, 0, 16); STF32(out10, 8, 0); STF32(out11, 8, 16);
    STF32(out20, 16, 0); STF32(out21, 16, 16); STF32(out30, 24, 0); STF32(out31, 24, 16);
    #undef STF32
}

__attribute__((intel_reqd_sub_group_size(16)))
kernel void ffn_fused_stem(
    global half *Feat, global half *Adapter, global half *W1, global half *W2,
    global float *Cos, global float *Out_f32, int M)
{
    int sg = get_sub_group_id();
    int tile_m = (get_group_id(0) * 8 + sg) * 16;
    if (tile_m >= M) return;
    int lane = get_sub_group_local_id();

    short fv0[8], fv1[8];
    #pragma unroll
    for (int r = 0; r < 8; ++r) {
        int r0 = tile_m + r, r1 = tile_m + 8 + r;
        fv0[r] = (r0 < M) ? as_short(Feat[(size_t)r0 * 16u + lane]) : (short)0;
        fv1[r] = (r1 < M) ? as_short(Feat[(size_t)r1 * 16u + lane]) : (short)0;
    }
    short8 f0 = (short8)(fv0[0], fv0[1], fv0[2], fv0[3], fv0[4], fv0[5], fv0[6], fv0[7]);
    short8 f1 = (short8)(fv1[0], fv1[1], fv1[2], fv1[3], fv1[4], fv1[5], fv1[6], fv1[7]);

    uint8 ad0, ad1;
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(Adapter, 64, 16, 64, (int2)(0,  0), (uint *)&ad0);
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(Adapter, 64, 16, 64, (int2)(16, 0), (uint *)&ad1);

    float8 stem00 = intel_sub_group_f16_f16_matrix_mad_k16(f0, as_int8(ad0), (float8)(0.0f));
    float8 stem01 = intel_sub_group_f16_f16_matrix_mad_k16(f0, as_int8(ad1), (float8)(0.0f));
    float8 stem10 = intel_sub_group_f16_f16_matrix_mad_k16(f1, as_int8(ad0), (float8)(0.0f));
    float8 stem11 = intel_sub_group_f16_f16_matrix_mad_k16(f1, as_int8(ad1), (float8)(0.0f));

    short8 x00 = as_short8(convert_half8_rte(e4m3_8(stem00)));
    short8 x01 = as_short8(convert_half8_rte(e4m3_8(stem01)));
    short8 x10 = as_short8(convert_half8_rte(e4m3_8(stem10)));
    short8 x11 = as_short8(convert_half8_rte(e4m3_8(stem11)));

    float8 out00 = 0.0f, out01 = 0.0f, out10 = 0.0f, out11 = 0.0f;
    #pragma unroll
    for (int hc = 0; hc < 128; hc += 16) {
        uint8 w1_k0, w1_k1;
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1, 256, 32, 256, (int2)(hc, 0),  (uint *)&w1_k0);
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1, 256, 32, 256, (int2)(hc, 16), (uint *)&w1_k1);

        float8 h0 = intel_sub_group_f16_f16_matrix_mad_k16(x00, as_int8(w1_k0), (float8)(0.0f));
        h0        = intel_sub_group_f16_f16_matrix_mad_k16(x01, as_int8(w1_k1), h0);
        float8 h1 = intel_sub_group_f16_f16_matrix_mad_k16(x10, as_int8(w1_k0), (float8)(0.0f));
        h1        = intel_sub_group_f16_f16_matrix_mad_k16(x11, as_int8(w1_k1), h1);

        short8 a0 = as_short8(convert_half8_rte(e4m3_8(gate_8(h0))));
        short8 a1 = as_short8(convert_half8_rte(e4m3_8(gate_8(h1))));

        uint8 w2_c0, w2_c1;
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W2, 64, 128, 64, (int2)(0,  hc), (uint *)&w2_c0);
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W2, 64, 128, 64, (int2)(16, hc), (uint *)&w2_c1);

        out00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c0), out00);
        out01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c1), out01);
        out10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c0), out10);
        out11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c1), out11);
    }

    float c0 = Cos[lane], c1 = Cos[16 + lane];
    uint8 u00 = as_uint8(fma(stem00, c0, out00)), u01 = as_uint8(fma(stem01, c1, out01));
    uint8 u10 = as_uint8(fma(stem10, c0, out10)), u11 = as_uint8(fma(stem11, c1, out11));
    intel_sub_group_2d_block_write_32b_8r16x1c(Out_f32, 128, M, 128, (int2)(0,  tile_m + 0), (uint *)&u00);
    intel_sub_group_2d_block_write_32b_8r16x1c(Out_f32, 128, M, 128, (int2)(16, tile_m + 0), (uint *)&u01);
    if (tile_m + 8 < M) {
        intel_sub_group_2d_block_write_32b_8r16x1c(Out_f32, 128, M, 128, (int2)(0,  tile_m + 8), (uint *)&u10);
        intel_sub_group_2d_block_write_32b_8r16x1c(Out_f32, 128, M, 128, (int2)(16, tile_m + 8), (uint *)&u11);
    }
}

/* Block 70 Fused Merge+FFN: ZERO divisions in loops! Uses 2D-Block read for 8 contiguous Above pixels! */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void ffn_fused_merge(
    global half *Above, global half *Skip, global float *SinCos,
    global half *W1, global half *W2, global float *Cos, global float *Out_f32,
    int H, int W, int above_w)
{
    int M = H * W;
    int sg = get_sub_group_id();
    int tile_m = (get_group_id(0) * 8 + sg) * 16;
    if (tile_m >= M) return;
    int lane = get_sub_group_local_id();

    float sin0 = SinCos[lane], sin1 = SinCos[16 + lane];
    float cos0 = SinCos[32 + lane], cos1 = SinCos[48 + lane];

    ushort8 s00, s01, s10, s11;
    intel_sub_group_2d_block_read_16b_8r16x1c(Skip, 64, M, 64, (int2)(0,  tile_m + 0), (ushort *)&s00);
    intel_sub_group_2d_block_read_16b_8r16x1c(Skip, 64, M, 64, (int2)(16, tile_m + 0), (ushort *)&s01);
    intel_sub_group_2d_block_read_16b_8r16x1c(Skip, 64, M, 64, (int2)(0,  tile_m + 8), (ushort *)&s10);
    intel_sub_group_2d_block_read_16b_8r16x1c(Skip, 64, M, 64, (int2)(16, tile_m + 8), (ushort *)&s11);

    /* Fast path: when W is a multiple of 16 (always true for all 64-aligned network fields!),
     * all 16 pixels share ONE row y and map to 8 contiguous Above pixels via TWO 2D block reads! */
    int y = tile_m / W;
    int x0 = tile_m - y * W;
    float8 fa00, fa01, fa10, fa11;
    if (x0 + 16 <= W) {
        size_t abv_row = (size_t)(y >> 1) * (size_t)above_w + (size_t)(x0 >> 1);
        ushort8 au0, au1;
        intel_sub_group_2d_block_read_16b_8r16x1c(Above + abv_row * 32u, 64, 8, 64, (int2)(0,  0), (ushort *)&au0);
        intel_sub_group_2d_block_read_16b_8r16x1c(Above + abv_row * 32u, 64, 8, 64, (int2)(16, 0), (ushort *)&au1);
        float8 a0 = convert_float8(as_half8(au0));
        float8 a1 = convert_float8(as_half8(au1));
        fa00 = (float8)(a0.s0, a0.s0, a0.s1, a0.s1, a0.s2, a0.s2, a0.s3, a0.s3);
        fa10 = (float8)(a0.s4, a0.s4, a0.s5, a0.s5, a0.s6, a0.s6, a0.s7, a0.s7);
        fa01 = (float8)(a1.s0, a1.s0, a1.s1, a1.s1, a1.s2, a1.s2, a1.s3, a1.s3);
        fa11 = (float8)(a1.s4, a1.s4, a1.s5, a1.s5, a1.s6, a1.s6, a1.s7, a1.s7);
    } else {
        float ab00[8], ab01[8], ab10[8], ab11[8];
        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            int p0 = tile_m + r;
            int xx0 = p0 % W, yy0 = p0 / W;
            size_t i0 = ((size_t)(yy0 >> 1) * (size_t)above_w + (size_t)(xx0 >> 1)) * 32u;
            ab00[r] = (float)Above[i0 + lane]; ab01[r] = (float)Above[i0 + 16 + lane];
            int p1 = tile_m + 8 + r;
            if (p1 < M) {
                int xx1 = p1 % W, yy1 = p1 / W;
                size_t i1 = ((size_t)(yy1 >> 1) * (size_t)above_w + (size_t)(xx1 >> 1)) * 32u;
                ab10[r] = (float)Above[i1 + lane]; ab11[r] = (float)Above[i1 + 16 + lane];
            } else { ab10[r] = 0.0f; ab11[r] = 0.0f; }
        }
        fa00 = (float8)(ab00[0], ab00[1], ab00[2], ab00[3], ab00[4], ab00[5], ab00[6], ab00[7]);
        fa01 = (float8)(ab01[0], ab01[1], ab01[2], ab01[3], ab01[4], ab01[5], ab01[6], ab01[7]);
        fa10 = (float8)(ab10[0], ab10[1], ab10[2], ab10[3], ab10[4], ab10[5], ab10[6], ab10[7]);
        fa11 = (float8)(ab11[0], ab11[1], ab11[2], ab11[3], ab11[4], ab11[5], ab11[6], ab11[7]);
    }

    float8 sc00 = fa00 * sin0, sc01 = fa01 * sin1, sc10 = fa10 * sin0, sc11 = fa11 * sin1;
    float8 m00 = fma(convert_float8(as_half8(s00)), cos0, sc00);
    float8 m01 = fma(convert_float8(as_half8(s01)), cos1, sc01);
    float8 m10 = fma(convert_float8(as_half8(s10)), cos0, sc10);
    float8 m11 = fma(convert_float8(as_half8(s11)), cos1, sc11);

    short8 x00 = as_short8(convert_half8_rte(e4m3_8(m00)));
    short8 x01 = as_short8(convert_half8_rte(e4m3_8(m01)));
    short8 x10 = as_short8(convert_half8_rte(e4m3_8(m10)));
    short8 x11 = as_short8(convert_half8_rte(e4m3_8(m11)));

    float8 out00 = 0.0f, out01 = 0.0f, out10 = 0.0f, out11 = 0.0f;
    #pragma unroll
    for (int hc = 0; hc < 128; hc += 16) {
        uint8 w1_k0, w1_k1;
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1, 256, 32, 256, (int2)(hc, 0),  (uint *)&w1_k0);
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1, 256, 32, 256, (int2)(hc, 16), (uint *)&w1_k1);

        float8 h0 = intel_sub_group_f16_f16_matrix_mad_k16(x00, as_int8(w1_k0), (float8)(0.0f));
        h0        = intel_sub_group_f16_f16_matrix_mad_k16(x01, as_int8(w1_k1), h0);
        float8 h1 = intel_sub_group_f16_f16_matrix_mad_k16(x10, as_int8(w1_k0), (float8)(0.0f));
        h1        = intel_sub_group_f16_f16_matrix_mad_k16(x11, as_int8(w1_k1), h1);

        short8 a0 = as_short8(convert_half8_rte(e4m3_8(gate_8(h0))));
        short8 a1 = as_short8(convert_half8_rte(e4m3_8(gate_8(h1))));

        uint8 w2_c0, w2_c1;
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W2, 64, 128, 64, (int2)(0,  hc), (uint *)&w2_c0);
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W2, 64, 128, 64, (int2)(16, hc), (uint *)&w2_c1);

        out00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c0), out00);
        out01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c1), out01);
        out10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c0), out10);
        out11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c1), out11);
    }

    float c0 = Cos[lane], c1 = Cos[16 + lane];
    uint8 u00 = as_uint8(fma(m00, c0, out00)), u01 = as_uint8(fma(m01, c1, out01));
    uint8 u10 = as_uint8(fma(m10, c0, out10)), u11 = as_uint8(fma(m11, c1, out11));
    intel_sub_group_2d_block_write_32b_8r16x1c(Out_f32, 128, M, 128, (int2)(0,  tile_m + 0), (uint *)&u00);
    intel_sub_group_2d_block_write_32b_8r16x1c(Out_f32, 128, M, 128, (int2)(16, tile_m + 0), (uint *)&u01);
    if (tile_m + 8 < M) {
        intel_sub_group_2d_block_write_32b_8r16x1c(Out_f32, 128, M, 128, (int2)(0,  tile_m + 8), (uint *)&u10);
        intel_sub_group_2d_block_write_32b_8r16x1c(Out_f32, 128, M, 128, (int2)(16, tile_m + 8), (uint *)&u11);
    }
}

__attribute__((intel_reqd_sub_group_size(16)))
kernel void ffn_fused_branched(
    global half *X, global half *W1, global half *W2, global half *Out,
    int M, int C_in, int H_hid, int G)
{
    int sg = get_sub_group_id();
    int tile_m = (get_group_id(0) * 8 + sg) * 32;
    int g = get_group_id(1);
    if (tile_m >= M) return;

    global half *W1g = W1 + (size_t)g * (size_t)C_in * (size_t)H_hid;
    global half *W2g = W2 + (size_t)g * (size_t)H_hid * 32u;
    int wx = C_in * 2, ww1 = H_hid * 2, ww2 = 64, wout = G * 64;

    float8 out00 = 0.0f, out01 = 0.0f, out10 = 0.0f, out11 = 0.0f;
    float8 out20 = 0.0f, out21 = 0.0f, out30 = 0.0f, out31 = 0.0f;

    /* Process 32 hidden channels per hc step (2x fewer X reads + 2x DPAS density!). */
    for (int hc = 0; hc < H_hid; hc += 32) {
        float8 h0_0 = 0.0f, h1_0 = 0.0f, h2_0 = 0.0f, h3_0 = 0.0f;
        float8 h0_1 = 0.0f, h1_1 = 0.0f, h2_1 = 0.0f, h3_1 = 0.0f;
        for (int k = 0; k < C_in; k += 16) {
            ushort8 x0, x1, x2, x3;
            intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(k, tile_m + 0),  (ushort *)&x0);
            intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(k, tile_m + 8),  (ushort *)&x1);
            intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(k, tile_m + 16), (ushort *)&x2);
            intel_sub_group_2d_block_read_16b_8r16x1c(X, wx, M, wx, (int2)(k, tile_m + 24), (ushort *)&x3);
            uint8 w1k0, w1k1;
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1g, ww1, C_in, ww1, (int2)(hc,      k), (uint *)&w1k0);
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1g, ww1, C_in, ww1, (int2)(hc + 16, k), (uint *)&w1k1);
            h0_0 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x0), as_int8(w1k0), h0_0);
            h0_1 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x0), as_int8(w1k1), h0_1);
            h1_0 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x1), as_int8(w1k0), h1_0);
            h1_1 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x1), as_int8(w1k1), h1_1);
            h2_0 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x2), as_int8(w1k0), h2_0);
            h2_1 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x2), as_int8(w1k1), h2_1);
            h3_0 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x3), as_int8(w1k0), h3_0);
            h3_1 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x3), as_int8(w1k1), h3_1);
        }
        {
            short8 a0 = as_short8(convert_half8_rte(e4m3_8(gate_8(h0_0))));
            short8 a1 = as_short8(convert_half8_rte(e4m3_8(gate_8(h1_0))));
            short8 a2 = as_short8(convert_half8_rte(e4m3_8(gate_8(h2_0))));
            short8 a3 = as_short8(convert_half8_rte(e4m3_8(gate_8(h3_0))));
            uint8 w2_c0, w2_c1;
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(W2g, ww2, H_hid, ww2, (int2)(0,  hc), (uint *)&w2_c0);
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(W2g, ww2, H_hid, ww2, (int2)(16, hc), (uint *)&w2_c1);
            out00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c0), out00);
            out01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c1), out01);
            out10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c0), out10);
            out11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c1), out11);
            out20 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c0), out20);
            out21 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c1), out21);
            out30 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c0), out30);
            out31 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c1), out31);
        }
        {
            short8 a0 = as_short8(convert_half8_rte(e4m3_8(gate_8(h0_1))));
            short8 a1 = as_short8(convert_half8_rte(e4m3_8(gate_8(h1_1))));
            short8 a2 = as_short8(convert_half8_rte(e4m3_8(gate_8(h2_1))));
            short8 a3 = as_short8(convert_half8_rte(e4m3_8(gate_8(h3_1))));
            uint8 w2_c0, w2_c1;
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(W2g, ww2, H_hid, ww2, (int2)(0,  hc + 16), (uint *)&w2_c0);
            intel_sub_group_2d_block_read_transform_16b_16r16x1c(W2g, ww2, H_hid, ww2, (int2)(16, hc + 16), (uint *)&w2_c1);
            out00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c0), out00);
            out01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c1), out01);
            out10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c0), out10);
            out11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c1), out11);
            out20 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c0), out20);
            out21 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c1), out21);
            out30 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c0), out30);
            out31 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c1), out31);
        }
    }

    int col_base = g * 32;
    ushort8 h;
    #define STBH(v, rm, cn) do { \
        if (tile_m + (rm) < M) { \
            h = as_ushort8(convert_half8_rte(e4m3_8(v))); \
            intel_sub_group_2d_block_write_16b_8r16x1c(Out, wout, M, wout, (int2)(col_base + (cn), tile_m + (rm)), (ushort *)&h); \
        } \
    } while (0)
    STBH(out00, 0, 0); STBH(out01, 0, 16); STBH(out10, 8, 0); STBH(out11, 8, 16);
    STBH(out20, 16, 0); STBH(out21, 16, 16); STBH(out30, 24, 0); STBH(out31, 24, 16);
    #undef STBH
}

/* ============================================================================
 * 7. Specialized C=32 Fused Window Block Kernels (128-GRF, 8 KB SLM, 1 barrier!)
 *    Shared inline core -> zero code duplication, ZERO cross-mode dead branches!
 * ============================================================================ */

#define WINDOW_BLOCK_CORE_F32(ImgIn, W_qkv, W_out, Bias, ResCos, QkvScale, slm_K, slm_V, wy, wx0, interior, res0, res1) \
    float8 skip0 = 0.0f, skip1 = 0.0f; \
    if (interior) { \
        global float *tp = ImgIn + ((size_t)(wy) * (size_t)W + (size_t)(wx0)) * 32u; \
        uint8 s0, s1; \
        intel_sub_group_2d_block_read_32b_8r16x1c(tp, 128, 8, 128, (int2)(0,  0), (uint *)&s0); \
        intel_sub_group_2d_block_read_32b_8r16x1c(tp, 128, 8, 128, (int2)(16, 0), (uint *)&s1); \
        skip0 = as_float8(s0); skip1 = as_float8(s1); \
    } else if ((wy) >= 0 && (wy) < H) { \
        float s0[8], s1[8]; \
        global float *rp = ImgIn + (size_t)(wy) * (size_t)W * 32u; \
        for (int t = 0; t < 8; ++t) { \
            int x = (wx0) + t; \
            if (x >= 0 && x < W) { s0[t] = rp[(size_t)x * 32u + lane]; s1[t] = rp[(size_t)x * 32u + 16 + lane]; } \
            else { s0[t] = 0.0f; s1[t] = 0.0f; } \
        } \
        skip0 = (float8)(s0[0], s0[1], s0[2], s0[3], s0[4], s0[5], s0[6], s0[7]); \
        skip1 = (float8)(s1[0], s1[1], s1[2], s1[3], s1[4], s1[5], s1[6], s1[7]); \
    } \
    short8 r0 = as_short8(convert_half8_rte(e4m3_8(skip0))); \
    short8 r1 = as_short8(convert_half8_rte(e4m3_8(skip1))); \
    uint8 w0, w1; \
    float8 q0 = 0.0f, q1 = 0.0f; \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(0,  0),  (uint *)&w0); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(16, 0),  (uint *)&w1); \
    q0 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w0), q0); \
    q1 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w1), q1); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(0,  16), (uint *)&w0); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(16, 16), (uint *)&w1); \
    q0 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w0), q0); \
    q1 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w1), q1); \
    float qscale = half_round(QkvScale[0]); \
    short8 q_a0, q_a1; \
    { \
        float8 h0v = half_round8(q0), h1v = half_round8(q1); \
        float a0[8] = { h0v.s0, h0v.s1, h0v.s2, h0v.s3, h0v.s4, h0v.s5, h0v.s6, h0v.s7 }; \
        float a1[8] = { h1v.s0, h1v.s1, h1v.s2, h1v.s3, h1v.s4, h1v.s5, h1v.s6, h1v.s7 }; \
        float rcp[8]; \
        for (int r = 0; r < 8; ++r) rcp[r] = cosine_rcp_sg16(a0[r], a1[r]); \
        float8 rv = (float8)(rcp[0], rcp[1], rcp[2], rcp[3], rcp[4], rcp[5], rcp[6], rcp[7]); \
        q_a0 = as_short8(convert_half8_rte(e4m3_8(half_round8(half_round8(h0v * rv) * qscale)))); \
        q_a1 = as_short8(convert_half8_rte(e4m3_8(half_round8(half_round8(h1v * rv) * qscale)))); \
    } \
    float8 k0 = 0.0f, k1 = 0.0f; \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(32, 0),  (uint *)&w0); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(48, 0),  (uint *)&w1); \
    k0 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w0), k0); \
    k1 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w1), k1); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(32, 16), (uint *)&w0); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(48, 16), (uint *)&w1); \
    k0 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w0), k0); \
    k1 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w1), k1); \
    { \
        float8 h0v = half_round8(k0), h1v = half_round8(k1); \
        float a0[8] = { h0v.s0, h0v.s1, h0v.s2, h0v.s3, h0v.s4, h0v.s5, h0v.s6, h0v.s7 }; \
        float a1[8] = { h1v.s0, h1v.s1, h1v.s2, h1v.s3, h1v.s4, h1v.s5, h1v.s6, h1v.s7 }; \
        float rcp[8]; \
        for (int r = 0; r < 8; ++r) rcp[r] = cosine_rcp_sg16(a0[r], a1[r]); \
        float8 rv = (float8)(rcp[0], rcp[1], rcp[2], rcp[3], rcp[4], rcp[5], rcp[6], rcp[7]); \
        half8 kv0v = convert_half8_rte(e4m3_8(half_round8(h0v * rv))); \
        half8 kv1v = convert_half8_rte(e4m3_8(half_round8(h1v * rv))); \
        half k0o[8] = { kv0v.s0, kv0v.s1, kv0v.s2, kv0v.s3, kv0v.s4, kv0v.s5, kv0v.s6, kv0v.s7 }; \
        half k1o[8] = { kv1v.s0, kv1v.s1, kv1v.s2, kv1v.s3, kv1v.s4, kv1v.s5, kv1v.s6, kv1v.s7 }; \
        int pair_idx = lane >> 1; \
        bool is_even = (lane & 1) == 0; \
        for (int r = 0; r < 8; ++r) { \
            half kv0_p = sub_group_shuffle_xor(k0o[r], 1u); \
            half kv1_p = sub_group_shuffle_xor(k1o[r], 1u); \
            if (is_even) { \
                slm_K[0][pair_idx][sub * 8 + r] = pack2h(k0o[r], kv0_p); \
                slm_K[1][pair_idx][sub * 8 + r] = pack2h(k1o[r], kv1_p); \
            } \
        } \
    } \
    float8 v0 = 0.0f, v1 = 0.0f; \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(64, 0),  (uint *)&w0); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(80, 0),  (uint *)&w1); \
    v0 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w0), v0); \
    v1 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w1), v1); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(64, 16), (uint *)&w0); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_qkv, 192, 32, 192, (int2)(80, 16), (uint *)&w1); \
    v0 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w0), v0); \
    v1 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w1), v1); \
    half8 hv0 = convert_half8_rte(e4m3_8(v0)); \
    half8 hv1 = convert_half8_rte(e4m3_8(v1)); \
    slm_V[0][sub * 4 + 0][lane] = pack2h(hv0.s0, hv0.s1); \
    slm_V[0][sub * 4 + 1][lane] = pack2h(hv0.s2, hv0.s3); \
    slm_V[0][sub * 4 + 2][lane] = pack2h(hv0.s4, hv0.s5); \
    slm_V[0][sub * 4 + 3][lane] = pack2h(hv0.s6, hv0.s7); \
    slm_V[1][sub * 4 + 0][lane] = pack2h(hv1.s0, hv1.s1); \
    slm_V[1][sub * 4 + 1][lane] = pack2h(hv1.s2, hv1.s3); \
    slm_V[1][sub * 4 + 2][lane] = pack2h(hv1.s4, hv1.s5); \
    slm_V[1][sub * 4 + 3][lane] = pack2h(hv1.s6, hv1.s7); \
    barrier(CLK_LOCAL_MEM_FENCE); \
    half8 w_att[4]; \
    float8 row_sum = 0.0f; \
    for (int kt = 0; kt < 4; ++kt) { \
        int col = kt * 16 + lane; \
        uint8 kt0 = (uint8)(slm_K[0][0][col], slm_K[0][1][col], slm_K[0][2][col], slm_K[0][3][col], \
                            slm_K[0][4][col], slm_K[0][5][col], slm_K[0][6][col], slm_K[0][7][col]); \
        uint8 kt1 = (uint8)(slm_K[1][0][col], slm_K[1][1][col], slm_K[1][2][col], slm_K[1][3][col], \
                            slm_K[1][4][col], slm_K[1][5][col], slm_K[1][6][col], slm_K[1][7][col]); \
        float8 logit = intel_sub_group_f16_f16_matrix_mad_k16(q_a0, as_int8(kt0), (float8)(0.0f)); \
        logit        = intel_sub_group_f16_f16_matrix_mad_k16(q_a1, as_int8(kt1), logit); \
        uint8 bias_u; \
        intel_sub_group_2d_block_read_32b_8r16x1c(Bias, 256, 64, 256, (int2)(kt * 16, sub * 8), (uint *)&bias_u); \
        logit += as_float8(bias_u); \
        w_att[kt] = window_weight_h8(logit); \
        row_sum += convert_float8(w_att[kt]); \
    } \
    row_sum = sg_reduce_add8(row_sum); \
    half8 inv_h = convert_half8_rte((float8)(1.0f) / half_round8(row_sum)); \
    float8 ctx0 = 0.0f, ctx1 = 0.0f; \
    for (int kt = 0; kt < 4; ++kt) { \
        short8 p_a = as_short8(convert_half8_rte(e4m3_8(convert_float8(w_att[kt] * inv_h)))); \
        int tb = kt * 8; \
        uint8 vb0 = (uint8)(slm_V[0][tb + 0][lane], slm_V[0][tb + 1][lane], slm_V[0][tb + 2][lane], slm_V[0][tb + 3][lane], \
                            slm_V[0][tb + 4][lane], slm_V[0][tb + 5][lane], slm_V[0][tb + 6][lane], slm_V[0][tb + 7][lane]); \
        uint8 vb1 = (uint8)(slm_V[1][tb + 0][lane], slm_V[1][tb + 1][lane], slm_V[1][tb + 2][lane], slm_V[1][tb + 3][lane], \
                            slm_V[1][tb + 4][lane], slm_V[1][tb + 5][lane], slm_V[1][tb + 6][lane], slm_V[1][tb + 7][lane]); \
        ctx0 = intel_sub_group_f16_f16_matrix_mad_k16(p_a, as_int8(vb0), ctx0); \
        ctx1 = intel_sub_group_f16_f16_matrix_mad_k16(p_a, as_int8(vb1), ctx1); \
    } \
    short8 att0 = as_short8(convert_half8_rte(e4m3_8(ctx0))); \
    short8 att1 = as_short8(convert_half8_rte(e4m3_8(ctx1))); \
    float8 proj0 = 0.0f, proj1 = 0.0f; \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_out, 64, 32, 64, (int2)(0,  0),  (uint *)&w0); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_out, 64, 32, 64, (int2)(16, 0),  (uint *)&w1); \
    proj0 = intel_sub_group_f16_f16_matrix_mad_k16(att0, as_int8(w0), proj0); \
    proj1 = intel_sub_group_f16_f16_matrix_mad_k16(att0, as_int8(w1), proj1); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_out, 64, 32, 64, (int2)(0,  16), (uint *)&w0); \
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(W_out, 64, 32, 64, (int2)(16, 16), (uint *)&w1); \
    proj0 = intel_sub_group_f16_f16_matrix_mad_k16(att1, as_int8(w0), proj0); \
    proj1 = intel_sub_group_f16_f16_matrix_mad_k16(att1, as_int8(w1), proj1); \
    float c0 = ResCos[lane], c1 = ResCos[16 + lane]; \
    float8 res0 = fma(skip0, c0, proj0); \
    float8 res1 = fma(skip1, c1, proj1);

/* 7a. Regular C=32 Window Block (FP32 in -> FP16 E4M3 or FP32 out; minimal GRF!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void window_block_c32_reg(
    global float *ImgIn, global half *W_qkv, global half *W_out, global uchar *Target_raw,
    global float *Bias, global float *ResCos, global float *QkvScale,
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left, uint flags)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int sub = get_sub_group_id(), lane = get_sub_group_local_id();
    local uint slm_K[2][8][64];
    local uint slm_V[2][32][16];
    int wy = (win / win_cols) * 8 + sub - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    bool interior = (wy >= 0 && wy < H && wx0 >= 0 && wx0 + 8 <= W);

    WINDOW_BLOCK_CORE_F32(ImgIn, W_qkv, W_out, Bias, ResCos, QkvScale, slm_K, slm_V, wy, wx0, interior, res0, res1);

    uint epi = (flags >> 8) & 0xFu;
    bool narrow = (flags & 0x1000u) != 0u;
    if (epi != 0u) { res0 = apply_epi_8(epi, res0); res1 = apply_epi_8(epi, res1); }
    if (interior) {
        size_t base_px = (size_t)wy * (size_t)W + (size_t)wx0;
        if (narrow) {
            global half *dp = ((global half *)Target_raw) + base_px * 32u;
            ushort8 o0 = as_ushort8(convert_half8_rte(res0)), o1 = as_ushort8(convert_half8_rte(res1));
            intel_sub_group_2d_block_write_16b_8r16x1c(dp, 64, 8, 64, (int2)(0,  0), (ushort *)&o0);
            intel_sub_group_2d_block_write_16b_8r16x1c(dp, 64, 8, 64, (int2)(16, 0), (ushort *)&o1);
        } else {
            global float *dp = ((global float *)Target_raw) + base_px * 32u;
            uint8 o0 = as_uint8(res0), o1 = as_uint8(res1);
            intel_sub_group_2d_block_write_32b_8r16x1c(dp, 128, 8, 128, (int2)(0,  0), (uint *)&o0);
            intel_sub_group_2d_block_write_32b_8r16x1c(dp, 128, 8, 128, (int2)(16, 0), (uint *)&o1);
        }
    } else if (wy >= 0 && wy < H) {
        float o0[8] = { res0.s0, res0.s1, res0.s2, res0.s3, res0.s4, res0.s5, res0.s6, res0.s7 };
        float o1[8] = { res1.s0, res1.s1, res1.s2, res1.s3, res1.s4, res1.s5, res1.s6, res1.s7 };
        for (int t = 0; t < 8; ++t) {
            int x = wx0 + t;
            if (x >= 0 && x < W) {
                size_t idx = ((size_t)wy * (size_t)W + (size_t)x) * 32u;
                if (narrow) { ((global half *)Target_raw)[idx + lane] = convert_half_rte(o0[t]); ((global half *)Target_raw)[idx + 16 + lane] = convert_half_rte(o1[t]); }
                else        { ((global float *)Target_raw)[idx + lane] = o0[t]; ((global float *)Target_raw)[idx + 16 + lane] = o1[t]; }
            }
        }
    }
}

/* 7b. Block 0 Pooled C=32 Window Block */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void window_block_c32_pool(
    global float *ImgIn, global half *W_qkv, global half *W_out, global half *SkipOut,
    global float *Bias, global float *ResCos, global float *QkvScale, global half *PoolOut,
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int sub = get_sub_group_id(), lane = get_sub_group_local_id();
    local union {
        struct { uint K[2][8][64]; uint V[2][32][16]; } kv;
        float pool_f32[8][8][32];
    } slm;
    int wy = (win / win_cols) * 8 + sub - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    bool interior = (wy >= 0 && wy < H && wx0 >= 0 && wx0 + 8 <= W);

    WINDOW_BLOCK_CORE_F32(ImgIn, W_qkv, W_out, Bias, ResCos, QkvScale, slm.kv.K, slm.kv.V, wy, wx0, interior, res0, res1);

    half8 pub0 = convert_half8_rte(e4m3_8(res0));
    half8 pub1 = convert_half8_rte(e4m3_8(res1));
    if (interior) {
        global half *dp = SkipOut + ((size_t)wy * (size_t)W + (size_t)wx0) * 32u;
        ushort8 o0 = as_ushort8(pub0), o1 = as_ushort8(pub1);
        intel_sub_group_2d_block_write_16b_8r16x1c(dp, 64, 8, 64, (int2)(0,  0), (ushort *)&o0);
        intel_sub_group_2d_block_write_16b_8r16x1c(dp, 64, 8, 64, (int2)(16, 0), (ushort *)&o1);
    } else if (wy >= 0 && wy < H) {
        half o0[8] = { pub0.s0, pub0.s1, pub0.s2, pub0.s3, pub0.s4, pub0.s5, pub0.s6, pub0.s7 };
        half o1[8] = { pub1.s0, pub1.s1, pub1.s2, pub1.s3, pub1.s4, pub1.s5, pub1.s6, pub1.s7 };
        global half *rp = SkipOut + (size_t)wy * (size_t)W * 32u;
        for (int t = 0; t < 8; ++t) {
            int x = wx0 + t;
            if (x >= 0 && x < W) { rp[(size_t)x * 32u + lane] = o0[t]; rp[(size_t)x * 32u + 16 + lane] = o1[t]; }
        }
    }

    barrier(CLK_LOCAL_MEM_FENCE);
    float f0[8] = { res0.s0, res0.s1, res0.s2, res0.s3, res0.s4, res0.s5, res0.s6, res0.s7 };
    float f1[8] = { res1.s0, res1.s1, res1.s2, res1.s3, res1.s4, res1.s5, res1.s6, res1.s7 };
    #pragma unroll
    for (int t = 0; t < 8; ++t) {
        slm.pool_f32[sub][t][lane]      = f0[t];
        slm.pool_f32[sub][t][16 + lane] = f1[t];
    }
    barrier(CLK_LOCAL_MEM_FENCE);

    if (sub < 4) {
        int yy = (win / win_cols) * 8 + 2 * sub - pad_top;
        if (yy >= 0 && yy < H) {
            int hw = W / 2;
            #pragma unroll
            for (int px = 0; px < 4; ++px) {
                int xx = wx0 + 2 * px;
                if (xx >= 0 && xx < W) {
                    float t0 = slm.pool_f32[2 * sub][2 * px][lane] + slm.pool_f32[2 * sub + 1][2 * px][lane];
                    t0 += slm.pool_f32[2 * sub][2 * px + 1][lane];
                    t0 += slm.pool_f32[2 * sub + 1][2 * px + 1][lane];
                    float t1 = slm.pool_f32[2 * sub][2 * px][16 + lane] + slm.pool_f32[2 * sub + 1][2 * px][16 + lane];
                    t1 += slm.pool_f32[2 * sub][2 * px + 1][16 + lane];
                    t1 += slm.pool_f32[2 * sub + 1][2 * px + 1][16 + lane];
                    size_t at = ((size_t)(yy / 2) * (size_t)hw + (size_t)(xx / 2)) * 32u;
                    PoolOut[at + lane]      = convert_half_rte(e4m3_1(t0 * 0.25f));
                    PoolOut[at + 16 + lane] = convert_half_rte(e4m3_1(t1 * 0.25f));
                }
            }
        }
    }
}

/* 7c. Block 70 Fused Head C=32 Window Block */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void window_block_c32_head(
    global float *ImgIn, global half *W_qkv, global half *W_out, global float *HeadOut,
    global float *Bias, global float *ResCos, global float *QkvScale, global half *HeadW,
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left, int out_cols)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int sub = get_sub_group_id(), lane = get_sub_group_local_id();
    local uint slm_K[2][8][64];
    local uint slm_V[2][32][16];
    int wy = (win / win_cols) * 8 + sub - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    bool interior = (wy >= 0 && wy < H && wx0 >= 0 && wx0 + 8 <= W);

    WINDOW_BLOCK_CORE_F32(ImgIn, W_qkv, W_out, Bias, ResCos, QkvScale, slm_K, slm_V, wy, wx0, interior, res0, res1);

    short8 bo0 = as_short8(convert_half8_rte(res0));
    short8 bo1 = as_short8(convert_half8_rte(res1));
    uint hw0v[8], hw1v[8];
    #pragma unroll
    for (int kp = 0; kp < 8; ++kp) {
        hw0v[kp] = pack2h(HeadW[(kp * 2) * 16 + lane],      HeadW[(kp * 2 + 1) * 16 + lane]);
        hw1v[kp] = pack2h(HeadW[(16 + kp * 2) * 16 + lane], HeadW[(16 + kp * 2 + 1) * 16 + lane]);
    }
    int8 hw0 = as_int8((uint8)(hw0v[0], hw0v[1], hw0v[2], hw0v[3], hw0v[4], hw0v[5], hw0v[6], hw0v[7]));
    int8 hw1 = as_int8((uint8)(hw1v[0], hw1v[1], hw1v[2], hw1v[3], hw1v[4], hw1v[5], hw1v[6], hw1v[7]));
    float8 hacc = intel_sub_group_f16_f16_matrix_mad_k16(bo0, hw0, (float8)(0.0f));
    hacc        = intel_sub_group_f16_f16_matrix_mad_k16(bo1, hw1, hacc);

    if (wy >= 0 && wy < H && lane < out_cols) {
        float hv[8] = { hacc.s0, hacc.s1, hacc.s2, hacc.s3, hacc.s4, hacc.s5, hacc.s6, hacc.s7 };
        #pragma unroll
        for (int t = 0; t < 8; ++t) {
            int x = wx0 + t;
            if (x >= 0 && x < W)
                HeadOut[((size_t)wy * (size_t)W + (size_t)x) * (size_t)out_cols + (size_t)lane] = hv[t];
        }
    }
}

/* ============================================================================
 * 8. Window Attention & Global ViT Attention (128-GRF, 8 KB SLM, 1 barrier!)
 * ============================================================================ */

__attribute__((intel_reqd_sub_group_size(16)))
kernel void window_attention(
    global half *Q, global half *K, global half *V, global float *Bias, global uchar *Out_raw,
    int batches, int heads, int has_bias, int merged)
{
    int batch = get_group_id(0);
    if (batch >= batches) return;
    int sub = get_sub_group_id(), lane = get_sub_group_local_id();
    local uint slm_K[2][8][64];
    local uint slm_V[2][32][16];

    size_t base = (size_t)batch * 64u * 32u;
    global half *Qb = Q + base, *Kb = K + base, *Vb = V + base;

    ushort8 ku0, ku1, vu0, vu1, qu0, qu1;
    intel_sub_group_2d_block_read_16b_8r16x1c(Kb, 64, 64, 64, (int2)(0,  sub * 8), (ushort *)&ku0);
    intel_sub_group_2d_block_read_16b_8r16x1c(Kb, 64, 64, 64, (int2)(16, sub * 8), (ushort *)&ku1);
    intel_sub_group_2d_block_read_16b_8r16x1c(Vb, 64, 64, 64, (int2)(0,  sub * 8), (ushort *)&vu0);
    intel_sub_group_2d_block_read_16b_8r16x1c(Vb, 64, 64, 64, (int2)(16, sub * 8), (ushort *)&vu1);
    intel_sub_group_2d_block_read_16b_8r16x1c(Qb, 64, 64, 64, (int2)(0,  sub * 8), (ushort *)&qu0);
    intel_sub_group_2d_block_read_16b_8r16x1c(Qb, 64, 64, 64, (int2)(16, sub * 8), (ushort *)&qu1);

    half8 kh0 = as_half8(ku0), kh1 = as_half8(ku1);
    half k0a[8] = { kh0.s0, kh0.s1, kh0.s2, kh0.s3, kh0.s4, kh0.s5, kh0.s6, kh0.s7 };
    half k1a[8] = { kh1.s0, kh1.s1, kh1.s2, kh1.s3, kh1.s4, kh1.s5, kh1.s6, kh1.s7 };
    int pair_idx = lane >> 1;
    bool is_even = (lane & 1) == 0;
    #pragma unroll
    for (int r = 0; r < 8; ++r) {
        half p0 = sub_group_shuffle_xor(k0a[r], 1u);
        half p1 = sub_group_shuffle_xor(k1a[r], 1u);
        if (is_even) {
            slm_K[0][pair_idx][sub * 8 + r] = pack2h(k0a[r], p0);
            slm_K[1][pair_idx][sub * 8 + r] = pack2h(k1a[r], p1);
        }
    }
    half8 vh0 = as_half8(vu0), vh1 = as_half8(vu1);
    slm_V[0][sub * 4 + 0][lane] = pack2h(vh0.s0, vh0.s1);
    slm_V[0][sub * 4 + 1][lane] = pack2h(vh0.s2, vh0.s3);
    slm_V[0][sub * 4 + 2][lane] = pack2h(vh0.s4, vh0.s5);
    slm_V[0][sub * 4 + 3][lane] = pack2h(vh0.s6, vh0.s7);
    slm_V[1][sub * 4 + 0][lane] = pack2h(vh1.s0, vh1.s1);
    slm_V[1][sub * 4 + 1][lane] = pack2h(vh1.s2, vh1.s3);
    slm_V[1][sub * 4 + 2][lane] = pack2h(vh1.s4, vh1.s5);
    slm_V[1][sub * 4 + 3][lane] = pack2h(vh1.s6, vh1.s7);
    short8 q_a0 = as_short8(qu0), q_a1 = as_short8(qu1);

    barrier(CLK_LOCAL_MEM_FENCE);

    int head = batch % heads;
    global float *BiasH = has_bias ? (Bias + (size_t)head * 4096u) : (global float *)0;
    half8 w_att[4];
    float8 row_sum = 0.0f;
    #pragma unroll
    for (int kt = 0; kt < 4; ++kt) {
        int col = kt * 16 + lane;
        uint8 kt0 = (uint8)(slm_K[0][0][col], slm_K[0][1][col], slm_K[0][2][col], slm_K[0][3][col],
                            slm_K[0][4][col], slm_K[0][5][col], slm_K[0][6][col], slm_K[0][7][col]);
        uint8 kt1 = (uint8)(slm_K[1][0][col], slm_K[1][1][col], slm_K[1][2][col], slm_K[1][3][col],
                            slm_K[1][4][col], slm_K[1][5][col], slm_K[1][6][col], slm_K[1][7][col]);
        float8 logit = intel_sub_group_f16_f16_matrix_mad_k16(q_a0, as_int8(kt0), (float8)(0.0f));
        logit        = intel_sub_group_f16_f16_matrix_mad_k16(q_a1, as_int8(kt1), logit);
        if (has_bias) {
            uint8 bias_u;
            intel_sub_group_2d_block_read_32b_8r16x1c(BiasH, 256, 64, 256, (int2)(kt * 16, sub * 8), (uint *)&bias_u);
            logit += as_float8(bias_u);
        }
        w_att[kt] = window_weight_h8(logit);
        row_sum += convert_float8(w_att[kt]);
    }
    row_sum = sg_reduce_add8(row_sum);
    half8 inv_h = convert_half8_rte((float8)(1.0f) / half_round8(row_sum));

    float8 ctx0 = 0.0f, ctx1 = 0.0f;
    #pragma unroll
    for (int kt = 0; kt < 4; ++kt) {
        short8 p_a = as_short8(convert_half8_rte(e4m3_8(convert_float8(w_att[kt] * inv_h))));
        int tb = kt * 8;
        uint8 vb0 = (uint8)(slm_V[0][tb + 0][lane], slm_V[0][tb + 1][lane], slm_V[0][tb + 2][lane], slm_V[0][tb + 3][lane],
                            slm_V[0][tb + 4][lane], slm_V[0][tb + 5][lane], slm_V[0][tb + 6][lane], slm_V[0][tb + 7][lane]);
        uint8 vb1 = (uint8)(slm_V[1][tb + 0][lane], slm_V[1][tb + 1][lane], slm_V[1][tb + 2][lane], slm_V[1][tb + 3][lane],
                            slm_V[1][tb + 4][lane], slm_V[1][tb + 5][lane], slm_V[1][tb + 6][lane], slm_V[1][tb + 7][lane]);
        ctx0 = intel_sub_group_f16_f16_matrix_mad_k16(p_a, as_int8(vb0), ctx0);
        ctx1 = intel_sub_group_f16_f16_matrix_mad_k16(p_a, as_int8(vb1), ctx1);
    }

    if (merged) {
        int win = batch / heads;
        int channels = heads * 32;
        global half *dp = ((global half *)Out_raw) + (size_t)win * 64u * (size_t)channels;
        ushort8 o0 = as_ushort8(convert_half8_rte(e4m3_8(ctx0)));
        ushort8 o1 = as_ushort8(convert_half8_rte(e4m3_8(ctx1)));
        int pitch = channels * 2;
        intel_sub_group_2d_block_write_16b_8r16x1c(dp, pitch, 64, pitch, (int2)(head * 32,      sub * 8), (ushort *)&o0);
        intel_sub_group_2d_block_write_16b_8r16x1c(dp, pitch, 64, pitch, (int2)(head * 32 + 16, sub * 8), (ushort *)&o1);
    } else {
        global float *dp = ((global float *)Out_raw) + base;
        uint8 o0 = as_uint8(ctx0), o1 = as_uint8(ctx1);
        intel_sub_group_2d_block_write_32b_8r16x1c(dp, 128, 64, 128, (int2)(0,  sub * 8), (uint *)&o0);
        intel_sub_group_2d_block_write_32b_8r16x1c(dp, 128, 64, 128, (int2)(16, sub * 8), (uint *)&o1);
    }
}

__attribute__((intel_reqd_sub_group_size(16)))
kernel void global_attention(
    global half *Q, global half *K, global half *V, global half *Out,
    int rows, int tokens, int heads)
{
    int head = get_group_id(1);
    int sub = get_sub_group_id(), lane = get_sub_group_local_id();
    int row0 = get_group_id(0) * 64 + sub * 8;
    bool busy = (row0 < rows);
    local uint slm_K[2][8][64];
    local uint slm_V[2][32][16];

    size_t plane = (size_t)head * (size_t)rows * 32u;
    global half *Qh = Q + plane, *Kh = K + plane, *Vh = V + plane;

    short8 q_a0 = (short8)(0), q_a1 = (short8)(0);
    if (busy) {
        ushort8 qu0, qu1;
        intel_sub_group_2d_block_read_16b_8r16x1c(Qh, 64, rows, 64, (int2)(0,  row0), (ushort *)&qu0);
        intel_sub_group_2d_block_read_16b_8r16x1c(Qh, 64, rows, 64, (int2)(16, row0), (ushort *)&qu1);
        q_a0 = as_short8(qu0); q_a1 = as_short8(qu1);
    }

    int blocks = (rows + 63) / 64;
    float total_r[8] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    float8 ctx0 = 0.0f, ctx1 = 0.0f;
    int pair_idx = lane >> 1;
    bool is_even = (lane & 1) == 0;

    for (int blk = 0; blk < blocks; ++blk) {
        int first = blk * 64;
        barrier(CLK_LOCAL_MEM_FENCE);
        int k_row0 = first + sub * 8;
        ushort8 ku0 = (ushort8)(0), ku1 = (ushort8)(0), vu0 = (ushort8)(0), vu1 = (ushort8)(0);
        if (k_row0 < rows) {
            intel_sub_group_2d_block_read_16b_8r16x1c(Kh, 64, rows, 64, (int2)(0,  k_row0), (ushort *)&ku0);
            intel_sub_group_2d_block_read_16b_8r16x1c(Kh, 64, rows, 64, (int2)(16, k_row0), (ushort *)&ku1);
            intel_sub_group_2d_block_read_16b_8r16x1c(Vh, 64, rows, 64, (int2)(0,  k_row0), (ushort *)&vu0);
            intel_sub_group_2d_block_read_16b_8r16x1c(Vh, 64, rows, 64, (int2)(16, k_row0), (ushort *)&vu1);
        }
        half8 kh0 = as_half8(ku0), kh1 = as_half8(ku1);
        half k0a[8] = { kh0.s0, kh0.s1, kh0.s2, kh0.s3, kh0.s4, kh0.s5, kh0.s6, kh0.s7 };
        half k1a[8] = { kh1.s0, kh1.s1, kh1.s2, kh1.s3, kh1.s4, kh1.s5, kh1.s6, kh1.s7 };
        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            half p0 = sub_group_shuffle_xor(k0a[r], 1u);
            half p1 = sub_group_shuffle_xor(k1a[r], 1u);
            if (is_even) {
                slm_K[0][pair_idx][sub * 8 + r] = pack2h(k0a[r], p0);
                slm_K[1][pair_idx][sub * 8 + r] = pack2h(k1a[r], p1);
            }
        }
        half8 vh0 = as_half8(vu0), vh1 = as_half8(vu1);
        slm_V[0][sub * 4 + 0][lane] = pack2h(vh0.s0, vh0.s1);
        slm_V[0][sub * 4 + 1][lane] = pack2h(vh0.s2, vh0.s3);
        slm_V[0][sub * 4 + 2][lane] = pack2h(vh0.s4, vh0.s5);
        slm_V[0][sub * 4 + 3][lane] = pack2h(vh0.s6, vh0.s7);
        slm_V[1][sub * 4 + 0][lane] = pack2h(vh1.s0, vh1.s1);
        slm_V[1][sub * 4 + 1][lane] = pack2h(vh1.s2, vh1.s3);
        slm_V[1][sub * 4 + 2][lane] = pack2h(vh1.s4, vh1.s5);
        slm_V[1][sub * 4 + 3][lane] = pack2h(vh1.s6, vh1.s7);
        barrier(CLK_LOCAL_MEM_FENCE);
        if (!busy) continue;

        float col_r[8];
        #pragma unroll
        for (int chunk = 0; chunk < 4; ++chunk) {
            int start = first + chunk * 16;
            int key_id = start + lane;
            float8 acc = (float8)(0.0f);
            if (start < rows) {
                int col = chunk * 16 + lane;
                uint8 kt0 = (uint8)(slm_K[0][0][col], slm_K[0][1][col], slm_K[0][2][col], slm_K[0][3][col],
                                    slm_K[0][4][col], slm_K[0][5][col], slm_K[0][6][col], slm_K[0][7][col]);
                uint8 kt1 = (uint8)(slm_K[1][0][col], slm_K[1][1][col], slm_K[1][2][col], slm_K[1][3][col],
                                    slm_K[1][4][col], slm_K[1][5][col], slm_K[1][6][col], slm_K[1][7][col]);
                acc = intel_sub_group_f16_f16_matrix_mad_k16(q_a0, as_int8(kt0), acc);
                acc = intel_sub_group_f16_f16_matrix_mad_k16(q_a1, as_int8(kt1), acc);
            }
            float lv[8] = { acc.s0, acc.s1, acc.s2, acc.s3, acc.s4, acc.s5, acc.s6, acc.s7 };
            half pv[8];
            #pragma unroll
            for (int r = 0; r < 8; ++r) {
                float w = vit_weight_1(key_id < tokens ? lv[r] : 0.0f);
                pv[r] = (key_id < tokens) ? convert_half_rte(e4m3_1(w)) : (half)0.0f;
                float w_hi = sub_group_shuffle_xor(w, 8u);
                float pair = hadd(w, w_hi);
                col_r[r] = (chunk == 0) ? pair : hadd(col_r[r], pair);
            }
            if (start < rows) {
                short8 p_a = as_short8((half8)(pv[0], pv[1], pv[2], pv[3], pv[4], pv[5], pv[6], pv[7]));
                int tb = chunk * 8;
                uint8 vb0 = (uint8)(slm_V[0][tb + 0][lane], slm_V[0][tb + 1][lane], slm_V[0][tb + 2][lane], slm_V[0][tb + 3][lane],
                                    slm_V[0][tb + 4][lane], slm_V[0][tb + 5][lane], slm_V[0][tb + 6][lane], slm_V[0][tb + 7][lane]);
                uint8 vb1 = (uint8)(slm_V[1][tb + 0][lane], slm_V[1][tb + 1][lane], slm_V[1][tb + 2][lane], slm_V[1][tb + 3][lane],
                                    slm_V[1][tb + 4][lane], slm_V[1][tb + 5][lane], slm_V[1][tb + 6][lane], slm_V[1][tb + 7][lane]);
                ctx0 = intel_sub_group_f16_f16_matrix_mad_k16(p_a, as_int8(vb0), ctx0);
                ctx1 = intel_sub_group_f16_f16_matrix_mad_k16(p_a, as_int8(vb1), ctx1);
            }
        }
        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            float c0 = sub_group_broadcast(col_r[r], 0), c1 = sub_group_broadcast(col_r[r], 1);
            float c2 = sub_group_broadcast(col_r[r], 2), c3 = sub_group_broadcast(col_r[r], 3);
            float c4 = sub_group_broadcast(col_r[r], 4), c5 = sub_group_broadcast(col_r[r], 5);
            float c6 = sub_group_broadcast(col_r[r], 6), c7 = sub_group_broadcast(col_r[r], 7);
            float even = hadd(hadd(hadd(c0, c2), c4), c6);
            float odd  = hadd(hadd(hadd(c1, c3), c5), c7);
            total_r[r] = hadd(total_r[r], hadd(even, odd));
        }
    }
    if (!busy) return;

    int padding = blocks * 64 - tokens;
    float pad_sub = (padding > 0) ? -hmul(vit_weight_1(0.0f), (float)padding) : 0.0f;
    float rcp[8];
    #pragma unroll
    for (int r = 0; r < 8; ++r) {
        float t = (padding > 0) ? hadd(total_r[r], pad_sub) : total_r[r];
        rcp[r] = half_round(1.0f / t);
    }
    float8 rcp_v = (float8)(rcp[0], rcp[1], rcp[2], rcp[3], rcp[4], rcp[5], rcp[6], rcp[7]);
    float8 o0 = e4m3_8(half_round8(half_round8(ctx0) * rcp_v));
    float8 o1 = e4m3_8(half_round8(half_round8(ctx1) * rcp_v));
    int pitch = heads * 64;
    ushort8 u0 = as_ushort8(convert_half8_rte(o0)), u1 = as_ushort8(convert_half8_rte(o1));
    intel_sub_group_2d_block_write_16b_8r16x1c(Out, pitch, rows, pitch, (int2)(head * 32,      row0), (ushort *)&u0);
    intel_sub_group_2d_block_write_16b_8r16x1c(Out, pitch, rows, pitch, (int2)(head * 32 + 16, row0), (ushort *)&u1);
}

/* ============================================================================
 * 9. Vectorized Unary Fast Paths (float4/half4, 128-bit coalesced!) + Generic Fallback
 * ============================================================================ */

kernel void unary_e4m3_half_v4(global float4 *a, global half4 *c, uint n4) {
    uint i = get_global_id(0);
    if (i >= n4) return;
    c[i] = convert_half4_rte(e4m3_4(a[i]));
}

kernel void unary_pool2_v4(
    global uchar *a_raw, global half4 *c,
    uint H_out, uint W_out, uint src_w, uint ch4, uint a_half)
{
    uint idx = get_global_id(0);
    uint total = H_out * W_out * ch4;
    if (idx >= total) return;
    uint c4 = idx % ch4;
    uint px = idx / ch4;
    uint x = px % W_out, y = px / W_out;
    size_t base = ((size_t)(2u * y) * (size_t)src_w + (size_t)(2u * x)) * (size_t)ch4 + (size_t)c4;
    size_t row = (size_t)src_w * (size_t)ch4;
    float4 v0, v1, v2, v3;
    if (a_half) {
        global half4 *a = (global half4 *)a_raw;
        v0 = convert_float4(a[base]);
        v1 = convert_float4(a[base + row]);
        v2 = convert_float4(a[base + ch4]);
        v3 = convert_float4(a[base + row + ch4]);
    } else {
        global float4 *a = (global float4 *)a_raw;
        v0 = a[base]; v1 = a[base + row]; v2 = a[base + ch4]; v3 = a[base + row + ch4];
    }
    float4 tot = v0 + v1;
    tot += v2;
    tot += v3;
    c[idx] = convert_half4_rte(e4m3_4(tot * 0.25f));
}

kernel void unary_upsample_add_v4(
    global float4 *src, global uchar *skip_raw, global float4 *factors,
    global uchar *target_raw, global half4 *pub_out,
    uint H, uint W, uint src_w, uint ch4, uint flags, int has_pub)
{
    uint idx = get_global_id(0);
    uint total = H * W * ch4;
    if (idx >= total) return;
    uint c4 = idx % ch4;
    uint px = idx / ch4;
    uint x = px % W, y = px / W;
    float4 up = src[((size_t)(y >> 1) * (size_t)src_w + (size_t)(x >> 1)) * (size_t)ch4 + (size_t)c4];
    float4 sk = (flags & 0x10000u) ? convert_float4(((global half4 *)skip_raw)[idx]) : ((global float4 *)skip_raw)[idx];
    float4 scaled = sk * factors[c4];
    float4 merged = up + scaled;
    uint epi = (flags >> 8) & 0xFu;
    float4 outv = (epi != 0u) ? apply_epi_4(epi, merged) : merged;
    if (flags & 0x1000u) ((global half4 *)target_raw)[idx] = convert_half4_rte(outv);
    else                 ((global float4 *)target_raw)[idx] = outv;
    if (has_pub) pub_out[idx] = convert_half4_rte(e4m3_4(merged));
}

kernel void unary_pad_end_v4(
    global uchar *a_raw, global uchar *c_raw,
    uint H, uint W, uint pad_h, uint pad_w, uint ch4, uint a_half, uint narrow)
{
    uint idx = get_global_id(0);
    uint total = pad_h * pad_w * ch4;
    if (idx >= total) return;
    uint c4 = idx % ch4;
    uint px = idx / ch4;
    uint x = px % pad_w, y = px / pad_w;
    float4 v = (float4)(0.0f);
    if (y < H && x < W) {
        size_t si = ((size_t)y * (size_t)W + (size_t)x) * (size_t)ch4 + (size_t)c4;
        v = a_half ? convert_float4(((global half4 *)a_raw)[si]) : ((global float4 *)a_raw)[si];
    }
    if (narrow) ((global half4 *)c_raw)[idx] = convert_half4_rte(v);
    else        ((global float4 *)c_raw)[idx] = v;
}

inline float u_load_a(global uchar *a, uint idx, uint flags) {
    return (flags & 0x8000u) ? (float)(((global half *)a)[idx]) : ((global float *)a)[idx];
}
inline float u_load_b(global uchar *b, uint idx, uint flags) {
    return (flags & 0x10000u) ? (float)(((global half *)b)[idx]) : ((global float *)b)[idx];
}
inline void u_store(global uchar *c, uint idx, float val, uint flags) {
    uint epi = (flags >> 8) & 0xFu;
    if (epi != 0u) val = apply_epi_1(epi, val);
    if (flags & 0x1000u) ((global half *)c)[idx] = convert_half_rte(val);
    else                 ((global float *)c)[idx] = val;
}

kernel void unary_op(
    global uchar *a, global uchar *b, global uchar *c, global float *d, global uchar *second_out,
    uint m, uint n, uint k, uint batch,
    uint sa, uint sb, uint sc, uint flags,
    float p0, int has_second)
{
    uint idx = get_global_id(0);
    if (idx >= m) return;
    uint kind = flags & 0xFFu;
    if (kind == 17u || kind == 18u || kind == 19u) {
        float val = ((global float *)a)[idx];
        if (kind != 18u) val = gate_1(val);
        if (kind != 19u) val = e4m3_1(val);
        ((global half *)c)[idx] = convert_half_rte(val);
        return;
    }
    if (kind == 3u) { ((global half *)c)[idx] = convert_half_rte(((global float *)a)[idx] * p0); return; }
    if (kind == 6u) { u_store(c, idx, (float)(((global half *)a)[idx]) * p0, flags); return; }
    if (kind == 5u) {
        uint at = idx;
        if (flags & 0x4000u) {
            uint ch = n, sz = batch, width = sb, across = sc;
            uint ch_i = idx % ch, rest = idx / ch;
            uint py = rest / width + (k >> 16), px = rest % width + (k & 0xFFFFu);
            at = (((py / sz) * across + px / sz) * sz * sz + (py % sz) * sz + px % sz) * ch + ch_i;
        }
        u_store(c, idx, fma(u_load_b(b, idx, flags), d[idx % n], u_load_a(a, at, flags)), flags);
        return;
    }
    if (kind == 7u || kind == 8u) {
        uint ch = n, sz = batch, height = sa, width = sb, across = sc;
        uint pad_top = k >> 16, pad_left = k & 0xFFFFu;
        uint ch_i = idx % ch, rest = idx / ch;
        if (kind == 7u) {
            uint tok = rest % (sz * sz), win = rest / (sz * sz);
            int y = (int)((win / across) * sz + tok / sz) - (int)pad_top;
            int x = (int)((win % across) * sz + tok % sz) - (int)pad_left;
            u_store(c, idx, (y < 0 || x < 0 || y >= (int)height || x >= (int)width) ? 0.0f : u_load_a(a, ((uint)y * width + (uint)x) * ch + ch_i, flags), flags);
        } else {
            uint x = rest % width, y = rest / width;
            uint py = y + pad_top, px = x + pad_left;
            u_store(c, idx, u_load_a(a, (((py / sz) * across + (px / sz)) * sz * sz + (py % sz) * sz + (px % sz)) * ch + ch_i, flags), flags);
        }
        return;
    }
    if (kind == 12u) {
        uint ch = n, width = sb, ch_i = idx % ch, rest = idx / ch;
        uint x = rest % (width / 2u), y = rest / (width / 2u);
        uint base = ((2u * y) * width + 2u * x) * ch + ch_i;
        float total = u_load_a(a, base, flags) + u_load_a(a, base + width * ch, flags);
        total += u_load_a(a, base + ch, flags); total += u_load_a(a, base + (width + 1u) * ch, flags);
        u_store(c, idx, total * 0.25f, flags);
        return;
    }
    if (kind == 13u) {
        uint ch = n, target_w = sa, src_w = sb, ch_i = idx % ch, rest = idx / ch;
        uint x = rest % target_w, y = rest / target_w;
        u_store(c, idx, u_load_a(a, ((y / 2u) * src_w + (x / 2u)) * ch + ch_i, flags), flags);
        return;
    }
    if (kind == 20u) {
        uint ch = n, target_w = sa, src_w = sb, ch_i = idx % ch, rest = idx / ch;
        uint x = rest % target_w, y = rest / target_w;
        float scaled = u_load_a(a, ((y / 2u) * src_w + (x / 2u)) * ch + ch_i, flags) * d[ch_i];
        float merged = fma(u_load_b(b, idx, flags), d[ch + ch_i], scaled);
        ((global float *)c)[idx] = merged;
        ((global half *)second_out)[idx] = convert_half_rte(e4m3_1(merged));
        return;
    }
    if (kind == 22u) {
        uint ch = n, width = sb, ch_i = idx % ch, rest = idx / ch;
        uint x = rest % (width / 2u), y = rest / (width / 2u);
        uint base = ((2u * y) * width + 2u * x) * ch + ch_i;
        uint t0 = base, t1 = base + width * ch, t2 = base + ch, t3 = base + (width + 1u) * ch;
        float v0 = u_load_a(a, t0, flags), v1 = u_load_a(a, t1, flags), v2 = u_load_a(a, t2, flags), v3 = u_load_a(a, t3, flags);
        float total = v0 + v1; total += v2; total += v3;
        u_store(c, idx, total * 0.25f, flags);
        ((global half *)second_out)[t0] = convert_half_rte(e4m3_1(v0));
        ((global half *)second_out)[t1] = convert_half_rte(e4m3_1(v1));
        ((global half *)second_out)[t2] = convert_half_rte(e4m3_1(v2));
        ((global half *)second_out)[t3] = convert_half_rte(e4m3_1(v3));
        return;
    }
    if (kind == 21u) {
        uint ch = n, target_w = sa, src_w = sb, ch_i = idx % ch, rest = idx / ch;
        uint x = rest % target_w, y = rest / target_w;
        float scaled = u_load_b(b, idx, flags) * d[ch_i];
        float merged = u_load_a(a, ((y / 2u) * src_w + (x / 2u)) * ch + ch_i, flags) + scaled;
        u_store(c, idx, merged, flags);
        if (has_second) ((global half *)second_out)[idx] = convert_half_rte(e4m3_1(merged));
        return;
    }
    if (kind == 16u) {
        uint ch = n, height = sa, width = sb, padded = sc, ch_i = idx % ch, rest = idx / ch;
        uint x = rest % padded, y = rest / padded;
        u_store(c, idx, (y < height && x < width) ? u_load_a(a, (y * width + x) * ch + ch_i, flags) : 0.0f, flags);
        return;
    }
    if (kind == 14u) { u_store(c, idx, u_load_a(a, idx, flags) * d[idx % n], flags); return; }
    if (kind == 15u) { u_store(c, idx, u_load_a(a, idx, flags) + u_load_b(b, idx, flags), flags); return; }
    if (kind == 10u) {
        uint ch = n, heads = batch, tokens = sa, part = sb;
        uint dd = idx % 32u, rest = idx / 32u, tok = rest % tokens; rest /= tokens;
        u_store(c, idx, u_load_a(a, ((rest / heads) * tokens + tok) * 3u * ch + part * ch + (rest % heads) * 32u + dd, flags), flags);
        return;
    }
    if (kind == 11u) {
        uint ch = n, heads = batch, tokens = sa, ch_i = idx % ch, rest = idx / ch;
        uint tok = rest % tokens, w = rest / tokens, at = (w * heads + ch_i / 32u) * tokens + tok;
        float val = u_load_a(a, at * 32u + ch_i % 32u, flags);
        if (flags & 0x20000u) val = half_round(half_round(val) * d[at]);
        u_store(c, idx, val, flags);
        return;
    }
    if (kind == 9u) {
        uint plane = n * n, inside = idx % plane;
        u_store(c, idx, u_load_a(a, idx, flags) + d[((idx / plane) % batch) * plane + inside], flags);
        return;
    }
    float val = u_load_a(a, idx, flags) * p0;
    if (kind == 0u)      u_store(c, idx, e4m3_1(val), flags);
    else if (kind == 1u) u_store(c, idx, gate_1(val), flags);
    else if (kind == 2u) u_store(c, idx, half_round(val), flags);
    else                 u_store(c, idx, val, flags);
}
