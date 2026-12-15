/*
 * opencl_xmx_kernels.cl — High-Performance Bit-Exact Intel Xe2 OpenCL Backend for DLSS-NR
 *
 * Uses cl_intel_subgroup_2d_block_io + cl_intel_subgroup_matrix_multiply_accumulate (DPAS)
 * with Subgroup-16 native register-chaining (DPAS output float8 == DPAS input-A short8).
 *
 * Each program compiles only the entry points selected for its register mode.
 * Keep the groups in sync with kernel_uses_256_grf() in nr_opencl_xe2.c.
 * NR_GRF_256 selects the wide-tile GEMM, QKV and FFN kernels. The remaining
 * kernels use automatic GRF selection.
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

/* The gate rounds each stage to binary16. Keep the polynomial in half registers
 * between the two FP32-accumulating DPAS operations. The two fused steps have
 * the same final gate output for every finite half input (including subnormals). */
inline half8 gate_half8(float8 x) {
    half8 wide = convert_half8_rte(x);
    half8 cl = clamp(wide, (half8)(-4.0h), (half8)(4.0h));
    half8 lin = fma(fabs(cl), (half8)(-0.055908203125h), (half8)(0.447265625h));
    lin = fma(lin, cl, (half8)(0.89453125h));
    return wide * lin;
}

inline float8 gate_8(float8 x) {
    return convert_float8(gate_half8(x));
}

/* Use only for inputs already rounded to half. For an exponent e, adding
 * 1.5 * 2^(e+7) rounds a half to three fraction bits. With -6 <= e <= 8,
 * the largest sum is 49152 + 448, still finite. Keep FP32 for other publishes. */
inline half8 publish_half8(half8 y) {
#ifdef NO_E4M3
    return clamp(y, (half8)(-448.0h), (half8)(448.0h));
#else
    half8 mag = min(fabs(y), (half8)(448.0h));
    ushort8 expbits = as_ushort8(mag) & (ushort8)(0x7c00);
    half8 magic = as_half8(max(expbits, (ushort8)(0x2400)) + (ushort8)(0x1e00));
    half8 rounded = (mag + magic) - magic;
    return select(rounded, -rounded, isless(y, (half8)(0.0h)));
#endif
}

inline half8 gate_publish8(float8 x) {
    return publish_half8(gate_half8(x));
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
    uint8 x = ((r & 0x00FFu) << 7) | ((r & 0xFF00u) << 15);
    return as_int8(x + (x & 0x40004000u));
}

/* Keep the multiply + add in float to preserve the reference double rounding.
 * The reduction tree adds only binary16 operands and rounds after every add. */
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
    half8 scaled = fma(convert_half8_rte(logit), (half8)(0.044921875h), (half8)(1.30078125h));
    half8 affine = clamp(scaled, (half8)(1.03125h), (half8)(1.5693359375h));
    ushort8 bits = as_ushort8(affine);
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

#ifdef NR_GRF_256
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
            uint16 b01;
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(Bb, wb, K, pb, (int2)(tile_n, k), (uint *)&b01);

            acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b01.lo), acc00);
            acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b01.hi), acc01);
            acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b01.lo), acc10);
            acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b01.hi), acc11);
            acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b01.lo), acc20);
            acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b01.hi), acc21);
            acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b01.lo), acc30);
            acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b01.hi), acc31);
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

#else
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
        uint16 b01;
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(B, wb, K, wb, (int2)(tile_n, k), (uint *)&b01);

        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b01.lo), acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b01.hi), acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b01.lo), acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b01.hi), acc11);
        acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b01.lo), acc20);
        acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b01.hi), acc21);
        acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b01.lo), acc30);
        acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b01.hi), acc31);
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
        uint16 b01;
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(B, wb, K, wb, (int2)(tile_n, k), (uint *)&b01);

        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b01.lo), acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), as_int8(b01.hi), acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b01.lo), acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), as_int8(b01.hi), acc11);
        acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b01.lo), acc20);
        acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a2), as_int8(b01.hi), acc21);
        acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b01.lo), acc30);
        acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a3), as_int8(b01.hi), acc31);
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

#endif

/* ============================================================================
 * 4. Pre-VNNI E4M3 Weight GEMMs (256-GRF): plain/res/Split-K AND window-reverse
 * ============================================================================ */

#ifdef NR_GRF_256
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

/* 64x32 Register-Blocked E4M3 GEMM (256-GRF, 16 DPAS per B load/unpack -> 2x fewer B loads & unpacks!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_e4m3_64x32(
    global half *A, global ushort *B_vnni, global uchar *C_raw, global uchar *Skip_raw, global float *Cos,
    int M, int N, int K, uint flags, int sg_n_count)
{
    int sg = get_sub_group_id();
    int sg_x = (sg_n_count == 1) ? 0 : (sg & (sg_n_count - 1));
    int sg_y = (sg_n_count == 1) ? sg : (sg / sg_n_count);
    int wg_m = (get_local_size(0) * get_local_size(1) / 16) / sg_n_count;
    int tile_n = (get_group_id(0) * sg_n_count + sg_x) * 32;
    int tile_m = (get_group_id(1) * wg_m + sg_y) * 64;
    if (tile_m >= M || tile_n >= N) return;

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;
    float8 acc20 = 0.0f, acc21 = 0.0f, acc30 = 0.0f, acc31 = 0.0f;
    float8 acc40 = 0.0f, acc41 = 0.0f, acc50 = 0.0f, acc51 = 0.0f;
    float8 acc60 = 0.0f, acc61 = 0.0f, acc70 = 0.0f, acc71 = 0.0f;
    int wa = K * 2, wb = N * 2, kh = K >> 1;
    for (int p = 0; p < 2; ++p) {
        int kp = p * 16;
        if (kp < K) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(kp, tile_m));
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(kp, tile_m + 32));
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(tile_n, kp >> 1));
        }
    }
    for (int k = 0; k < K; k += 16) {
        if (k + 32 < K) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(k + 32, tile_m));
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(k + 32, tile_m + 32));
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(tile_n, (k + 32) >> 1));
        }
        ushort16 braw;
        intel_sub_group_2d_block_read_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(tile_n, k >> 1), (ushort *)&braw);
        int8 b0 = unpack_e4m3_vnni8(braw.lo);
        int8 b1 = unpack_e4m3_vnni8(braw.hi);

        ushort8 a0, a1;
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 0),  (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 8),  (ushort *)&a1);
        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc11);

        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 16), (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 24), (ushort *)&a1);
        acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc20);
        acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc21);
        acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc30);
        acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc31);

        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 32), (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 40), (ushort *)&a1);
        acc40 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc40);
        acc41 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc41);
        acc50 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc50);
        acc51 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc51);

        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 48), (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, tile_m + 56), (ushort *)&a1);
        acc60 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc60);
        acc61 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc61);
        acc70 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc70);
        acc71 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc71);
    }

    acc00 *= 256.0f; acc01 *= 256.0f; acc10 *= 256.0f; acc11 *= 256.0f;
    acc20 *= 256.0f; acc21 *= 256.0f; acc30 *= 256.0f; acc31 *= 256.0f;
    acc40 *= 256.0f; acc41 *= 256.0f; acc50 *= 256.0f; acc51 *= 256.0f;
    acc60 *= 256.0f; acc61 *= 256.0f; acc70 *= 256.0f; acc71 *= 256.0f;

    int lane = get_sub_group_local_id();
    store_tile_plain_res(acc00, tile_m + 0,  tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc01, tile_m + 0,  tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc10, tile_m + 8,  tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc11, tile_m + 8,  tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc20, tile_m + 16, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc21, tile_m + 16, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc30, tile_m + 24, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc31, tile_m + 24, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc40, tile_m + 32, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc41, tile_m + 32, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc50, tile_m + 40, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc51, tile_m + 40, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc60, tile_m + 48, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc61, tile_m + 48, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc70, tile_m + 56, tile_n + 0,  M, N, lane, C_raw, Skip_raw, Cos, flags);
    store_tile_plain_res(acc71, tile_m + 56, tile_n + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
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

#else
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

#endif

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

#ifndef NR_GRF_256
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

#else
/* 5a2. 64x32 Register-Blocked Bottleneck ViT QKV (256-GRF, 16 DPAS per B load/unpack!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_qkv_vit_e4m3_64x32(
    global half *A, global ushort *B_vnni,
    global half *Q, global half *K_out, global half *V, global float *Scale,
    int M, int channels, int heads, int tokens, int sg_n_count)
{
    int sg = get_sub_group_id();
    int sg_x = (sg_n_count == 1) ? 0 : (sg & (sg_n_count - 1));
    int sg_y = (sg_n_count == 1) ? sg : (sg / sg_n_count);
    int wg_m = (get_local_size(0) * get_local_size(1) / 16) / sg_n_count;
    int col0 = (get_group_id(0) * sg_n_count + sg_x) * 32;
    int row0 = (get_group_id(1) * wg_m + sg_y) * 64;
    int N = channels * 3;
    if (row0 >= M || col0 >= N) return;

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;
    float8 acc20 = 0.0f, acc21 = 0.0f, acc30 = 0.0f, acc31 = 0.0f;
    float8 acc40 = 0.0f, acc41 = 0.0f, acc50 = 0.0f, acc51 = 0.0f;
    float8 acc60 = 0.0f, acc61 = 0.0f, acc70 = 0.0f, acc71 = 0.0f;
    int wa = channels * 2, wb = N * 2, kh = channels >> 1;

    for (int p = 0; p < 2; ++p) {
        int kp = p * 16;
        if (kp < channels) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(kp, row0));
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(kp, row0 + 32));
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, kp >> 1));
        }
    }
    for (int k = 0; k < channels; k += 16) {
        if (k + 32 < channels) {
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(k + 32, row0));
            intel_sub_group_2d_block_prefetch_16b_32r16x1c(A, wa, M, wa, (int2)(k + 32, row0 + 32));
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, (k + 32) >> 1));
        }
        ushort16 braw;
        intel_sub_group_2d_block_read_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, k >> 1), (ushort *)&braw);
        int8 b0 = unpack_e4m3_vnni8(braw.lo);
        int8 b1 = unpack_e4m3_vnni8(braw.hi);

        ushort8 a0, a1;
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 0),  (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 8),  (ushort *)&a1);
        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc11);

        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 16), (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 24), (ushort *)&a1);
        acc20 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc20);
        acc21 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc21);
        acc30 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc30);
        acc31 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc31);

        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 32), (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 40), (ushort *)&a1);
        acc40 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc40);
        acc41 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc41);
        acc50 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc50);
        acc51 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc51);

        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 48), (ushort *)&a0);
        intel_sub_group_2d_block_read_16b_8r16x1c(A, wa, M, wa, (int2)(k, row0 + 56), (ushort *)&a1);
        acc60 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b0, acc60);
        acc61 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0), b1, acc61);
        acc70 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b0, acc70);
        acc71 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1), b1, acc71);
    }

    acc00 *= 256.0f; acc01 *= 256.0f; acc10 *= 256.0f; acc11 *= 256.0f;
    acc20 *= 256.0f; acc21 *= 256.0f; acc30 *= 256.0f; acc31 *= 256.0f;
    acc40 *= 256.0f; acc41 *= 256.0f; acc50 *= 256.0f; acc51 *= 256.0f;
    acc60 *= 256.0f; acc61 *= 256.0f; acc70 *= 256.0f; acc71 *= 256.0f;

    qkv_epilogue_strip(acc00, acc01, row0 + 0,  col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
    qkv_epilogue_strip(acc10, acc11, row0 + 8,  col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
    qkv_epilogue_strip(acc20, acc21, row0 + 16, col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
    qkv_epilogue_strip(acc30, acc31, row0 + 24, col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
    qkv_epilogue_strip(acc40, acc41, row0 + 32, col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
    qkv_epilogue_strip(acc50, acc51, row0 + 40, col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
    qkv_epilogue_strip(acc60, acc61, row0 + 48, col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
    qkv_epilogue_strip(acc70, acc71, row0 + 56, col0, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
}

#endif

#ifndef NR_GRF_256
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

    bool v0 = (wy0 >= 0 && wy0 < H);
    bool v1 = (wy0 + 1 >= 0 && wy0 + 1 < H);
    int wa = channels * 2, wb = N * 2;
    size_t row_stride = (size_t)W * (size_t)channels;
    global half *p0 = Img + (size_t)(v0 ? wy0 : 0) * row_stride;
    global half *p1 = Img + (size_t)(v1 ? (wy0 + 1) : 0) * row_stride;

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;

    for (int p = 0; p < 2; ++p) {
        int kp = p * 16;
        if (kp < channels)
            intel_sub_group_2d_block_prefetch_16b_16r16x2c(W_qkv, wb, channels, wb, (int2)(col0, kp));
    }
    for (int k = 0; k < channels; k += 32) {
        if (k + 32 < channels)
            intel_sub_group_2d_block_prefetch_16b_16r16x2c(W_qkv, wb, channels, wb, (int2)(col0, k + 32));
        ushort16 a0 = (ushort16)(0), a1 = (ushort16)(0);
        if (v0) intel_sub_group_2d_block_read_16b_8r16x2c(p0, wa, W, wa, (int2)(k, wx0), (ushort *)&a0);
        if (v1) intel_sub_group_2d_block_read_16b_8r16x2c(p1, wa, W, wa, (int2)(k, wx0), (ushort *)&a1);
        uint16 b01;
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, wb, channels, wb, (int2)(col0, k), (uint *)&b01);
        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0.lo), as_int8(b01.lo), acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0.lo), as_int8(b01.hi), acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1.lo), as_int8(b01.lo), acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1.lo), as_int8(b01.hi), acc11);
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, wb, channels, wb, (int2)(col0, k + 16), (uint *)&b01);
        acc00 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0.hi), as_int8(b01.lo), acc00);
        acc01 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a0.hi), as_int8(b01.hi), acc01);
        acc10 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1.hi), as_int8(b01.lo), acc10);
        acc11 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a1.hi), as_int8(b01.hi), acc11);
    }

    qkv_epilogue_strip(acc00, acc01, row0 + 0, col0, M, channels, heads, 64, Q, K_out, V, Scale, 0);
    qkv_epilogue_strip(acc10, acc11, row0 + 8, col0, M, channels, heads, 64, Q, K_out, V, Scale, 0);
}

#else
/* 5c. Window-Gathered E4M3 QKV (C=512 Split blocks; 32x32 per SG16, hardware 2D-block zero-pad!) */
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

    bool v0 = (wy0 + 0 >= 0 && wy0 + 0 < H);
    bool v1 = (wy0 + 1 >= 0 && wy0 + 1 < H);
    bool v2 = (wy0 + 2 >= 0 && wy0 + 2 < H);
    bool v3 = (wy0 + 3 >= 0 && wy0 + 3 < H);
    int wa = channels * 2, wb = N * 2, kh = channels >> 1;
    size_t row_stride = (size_t)W * (size_t)channels;
    global half *p0 = Img + (size_t)(v0 ? (wy0 + 0) : 0) * row_stride;
    global half *p1 = Img + (size_t)(v1 ? (wy0 + 1) : 0) * row_stride;
    global half *p2 = Img + (size_t)(v2 ? (wy0 + 2) : 0) * row_stride;
    global half *p3 = Img + (size_t)(v3 ? (wy0 + 3) : 0) * row_stride;

    float8 acc00 = 0.0f, acc01 = 0.0f, acc10 = 0.0f, acc11 = 0.0f;
    float8 acc20 = 0.0f, acc21 = 0.0f, acc30 = 0.0f, acc31 = 0.0f;

    for (int p = 0; p < 2; ++p) {
        int kp = p * 16;
        if (kp < channels)
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, kp >> 1));
    }
    for (int k = 0; k < channels; k += 16) {
        if (k + 32 < channels)
            intel_sub_group_2d_block_prefetch_16b_8r16x2c(B_vnni, wb, kh, wb, (int2)(col0, (k + 32) >> 1));
        ushort8 a0 = (ushort8)(0), a1 = (ushort8)(0), a2 = (ushort8)(0), a3 = (ushort8)(0);
        if (v0) intel_sub_group_2d_block_read_16b_8r16x1c(p0, wa, W, wa, (int2)(k, wx0), (ushort *)&a0);
        if (v1) intel_sub_group_2d_block_read_16b_8r16x1c(p1, wa, W, wa, (int2)(k, wx0), (ushort *)&a1);
        if (v2) intel_sub_group_2d_block_read_16b_8r16x1c(p2, wa, W, wa, (int2)(k, wx0), (ushort *)&a2);
        if (v3) intel_sub_group_2d_block_read_16b_8r16x1c(p3, wa, W, wa, (int2)(k, wx0), (ushort *)&a3);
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
    ushort16 x0, x1, x2, x3;
    intel_sub_group_2d_block_read_16b_8r16x2c(X, wx, M, wx, (int2)(0, tile_m + 0),  (ushort *)&x0);
    intel_sub_group_2d_block_read_16b_8r16x2c(X, wx, M, wx, (int2)(0, tile_m + 8),  (ushort *)&x1);
    intel_sub_group_2d_block_read_16b_8r16x2c(X, wx, M, wx, (int2)(0, tile_m + 16), (ushort *)&x2);
    intel_sub_group_2d_block_read_16b_8r16x2c(X, wx, M, wx, (int2)(0, tile_m + 24), (ushort *)&x3);

    float8 out00 = 0.0f, out01 = 0.0f, out10 = 0.0f, out11 = 0.0f;
    float8 out20 = 0.0f, out21 = 0.0f, out30 = 0.0f, out31 = 0.0f;

    #pragma unroll
    for (int hc = 0; hc < 128; hc += 16) {
        uint8 w1_k0, w1_k1;
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1, ww1, 32, ww1, (int2)(hc, 0),  (uint *)&w1_k0);
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1, ww1, 32, ww1, (int2)(hc, 16), (uint *)&w1_k1);

        float8 h0 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x0.lo), as_int8(w1_k0), (float8)(0.0f));
        h0        = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x0.hi), as_int8(w1_k1), h0);
        float8 h1 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x1.lo), as_int8(w1_k0), (float8)(0.0f));
        h1        = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x1.hi), as_int8(w1_k1), h1);
        float8 h2 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x2.lo), as_int8(w1_k0), (float8)(0.0f));
        h2        = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x2.hi), as_int8(w1_k1), h2);
        float8 h3 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x3.lo), as_int8(w1_k0), (float8)(0.0f));
        h3        = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x3.hi), as_int8(w1_k1), h3);

        short8 a0 = as_short8(gate_publish8(h0));
        short8 a1 = as_short8(gate_publish8(h1));
        short8 a2 = as_short8(gate_publish8(h2));
        short8 a3 = as_short8(gate_publish8(h3));

        uint16 w2_c;
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2, ww2, 128, ww2, (int2)(0, hc), (uint *)&w2_c);

        out00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c.lo), out00);
        out01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c.hi), out01);
        out10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c.lo), out10);
        out11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c.hi), out11);
        out20 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c.lo), out20);
        out21 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c.hi), out21);
        out30 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c.lo), out30);
        out31 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c.hi), out31);
    }

    int lane = get_sub_group_local_id();
    float c0 = Cos[lane], c1 = Cos[16 + lane];
    if (skip_half == 2) {
        /* skip == X: ZERO memory traffic, reuse x0..x3 already hot in registers! */
        out00 = fma(convert_float8(as_half8(x0.lo)), c0, out00); out01 = fma(convert_float8(as_half8(x0.hi)), c1, out01);
        out10 = fma(convert_float8(as_half8(x1.lo)), c0, out10); out11 = fma(convert_float8(as_half8(x1.hi)), c1, out11);
        out20 = fma(convert_float8(as_half8(x2.lo)), c0, out20); out21 = fma(convert_float8(as_half8(x2.hi)), c1, out21);
        out30 = fma(convert_float8(as_half8(x3.lo)), c0, out30); out31 = fma(convert_float8(as_half8(x3.hi)), c1, out31);
    } else if (skip_half == 1) {
        ushort16 s0, s1, s2, s3;
        intel_sub_group_2d_block_read_16b_8r16x2c((global half *)Skip_raw, wx, M, wx, (int2)(0, tile_m + 0),  (ushort *)&s0);
        intel_sub_group_2d_block_read_16b_8r16x2c((global half *)Skip_raw, wx, M, wx, (int2)(0, tile_m + 8),  (ushort *)&s1);
        intel_sub_group_2d_block_read_16b_8r16x2c((global half *)Skip_raw, wx, M, wx, (int2)(0, tile_m + 16), (ushort *)&s2);
        intel_sub_group_2d_block_read_16b_8r16x2c((global half *)Skip_raw, wx, M, wx, (int2)(0, tile_m + 24), (ushort *)&s3);
        out00 = fma(convert_float8(as_half8(s0.lo)), c0, out00); out01 = fma(convert_float8(as_half8(s0.hi)), c1, out01);
        out10 = fma(convert_float8(as_half8(s1.lo)), c0, out10); out11 = fma(convert_float8(as_half8(s1.hi)), c1, out11);
        out20 = fma(convert_float8(as_half8(s2.lo)), c0, out20); out21 = fma(convert_float8(as_half8(s2.hi)), c1, out21);
        out30 = fma(convert_float8(as_half8(s3.lo)), c0, out30); out31 = fma(convert_float8(as_half8(s3.hi)), c1, out31);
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

#endif

#ifndef NR_GRF_256
__attribute__((intel_reqd_sub_group_size(16)))
kernel void ffn_fused_stem(
    global half *Feat, global half *Adapter, global half *W1, global half *W2,
    global float *Cos, global float *Out_f32, int M)
{
    int sg = get_sub_group_id();
    int tile_m = (get_group_id(0) * 8 + sg) * 16;
    if (tile_m >= M) return;
    int lane = get_sub_group_local_id();

    short8 f0, f1;
    if (tile_m + 16 <= M) {
        const global ushort *fp = (const global ushort *)(Feat + (size_t)tile_m * 16u);
        f0 = as_short8(intel_sub_group_block_read_us8(fp));
        f1 = as_short8(intel_sub_group_block_read_us8(fp + 128u));
    } else {
        short fv0[8], fv1[8];
        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            int r0 = tile_m + r, r1 = tile_m + 8 + r;
            fv0[r] = (r0 < M) ? as_short(Feat[(size_t)r0 * 16u + lane]) : (short)0;
            fv1[r] = (r1 < M) ? as_short(Feat[(size_t)r1 * 16u + lane]) : (short)0;
        }
        f0 = (short8)(fv0[0], fv0[1], fv0[2], fv0[3], fv0[4], fv0[5], fv0[6], fv0[7]);
        f1 = (short8)(fv1[0], fv1[1], fv1[2], fv1[3], fv1[4], fv1[5], fv1[6], fv1[7]);
    }

    uint16 ad;
    intel_sub_group_2d_block_read_transform_16b_16r16x2c(Adapter, 64, 16, 64, (int2)(0, 0), (uint *)&ad);

    float8 stem00 = intel_sub_group_f16_f16_matrix_mad_k16(f0, as_int8(ad.lo), (float8)(0.0f));
    float8 stem01 = intel_sub_group_f16_f16_matrix_mad_k16(f0, as_int8(ad.hi), (float8)(0.0f));
    float8 stem10 = intel_sub_group_f16_f16_matrix_mad_k16(f1, as_int8(ad.lo), (float8)(0.0f));
    float8 stem11 = intel_sub_group_f16_f16_matrix_mad_k16(f1, as_int8(ad.hi), (float8)(0.0f));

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

        short8 a0 = as_short8(gate_publish8(h0));
        short8 a1 = as_short8(gate_publish8(h1));

        uint16 w2_c;
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2, 64, 128, 64, (int2)(0, hc), (uint *)&w2_c);

        out00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c.lo), out00);
        out01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c.hi), out01);
        out10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c.lo), out10);
        out11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c.hi), out11);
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

#else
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

    ushort16 s0, s1;
    intel_sub_group_2d_block_read_16b_8r16x2c(Skip, 64, M, 64, (int2)(0, tile_m + 0), (ushort *)&s0);
    intel_sub_group_2d_block_read_16b_8r16x2c(Skip, 64, M, 64, (int2)(0, tile_m + 8), (ushort *)&s1);

    /* Fast path: when W is a multiple of 16 (always true for all 64-aligned network fields!),
     * all 16 pixels share ONE row y and map to 8 contiguous Above pixels via ONE 2D block read! */
    int y = tile_m / W;
    int x0 = tile_m - y * W;
    float8 fa00, fa01, fa10, fa11;
    if (x0 + 16 <= W) {
        size_t abv_row = (size_t)(y >> 1) * (size_t)above_w + (size_t)(x0 >> 1);
        ushort16 au;
        intel_sub_group_2d_block_read_16b_8r16x2c(Above + abv_row * 32u, 64, 8, 64, (int2)(0, 0), (ushort *)&au);
        float8 a0 = convert_float8(as_half8(au.lo));
        float8 a1 = convert_float8(as_half8(au.hi));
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

    float8 m00 = fma(convert_float8(as_half8(s0.lo)), cos0, fa00 * sin0);
    float8 m01 = fma(convert_float8(as_half8(s0.hi)), cos1, fa01 * sin1);
    float8 m10 = fma(convert_float8(as_half8(s1.lo)), cos0, fa10 * sin0);
    float8 m11 = fma(convert_float8(as_half8(s1.hi)), cos1, fa11 * sin1);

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

        short8 a0 = as_short8(gate_publish8(h0));
        short8 a1 = as_short8(gate_publish8(h1));

        uint16 w2_c;
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2, 64, 128, 64, (int2)(0, hc), (uint *)&w2_c);

        out00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c.lo), out00);
        out01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c.hi), out01);
        out10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c.lo), out10);
        out11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c.hi), out11);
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
            uint16 w1k;
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W1g, ww1, C_in, ww1, (int2)(hc, k), (uint *)&w1k);
            h0_0 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x0), as_int8(w1k.lo), h0_0);
            h0_1 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x0), as_int8(w1k.hi), h0_1);
            h1_0 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x1), as_int8(w1k.lo), h1_0);
            h1_1 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x1), as_int8(w1k.hi), h1_1);
            h2_0 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x2), as_int8(w1k.lo), h2_0);
            h2_1 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x2), as_int8(w1k.hi), h2_1);
            h3_0 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x3), as_int8(w1k.lo), h3_0);
            h3_1 = intel_sub_group_f16_f16_matrix_mad_k16(as_short8(x3), as_int8(w1k.hi), h3_1);
        }
        {
            short8 a0 = as_short8(gate_publish8(h0_0));
            short8 a1 = as_short8(gate_publish8(h1_0));
            short8 a2 = as_short8(gate_publish8(h2_0));
            short8 a3 = as_short8(gate_publish8(h3_0));
            uint16 w2_c;
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2g, ww2, H_hid, ww2, (int2)(0, hc), (uint *)&w2_c);
            out00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c.lo), out00);
            out01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c.hi), out01);
            out10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c.lo), out10);
            out11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c.hi), out11);
            out20 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c.lo), out20);
            out21 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c.hi), out21);
            out30 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c.lo), out30);
            out31 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c.hi), out31);
        }
        {
            short8 a0 = as_short8(gate_publish8(h0_1));
            short8 a1 = as_short8(gate_publish8(h1_1));
            short8 a2 = as_short8(gate_publish8(h2_1));
            short8 a3 = as_short8(gate_publish8(h3_1));
            uint16 w2_c;
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2g, ww2, H_hid, ww2, (int2)(0, hc + 16), (uint *)&w2_c);
            out00 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c.lo), out00);
            out01 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2_c.hi), out01);
            out10 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c.lo), out10);
            out11 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2_c.hi), out11);
            out20 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c.lo), out20);
            out21 = intel_sub_group_f16_f16_matrix_mad_k16(a2, as_int8(w2_c.hi), out21);
            out30 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c.lo), out30);
            out31 = intel_sub_group_f16_f16_matrix_mad_k16(a3, as_int8(w2_c.hi), out31);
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

#endif

#ifndef NR_GRF_256
/* Fused Branched FFN + Mix GEMM + Residual for C=64 (16 SGs, 8 KB SLM) and C=128 (32 SGs, 16 KB SLM):
 * Keeps full X row in registers (4x fewer X reads), eliminates ffn16 DRAM + Skip re-read! */
#define DEFINE_FFN_MIX_REG(NAME, C_DIM, G_GROUPS) \
__attribute__((intel_reqd_sub_group_size(16))) \
kernel void NAME( \
    global half *X, global half *W1, global half *W2, global half *W_mix, \
    global uchar *Out_raw, global float *Cos, int M, uint flags) \
{ \
    int sg = get_sub_group_id(), lane = get_sub_group_local_id(); \
    int g = sg >> 3; \
    int sub = sg & 7; \
    int row0 = get_group_id(0) * 64 + sub * 8; \
    local ushort slm_ffn[8][(G_GROUPS) * 2][8][16]; \
    \
    short8 sk0 = (short8)(0), sk1 = (short8)(0); \
    if (row0 < M) { \
        short8 xv[(C_DIM) / 16]; \
        const int wx = (C_DIM) * 2; \
        _Pragma("unroll") \
        for (int gi = 0; gi < (G_GROUPS); ++gi) { \
            ushort16 u; \
            intel_sub_group_2d_block_read_16b_8r16x2c(X, wx, M, wx, (int2)(gi * 32, row0), (ushort *)&u); \
            xv[gi * 2 + 0] = as_short8(u.lo); \
            xv[gi * 2 + 1] = as_short8(u.hi); \
            if (gi == g) { sk0 = xv[gi * 2 + 0]; sk1 = xv[gi * 2 + 1]; } \
        } \
        global half *W1g = W1 + (size_t)g * (size_t)(C_DIM) * 128u; \
        global half *W2g = W2 + (size_t)g * 128u * 32u; \
        float8 out0 = 0.0f, out1 = 0.0f; \
        for (int hc = 0; hc < 128; hc += 32) { \
            float8 h0 = 0.0f, h1 = 0.0f; \
            _Pragma("unroll") \
            for (int k16 = 0; k16 < (C_DIM) / 16; ++k16) { \
                uint16 w1k; \
                intel_sub_group_2d_block_read_transform_16b_16r16x2c(W1g, 256, (C_DIM), 256, (int2)(hc, k16 * 16), (uint *)&w1k); \
                h0 = intel_sub_group_f16_f16_matrix_mad_k16(xv[k16], as_int8(w1k.lo), h0); \
                h1 = intel_sub_group_f16_f16_matrix_mad_k16(xv[k16], as_int8(w1k.hi), h1); \
            } \
            short8 a0 = as_short8(gate_publish8(h0)); \
            short8 a1 = as_short8(gate_publish8(h1)); \
            uint16 w2; \
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2g, 64, 128, 64, (int2)(0, hc), (uint *)&w2); \
            out0 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2.lo), out0); \
            out1 = intel_sub_group_f16_f16_matrix_mad_k16(a0, as_int8(w2.hi), out1); \
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2g, 64, 128, 64, (int2)(0, hc + 16), (uint *)&w2); \
            out0 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2.lo), out0); \
            out1 = intel_sub_group_f16_f16_matrix_mad_k16(a1, as_int8(w2.hi), out1); \
        } \
        ushort8 f0 = as_ushort8(convert_half8_rte(e4m3_8(out0))); \
        ushort8 f1 = as_ushort8(convert_half8_rte(e4m3_8(out1))); \
        intel_sub_group_block_write_us8(&slm_ffn[sub][g * 2 + 0][0][0], f0); \
        intel_sub_group_block_write_us8(&slm_ffn[sub][g * 2 + 1][0][0], f1); \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    if (row0 >= M) return; \
    \
    int col_base = g * 32; \
    const int wm_pitch = (C_DIM) * 2; \
    float8 acc0 = 0.0f, acc1 = 0.0f; \
    _Pragma("unroll") \
    for (int k16 = 0; k16 < (C_DIM) / 16; ++k16) { \
        short8 a_k = as_short8(intel_sub_group_block_read_us8(&slm_ffn[sub][k16][0][0])); \
        uint16 wm; \
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_mix, wm_pitch, (C_DIM), wm_pitch, (int2)(col_base, k16 * 16), (uint *)&wm); \
        acc0 = intel_sub_group_f16_f16_matrix_mad_k16(a_k, as_int8(wm.lo), acc0); \
        acc1 = intel_sub_group_f16_f16_matrix_mad_k16(a_k, as_int8(wm.hi), acc1); \
    } \
    float c0 = Cos[col_base + lane], c1 = Cos[col_base + 16 + lane]; \
    acc0 = fma(convert_float8(as_half8(sk0)), c0, acc0); \
    acc1 = fma(convert_float8(as_half8(sk1)), c1, acc1); \
    uint epi = (flags >> 8) & 0xFu; \
    if (epi != 0u) { acc0 = apply_epi_8(epi, acc0); acc1 = apply_epi_8(epi, acc1); } \
    if ((flags & 0x1000u) != 0u) { \
        ushort8 o0 = as_ushort8(convert_half8_rte(acc0)), o1 = as_ushort8(convert_half8_rte(acc1)); \
        intel_sub_group_2d_block_write_16b_8r16x1c((global half *)Out_raw, (C_DIM) * 2, M, (C_DIM) * 2, (int2)(col_base,      row0), (ushort *)&o0); \
        intel_sub_group_2d_block_write_16b_8r16x1c((global half *)Out_raw, (C_DIM) * 2, M, (C_DIM) * 2, (int2)(col_base + 16, row0), (ushort *)&o1); \
    } else { \
        uint8 o0 = as_uint8(acc0), o1 = as_uint8(acc1); \
        intel_sub_group_2d_block_write_32b_8r16x1c((global float *)Out_raw, (C_DIM) * 4, M, (C_DIM) * 4, (int2)(col_base,      row0), (uint *)&o0); \
        intel_sub_group_2d_block_write_32b_8r16x1c((global float *)Out_raw, (C_DIM) * 4, M, (C_DIM) * 4, (int2)(col_base + 16, row0), (uint *)&o1); \
    } \
}

DEFINE_FFN_MIX_REG(ffn_mix_c64,  64,  2)
DEFINE_FFN_MIX_REG(ffn_mix_c128, 128, 4)

/* ============================================================================
 * 7. Specialized C=32 Fused Window Block Kernels (128-GRF, 8 KB SLM, 1 barrier!)
 *    Shared inline core -> zero code duplication, ZERO cross-mode dead branches!
 * ============================================================================ */

#define WINDOW_BLOCK_CORE_FROM_SKIP(skip0, skip1, W_qkv, W_out, Bias, ResCos, QkvScale, slm_K, slm_V, res0, res1) \
    short8 r0 = as_short8(convert_half8_rte(e4m3_8(skip0))); \
    short8 r1 = as_short8(convert_half8_rte(e4m3_8(skip1))); \
    uint16 w01; \
    float8 q0 = 0.0f, q1 = 0.0f; \
    intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, 192, 32, 192, (int2)(0,  0),  (uint *)&w01); \
    q0 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w01.lo), q0); \
    q1 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w01.hi), q1); \
    intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, 192, 32, 192, (int2)(0,  16), (uint *)&w01); \
    q0 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w01.lo), q0); \
    q1 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w01.hi), q1); \
    float qscale = half_round(QkvScale[0]); \
    short8 q_a0, q_a1; \
    { \
        float8 h0v = half_round8(q0), h1v = half_round8(q1); \
        float a0[8] = { h0v.s0, h0v.s1, h0v.s2, h0v.s3, h0v.s4, h0v.s5, h0v.s6, h0v.s7 }; \
        float a1[8] = { h1v.s0, h1v.s1, h1v.s2, h1v.s3, h1v.s4, h1v.s5, h1v.s6, h1v.s7 }; \
        float rcp[8]; \
        for (int r = 0; r < 8; ++r) rcp[r] = cosine_rcp_sg16(a0[r], a1[r]); \
        float8 rv = (float8)(rcp[0], rcp[1], rcp[2], rcp[3], rcp[4], rcp[5], rcp[6], rcp[7]); \
        q_a0 = as_short8(publish_half8(convert_half8_rte(h0v * rv) * (half)qscale)); \
        q_a1 = as_short8(publish_half8(convert_half8_rte(h1v * rv) * (half)qscale)); \
    } \
    float8 k0 = 0.0f, k1 = 0.0f; \
    intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, 192, 32, 192, (int2)(32, 0),  (uint *)&w01); \
    k0 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w01.lo), k0); \
    k1 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w01.hi), k1); \
    intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, 192, 32, 192, (int2)(32, 16), (uint *)&w01); \
    k0 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w01.lo), k0); \
    k1 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w01.hi), k1); \
    { \
        float8 h0v = half_round8(k0), h1v = half_round8(k1); \
        float a0[8] = { h0v.s0, h0v.s1, h0v.s2, h0v.s3, h0v.s4, h0v.s5, h0v.s6, h0v.s7 }; \
        float a1[8] = { h1v.s0, h1v.s1, h1v.s2, h1v.s3, h1v.s4, h1v.s5, h1v.s6, h1v.s7 }; \
        float rcp[8]; \
        for (int r = 0; r < 8; ++r) rcp[r] = cosine_rcp_sg16(a0[r], a1[r]); \
        float8 rv = (float8)(rcp[0], rcp[1], rcp[2], rcp[3], rcp[4], rcp[5], rcp[6], rcp[7]); \
        half8 kv0v = publish_half8(convert_half8_rte(h0v * rv)); \
        half8 kv1v = publish_half8(convert_half8_rte(h1v * rv)); \
        half k0o[8] = { kv0v.s0, kv0v.s1, kv0v.s2, kv0v.s3, kv0v.s4, kv0v.s5, kv0v.s6, kv0v.s7 }; \
        half k1o[8] = { kv1v.s0, kv1v.s1, kv1v.s2, kv1v.s3, kv1v.s4, kv1v.s5, kv1v.s6, kv1v.s7 }; \
        int pair_idx = lane >> 1; \
        bool is_even = (lane & 1) == 0; \
        for (int r = 0; r < 8; ++r) { \
            half kv0_p = sub_group_shuffle_xor(k0o[r], 1u); \
            half kv1_p = sub_group_shuffle_xor(k1o[r], 1u); \
            if (is_even) { \
                slm_K[0][sub >> 1][pair_idx][(sub & 1) * 8 + r] = pack2h(k0o[r], kv0_p); \
                slm_K[1][sub >> 1][pair_idx][(sub & 1) * 8 + r] = pack2h(k1o[r], kv1_p); \
            } \
        } \
    } \
    float8 v0 = 0.0f, v1 = 0.0f; \
    intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, 192, 32, 192, (int2)(64, 0),  (uint *)&w01); \
    v0 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w01.lo), v0); \
    v1 = intel_sub_group_f16_f16_matrix_mad_k16(r0, as_int8(w01.hi), v1); \
    intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, 192, 32, 192, (int2)(64, 16), (uint *)&w01); \
    v0 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w01.lo), v0); \
    v1 = intel_sub_group_f16_f16_matrix_mad_k16(r1, as_int8(w01.hi), v1); \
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
        uint8 kt0 = intel_sub_group_block_read8(&slm_K[0][kt][0][0]); \
        uint8 kt1 = intel_sub_group_block_read8(&slm_K[1][kt][0][0]); \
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
        short8 p_a = as_short8(publish_half8(w_att[kt] * inv_h)); \
        int tb = kt * 8; \
        uint8 vb0 = intel_sub_group_block_read8(&slm_V[0][tb][0]); \
        uint8 vb1 = intel_sub_group_block_read8(&slm_V[1][tb][0]); \
        ctx0 = intel_sub_group_f16_f16_matrix_mad_k16(p_a, as_int8(vb0), ctx0); \
        ctx1 = intel_sub_group_f16_f16_matrix_mad_k16(p_a, as_int8(vb1), ctx1); \
    } \
    short8 att0 = as_short8(convert_half8_rte(e4m3_8(ctx0))); \
    short8 att1 = as_short8(convert_half8_rte(e4m3_8(ctx1))); \
    float8 proj0 = 0.0f, proj1 = 0.0f; \
    intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_out, 64, 32, 64, (int2)(0, 0),  (uint *)&w01); \
    proj0 = intel_sub_group_f16_f16_matrix_mad_k16(att0, as_int8(w01.lo), proj0); \
    proj1 = intel_sub_group_f16_f16_matrix_mad_k16(att0, as_int8(w01.hi), proj1); \
    intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_out, 64, 32, 64, (int2)(0, 16), (uint *)&w01); \
    proj0 = intel_sub_group_f16_f16_matrix_mad_k16(att1, as_int8(w01.lo), proj0); \
    proj1 = intel_sub_group_f16_f16_matrix_mad_k16(att1, as_int8(w01.hi), proj1); \
    float c0 = ResCos[lane], c1 = ResCos[16 + lane]; \
    float8 res0 = fma(skip0, c0, proj0); \
    float8 res1 = fma(skip1, c1, proj1);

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
    WINDOW_BLOCK_CORE_FROM_SKIP(skip0, skip1, W_qkv, W_out, Bias, ResCos, QkvScale, slm_K, slm_V, res0, res1)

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
    local uint slm_K[2][4][8][16];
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
        struct { uint K[2][4][8][16]; uint V[2][32][16]; } kv;
        float odd_f32[4][8][32];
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
    /* Only odd rows spill to SLM (4 KB vs 8 KB); even rows keep their pixels in registers! */
    if ((sub & 1) != 0) {
        int pair = sub >> 1;
        float f0[8] = { res0.s0, res0.s1, res0.s2, res0.s3, res0.s4, res0.s5, res0.s6, res0.s7 };
        float f1[8] = { res1.s0, res1.s1, res1.s2, res1.s3, res1.s4, res1.s5, res1.s6, res1.s7 };
        #pragma unroll
        for (int t = 0; t < 8; ++t) {
            slm.odd_f32[pair][t][lane]      = f0[t];
            slm.odd_f32[pair][t][16 + lane] = f1[t];
        }
    }
    barrier(CLK_LOCAL_MEM_FENCE);

    if ((sub & 1) == 0 && wy >= 0 && wy < H) {
        int pair = sub >> 1;
        float4 ev0_l = (float4)(res0.s0, res0.s2, res0.s4, res0.s6);
        float4 ev0_r = (float4)(res0.s1, res0.s3, res0.s5, res0.s7);
        float4 od0_l = (float4)(slm.odd_f32[pair][0][lane], slm.odd_f32[pair][2][lane],
                                slm.odd_f32[pair][4][lane], slm.odd_f32[pair][6][lane]);
        float4 od0_r = (float4)(slm.odd_f32[pair][1][lane], slm.odd_f32[pair][3][lane],
                                slm.odd_f32[pair][5][lane], slm.odd_f32[pair][7][lane]);
        float4 t0 = ((ev0_l + od0_l) + ev0_r) + od0_r;
        half4 h0 = convert_half4_rte(e4m3_4(t0 * 0.25f));

        float4 ev1_l = (float4)(res1.s0, res1.s2, res1.s4, res1.s6);
        float4 ev1_r = (float4)(res1.s1, res1.s3, res1.s5, res1.s7);
        float4 od1_l = (float4)(slm.odd_f32[pair][0][16 + lane], slm.odd_f32[pair][2][16 + lane],
                                slm.odd_f32[pair][4][16 + lane], slm.odd_f32[pair][6][16 + lane]);
        float4 od1_r = (float4)(slm.odd_f32[pair][1][16 + lane], slm.odd_f32[pair][3][16 + lane],
                                slm.odd_f32[pair][5][16 + lane], slm.odd_f32[pair][7][16 + lane]);
        float4 t1 = ((ev1_l + od1_l) + ev1_r) + od1_r;
        half4 h1 = convert_half4_rte(e4m3_4(t1 * 0.25f));

        half a0[4] = { h0.s0, h0.s1, h0.s2, h0.s3 };
        half a1[4] = { h1.s0, h1.s1, h1.s2, h1.s3 };
        int hw = W / 2;
        size_t row_base = (size_t)(wy / 2) * (size_t)hw;
        #pragma unroll
        for (int px = 0; px < 4; ++px) {
            int xx = wx0 + 2 * px;
            if (xx >= 0 && xx < W) {
                size_t at = (row_base + (size_t)(xx / 2)) * 32u;
                PoolOut[at + lane]      = a0[px];
                PoolOut[at + 16 + lane] = a1[px];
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
    local uint slm_K[2][4][8][16];
    local uint slm_V[2][32][16];
    int wy = (win / win_cols) * 8 + sub - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    bool interior = (wy >= 0 && wy < H && wx0 >= 0 && wx0 + 8 <= W);

    WINDOW_BLOCK_CORE_F32(ImgIn, W_qkv, W_out, Bias, ResCos, QkvScale, slm_K, slm_V, wy, wx0, interior, res0, res1);

    short8 bo0 = as_short8(convert_half8_rte(res0));
    short8 bo1 = as_short8(convert_half8_rte(res1));
    const global ushort *hwp = (const global ushort *)HeadW;
    ushort8 h0 = intel_sub_group_block_read_us8(hwp);
    ushort8 h1 = intel_sub_group_block_read_us8(hwp + 128u);
    ushort8 h2 = intel_sub_group_block_read_us8(hwp + 256u);
    ushort8 h3 = intel_sub_group_block_read_us8(hwp + 384u);
    int8 hw0 = as_int8((uint8)(
        (uint)h0.s0 | ((uint)h0.s1 << 16), (uint)h0.s2 | ((uint)h0.s3 << 16),
        (uint)h0.s4 | ((uint)h0.s5 << 16), (uint)h0.s6 | ((uint)h0.s7 << 16),
        (uint)h1.s0 | ((uint)h1.s1 << 16), (uint)h1.s2 | ((uint)h1.s3 << 16),
        (uint)h1.s4 | ((uint)h1.s5 << 16), (uint)h1.s6 | ((uint)h1.s7 << 16)));
    int8 hw1 = as_int8((uint8)(
        (uint)h2.s0 | ((uint)h2.s1 << 16), (uint)h2.s2 | ((uint)h2.s3 << 16),
        (uint)h2.s4 | ((uint)h2.s5 << 16), (uint)h2.s6 | ((uint)h2.s7 << 16),
        (uint)h3.s0 | ((uint)h3.s1 << 16), (uint)h3.s2 | ((uint)h3.s3 << 16),
        (uint)h3.s4 | ((uint)h3.s5 << 16), (uint)h3.s6 | ((uint)h3.s7 << 16)));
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
 * 7d. Mega-Fused C=32 (FFN + Window Block) Kernels — 8 SGs/WG (1 row/SG)
 *     Eliminates full-frame FP32 intermediate DRAM round-trips completely!
 * ============================================================================ */

#define FFN_C32_8ROW_ACC(x0_s, x1_s, W1_p, W2_p, out0, out1) do { \
    out0 = (float8)(0.0f); out1 = (float8)(0.0f); \
    for (int hc_ = 0; hc_ < 128; hc_ += 32) { \
        uint16 w1_0_, w1_1_; \
        intel_sub_group_2d_block_read_transform_16b_16r16x2c((W1_p), 256, 32, 256, (int2)(hc_, 0),  (uint *)&w1_0_); \
        intel_sub_group_2d_block_read_transform_16b_16r16x2c((W1_p), 256, 32, 256, (int2)(hc_, 16), (uint *)&w1_1_); \
        float8 h0_ = intel_sub_group_f16_f16_matrix_mad_k16((x0_s), as_int8(w1_0_.lo), (float8)(0.0f)); \
        float8 h1_ = intel_sub_group_f16_f16_matrix_mad_k16((x0_s), as_int8(w1_0_.hi), (float8)(0.0f)); \
        h0_        = intel_sub_group_f16_f16_matrix_mad_k16((x1_s), as_int8(w1_1_.lo), h0_); \
        h1_        = intel_sub_group_f16_f16_matrix_mad_k16((x1_s), as_int8(w1_1_.hi), h1_); \
        short8 a0_ = as_short8(gate_publish8(h0_)); \
        short8 a1_ = as_short8(gate_publish8(h1_)); \
        uint16 w2_; \
        intel_sub_group_2d_block_read_transform_16b_16r16x2c((W2_p), 64, 128, 64, (int2)(0, hc_), (uint *)&w2_); \
        out0 = intel_sub_group_f16_f16_matrix_mad_k16(a0_, as_int8(w2_.lo), out0); \
        out1 = intel_sub_group_f16_f16_matrix_mad_k16(a0_, as_int8(w2_.hi), out1); \
        intel_sub_group_2d_block_read_transform_16b_16r16x2c((W2_p), 64, 128, 64, (int2)(0, hc_ + 16), (uint *)&w2_); \
        out0 = intel_sub_group_f16_f16_matrix_mad_k16(a1_, as_int8(w2_.lo), out0); \
        out1 = intel_sub_group_f16_f16_matrix_mad_k16(a1_, as_int8(w2_.hi), out1); \
    } \
} while (0)

/* Block 0 Mega-Kernel: Fuses ffn_fused_stem + window_block_c32_pool (ZERO FP32 DRAM!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void mega_stem_window_pool(
    global half *Feat, global half *Adapter, global half *W1, global half *W2, global float *FfnCos,
    global half *W_qkv, global half *W_out, global half *SkipOut,
    global float *Bias, global float *ResCos, global float *QkvScale, global half *PoolOut,
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int sub = get_sub_group_id(), lane = get_sub_group_local_id();
    local union {
        struct { uint K[2][4][8][16]; uint V[2][32][16]; } kv;
        float odd_f32[4][8][32];
    } slm;
    int wy = (win / win_cols) * 8 + sub - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    bool interior = (wy >= 0 && wy < H && wx0 >= 0 && wx0 + 8 <= W);

    float8 skip0 = 0.0f, skip1 = 0.0f;
    if (wy >= 0 && wy < H) {
        short8 fa;
        if (interior) {
            fa = as_short8(intel_sub_group_block_read_us8(
                (const global ushort *)(Feat + ((size_t)wy * (size_t)W + (size_t)wx0) * 16u)));
        } else {
            short fv[8];
            global half *rp = Feat + (size_t)wy * (size_t)W * 16u;
            for (int t = 0; t < 8; ++t) {
                int x = wx0 + t;
                fv[t] = (x >= 0 && x < W) ? as_short(rp[(size_t)x * 16u + lane]) : (short)0;
            }
            fa = (short8)(fv[0], fv[1], fv[2], fv[3], fv[4], fv[5], fv[6], fv[7]);
        }
        uint16 ad;
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(Adapter, 64, 16, 64, (int2)(0, 0), (uint *)&ad);
        float8 st0 = intel_sub_group_f16_f16_matrix_mad_k16(fa, as_int8(ad.lo), (float8)(0.0f));
        float8 st1 = intel_sub_group_f16_f16_matrix_mad_k16(fa, as_int8(ad.hi), (float8)(0.0f));
        short8 x0 = as_short8(convert_half8_rte(e4m3_8(st0)));
        short8 x1 = as_short8(convert_half8_rte(e4m3_8(st1)));
        float8 fo0, fo1;
        FFN_C32_8ROW_ACC(x0, x1, W1, W2, fo0, fo1);
        skip0 = fma(st0, FfnCos[lane], fo0);
        skip1 = fma(st1, FfnCos[16 + lane], fo1);
    }

    WINDOW_BLOCK_CORE_FROM_SKIP(skip0, skip1, W_qkv, W_out, Bias, ResCos, QkvScale, slm.kv.K, slm.kv.V, res0, res1);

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
    if ((sub & 1) != 0) {
        int pair = sub >> 1;
        float f0[8] = { res0.s0, res0.s1, res0.s2, res0.s3, res0.s4, res0.s5, res0.s6, res0.s7 };
        float f1[8] = { res1.s0, res1.s1, res1.s2, res1.s3, res1.s4, res1.s5, res1.s6, res1.s7 };
        #pragma unroll
        for (int t = 0; t < 8; ++t) {
            slm.odd_f32[pair][t][lane]      = f0[t];
            slm.odd_f32[pair][t][16 + lane] = f1[t];
        }
    }
    barrier(CLK_LOCAL_MEM_FENCE);

    if ((sub & 1) == 0 && wy >= 0 && wy < H) {
        int pair = sub >> 1;
        float4 ev0_l = (float4)(res0.s0, res0.s2, res0.s4, res0.s6);
        float4 ev0_r = (float4)(res0.s1, res0.s3, res0.s5, res0.s7);
        float4 od0_l = (float4)(slm.odd_f32[pair][0][lane], slm.odd_f32[pair][2][lane],
                                slm.odd_f32[pair][4][lane], slm.odd_f32[pair][6][lane]);
        float4 od0_r = (float4)(slm.odd_f32[pair][1][lane], slm.odd_f32[pair][3][lane],
                                slm.odd_f32[pair][5][lane], slm.odd_f32[pair][7][lane]);
        half4 h0 = convert_half4_rte(e4m3_4((((ev0_l + od0_l) + ev0_r) + od0_r) * 0.25f));

        float4 ev1_l = (float4)(res1.s0, res1.s2, res1.s4, res1.s6);
        float4 ev1_r = (float4)(res1.s1, res1.s3, res1.s5, res1.s7);
        float4 od1_l = (float4)(slm.odd_f32[pair][0][16 + lane], slm.odd_f32[pair][2][16 + lane],
                                slm.odd_f32[pair][4][16 + lane], slm.odd_f32[pair][6][16 + lane]);
        float4 od1_r = (float4)(slm.odd_f32[pair][1][16 + lane], slm.odd_f32[pair][3][16 + lane],
                                slm.odd_f32[pair][5][16 + lane], slm.odd_f32[pair][7][16 + lane]);
        half4 h1 = convert_half4_rte(e4m3_4((((ev1_l + od1_l) + ev1_r) + od1_r) * 0.25f));

        half a0[4] = { h0.s0, h0.s1, h0.s2, h0.s3 };
        half a1[4] = { h1.s0, h1.s1, h1.s2, h1.s3 };
        int hw = W / 2;
        size_t row_base = (size_t)(wy / 2) * (size_t)hw;
        #pragma unroll
        for (int px = 0; px < 4; ++px) {
            int xx = wx0 + 2 * px;
            if (xx >= 0 && xx < W) {
                size_t at = (row_base + (size_t)(xx / 2)) * 32u;
                PoolOut[at + lane]      = a0[px];
                PoolOut[at + 16 + lane] = a1[px];
            }
        }
    }
}

/* Block 70 Mega-Kernel: Fuses ffn_fused_merge + window_block_c32_head (ZERO FP32 DRAM!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void mega_merge_window_head(
    global half *Above, global half *Skip0, global float *SinCos,
    global half *W1, global half *W2, global float *FfnCos,
    global half *W_qkv, global half *W_out, global float *HeadOut,
    global float *Bias, global float *ResCos, global float *QkvScale, global half *HeadW,
    int num_windows, int H, int W, int above_w, int win_cols, int pad_top, int pad_left, int out_cols)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int sub = get_sub_group_id(), lane = get_sub_group_local_id();
    local uint slm_K[2][4][8][16];
    local uint slm_V[2][32][16];
    int wy = (win / win_cols) * 8 + sub - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    bool interior = (wy >= 0 && wy < H && wx0 >= 0 && wx0 + 8 <= W);

    float8 skip0 = 0.0f, skip1 = 0.0f;
    if (wy >= 0 && wy < H) {
        float sin0 = SinCos[lane], sin1 = SinCos[16 + lane];
        float cos0 = SinCos[32 + lane], cos1 = SinCos[48 + lane];
        float8 m0, m1;
        if (interior && ((wx0 & 1) == 0)) {
            ushort16 sk;
            intel_sub_group_2d_block_read_16b_8r16x2c(
                Skip0 + ((size_t)wy * (size_t)W + (size_t)wx0) * 32u, 64, 8, 64, (int2)(0, 0), (ushort *)&sk);
            global half *ap = Above + ((size_t)(wy >> 1) * (size_t)above_w + (size_t)(wx0 >> 1)) * 32u;
            float a00 = (float)ap[0 * 32 + lane], a01 = (float)ap[0 * 32 + 16 + lane];
            float a10 = (float)ap[1 * 32 + lane], a11 = (float)ap[1 * 32 + 16 + lane];
            float a20 = (float)ap[2 * 32 + lane], a21 = (float)ap[2 * 32 + 16 + lane];
            float a30 = (float)ap[3 * 32 + lane], a31 = (float)ap[3 * 32 + 16 + lane];
            m0 = fma(convert_float8(as_half8(sk.lo)), cos0,
                     (float8)(a00, a00, a10, a10, a20, a20, a30, a30) * sin0);
            m1 = fma(convert_float8(as_half8(sk.hi)), cos1,
                     (float8)(a01, a01, a11, a11, a21, a21, a31, a31) * sin1);
        } else {
            float s0v[8], s1v[8], a0v[8], a1v[8];
            global half *srp = Skip0 + (size_t)wy * (size_t)W * 32u;
            global half *arp = Above + (size_t)(wy >> 1) * (size_t)above_w * 32u;
            for (int t = 0; t < 8; ++t) {
                int x = wx0 + t;
                if (x >= 0 && x < W) {
                    s0v[t] = (float)srp[(size_t)x * 32u + lane]; s1v[t] = (float)srp[(size_t)x * 32u + 16 + lane];
                    size_t ax = (size_t)(x >> 1) * 32u;
                    a0v[t] = (float)arp[ax + lane]; a1v[t] = (float)arp[ax + 16 + lane];
                } else { s0v[t] = 0.0f; s1v[t] = 0.0f; a0v[t] = 0.0f; a1v[t] = 0.0f; }
            }
            m0 = fma((float8)(s0v[0], s0v[1], s0v[2], s0v[3], s0v[4], s0v[5], s0v[6], s0v[7]), cos0,
                     (float8)(a0v[0], a0v[1], a0v[2], a0v[3], a0v[4], a0v[5], a0v[6], a0v[7]) * sin0);
            m1 = fma((float8)(s1v[0], s1v[1], s1v[2], s1v[3], s1v[4], s1v[5], s1v[6], s1v[7]), cos1,
                     (float8)(a1v[0], a1v[1], a1v[2], a1v[3], a1v[4], a1v[5], a1v[6], a1v[7]) * sin1);
        }
        short8 x0 = as_short8(convert_half8_rte(e4m3_8(m0)));
        short8 x1 = as_short8(convert_half8_rte(e4m3_8(m1)));
        float8 fo0, fo1;
        FFN_C32_8ROW_ACC(x0, x1, W1, W2, fo0, fo1);
        skip0 = fma(m0, FfnCos[lane], fo0);
        skip1 = fma(m1, FfnCos[16 + lane], fo1);
    }

    WINDOW_BLOCK_CORE_FROM_SKIP(skip0, skip1, W_qkv, W_out, Bias, ResCos, QkvScale, slm_K, slm_V, res0, res1);

    short8 bo0 = as_short8(convert_half8_rte(res0));
    short8 bo1 = as_short8(convert_half8_rte(res1));
    const global ushort *hwp = (const global ushort *)HeadW;
    ushort8 h0 = intel_sub_group_block_read_us8(hwp);
    ushort8 h1 = intel_sub_group_block_read_us8(hwp + 128u);
    ushort8 h2 = intel_sub_group_block_read_us8(hwp + 256u);
    ushort8 h3 = intel_sub_group_block_read_us8(hwp + 384u);
    int8 hw0 = as_int8((uint8)(
        (uint)h0.s0 | ((uint)h0.s1 << 16), (uint)h0.s2 | ((uint)h0.s3 << 16),
        (uint)h0.s4 | ((uint)h0.s5 << 16), (uint)h0.s6 | ((uint)h0.s7 << 16),
        (uint)h1.s0 | ((uint)h1.s1 << 16), (uint)h1.s2 | ((uint)h1.s3 << 16),
        (uint)h1.s4 | ((uint)h1.s5 << 16), (uint)h1.s6 | ((uint)h1.s7 << 16)));
    int8 hw1 = as_int8((uint8)(
        (uint)h2.s0 | ((uint)h2.s1 << 16), (uint)h2.s2 | ((uint)h2.s3 << 16),
        (uint)h2.s4 | ((uint)h2.s5 << 16), (uint)h2.s6 | ((uint)h2.s7 << 16),
        (uint)h3.s0 | ((uint)h3.s1 << 16), (uint)h3.s2 | ((uint)h3.s3 << 16),
        (uint)h3.s4 | ((uint)h3.s5 << 16), (uint)h3.s6 | ((uint)h3.s7 << 16)));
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

/* Blocks 1, 2, 68, 69 Mega-Kernel: Fuses ffn_fused_c32 + window_block_c32_reg */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void mega_ffn_window_c32(
    global half *X, global half *W1, global half *W2, global uchar *FfnSkip_raw, global float *FfnCos,
    global half *W_qkv, global half *W_out, global uchar *Target_raw,
    global float *Bias, global float *ResCos, global float *QkvScale,
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left,
    int ffn_skip_mode, uint wb_flags)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int sub = get_sub_group_id(), lane = get_sub_group_local_id();
    local uint slm_K[2][4][8][16];
    local uint slm_V[2][32][16];
    int wy = (win / win_cols) * 8 + sub - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    bool interior = (wy >= 0 && wy < H && wx0 >= 0 && wx0 + 8 <= W);

    float8 skip0 = 0.0f, skip1 = 0.0f;
    if (wy >= 0 && wy < H) {
        short8 x0, x1;
        if (interior) {
            ushort16 xv;
            intel_sub_group_2d_block_read_16b_8r16x2c(
                X + ((size_t)wy * (size_t)W + (size_t)wx0) * 32u, 64, 8, 64, (int2)(0, 0), (ushort *)&xv);
            x0 = as_short8(xv.lo); x1 = as_short8(xv.hi);
        } else {
            short xv0[8], xv1[8];
            global half *rp = X + (size_t)wy * (size_t)W * 32u;
            for (int t = 0; t < 8; ++t) {
                int x = wx0 + t;
                if (x >= 0 && x < W) { xv0[t] = as_short(rp[(size_t)x * 32u + lane]); xv1[t] = as_short(rp[(size_t)x * 32u + 16 + lane]); }
                else { xv0[t] = 0; xv1[t] = 0; }
            }
            x0 = (short8)(xv0[0], xv0[1], xv0[2], xv0[3], xv0[4], xv0[5], xv0[6], xv0[7]);
            x1 = (short8)(xv1[0], xv1[1], xv1[2], xv1[3], xv1[4], xv1[5], xv1[6], xv1[7]);
        }
        float8 fo0, fo1;
        FFN_C32_8ROW_ACC(x0, x1, W1, W2, fo0, fo1);
        float fc0 = FfnCos[lane], fc1 = FfnCos[16 + lane];
        if (ffn_skip_mode == 2) {
            skip0 = fma(convert_float8(as_half8(x0)), fc0, fo0);
            skip1 = fma(convert_float8(as_half8(x1)), fc1, fo1);
        } else if (ffn_skip_mode == 1) {
            float8 fs0, fs1;
            if (interior) {
                ushort16 sv;
                intel_sub_group_2d_block_read_16b_8r16x2c(
                    ((global half *)FfnSkip_raw) + ((size_t)wy * (size_t)W + (size_t)wx0) * 32u,
                    64, 8, 64, (int2)(0, 0), (ushort *)&sv);
                fs0 = convert_float8(as_half8(sv.lo)); fs1 = convert_float8(as_half8(sv.hi));
            } else {
                float sv0[8], sv1[8];
                global half *sp = ((global half *)FfnSkip_raw) + (size_t)wy * (size_t)W * 32u;
                for (int t = 0; t < 8; ++t) {
                    int x = wx0 + t;
                    if (x >= 0 && x < W) { sv0[t] = (float)sp[(size_t)x * 32u + lane]; sv1[t] = (float)sp[(size_t)x * 32u + 16 + lane]; }
                    else { sv0[t] = 0.0f; sv1[t] = 0.0f; }
                }
                fs0 = (float8)(sv0[0], sv0[1], sv0[2], sv0[3], sv0[4], sv0[5], sv0[6], sv0[7]);
                fs1 = (float8)(sv1[0], sv1[1], sv1[2], sv1[3], sv1[4], sv1[5], sv1[6], sv1[7]);
            }
            skip0 = fma(fs0, fc0, fo0); skip1 = fma(fs1, fc1, fo1);
        } else {
            float8 fs0, fs1;
            if (interior) {
                global float *sp = ((global float *)FfnSkip_raw) + ((size_t)wy * (size_t)W + (size_t)wx0) * 32u;
                uint8 s0, s1;
                intel_sub_group_2d_block_read_32b_8r16x1c(sp, 128, 8, 128, (int2)(0, 0), (uint *)&s0);
                intel_sub_group_2d_block_read_32b_8r16x1c(sp, 128, 8, 128, (int2)(16, 0), (uint *)&s1);
                fs0 = as_float8(s0); fs1 = as_float8(s1);
            } else {
                float sv0[8], sv1[8];
                global float *sp = ((global float *)FfnSkip_raw) + (size_t)wy * (size_t)W * 32u;
                for (int t = 0; t < 8; ++t) {
                    int x = wx0 + t;
                    if (x >= 0 && x < W) { sv0[t] = sp[(size_t)x * 32u + lane]; sv1[t] = sp[(size_t)x * 32u + 16 + lane]; }
                    else { sv0[t] = 0.0f; sv1[t] = 0.0f; }
                }
                fs0 = (float8)(sv0[0], sv0[1], sv0[2], sv0[3], sv0[4], sv0[5], sv0[6], sv0[7]);
                fs1 = (float8)(sv1[0], sv1[1], sv1[2], sv1[3], sv1[4], sv1[5], sv1[6], sv1[7]);
            }
            skip0 = fma(fs0, fc0, fo0); skip1 = fma(fs1, fc1, fo1);
        }
    }

    WINDOW_BLOCK_CORE_FROM_SKIP(skip0, skip1, W_qkv, W_out, Bias, ResCos, QkvScale, slm_K, slm_V, res0, res1);

    uint epi = (wb_flags >> 8) & 0xFu;
    bool narrow = (wb_flags & 0x1000u) != 0u;
    if (epi != 0u) {
        res0 = apply_epi_8(epi, res0);
        res1 = apply_epi_8(epi, res1);
    }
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

/* Encoder Stage-0 Transition Mega-Kernel: Fuses FFN + WindowBlock + E4M3 Skip + 2x2 Pool (ZERO raw_a FP32 DRAM!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void mega_ffn_window_c32_pool(
    global half *X, global half *W1, global half *W2, global uchar *FfnSkip_raw, global float *FfnCos,
    global half *W_qkv, global half *W_out, global half *SkipOut,
    global float *Bias, global float *ResCos, global float *QkvScale, global half *PoolOut,
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left, int ffn_skip_mode)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int sub = get_sub_group_id(), lane = get_sub_group_local_id();
    local union {
        struct { uint K[2][4][8][16]; uint V[2][32][16]; } kv;
        float odd_f32[4][8][32];
    } slm;
    int wy = (win / win_cols) * 8 + sub - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    bool interior = (wy >= 0 && wy < H && wx0 >= 0 && wx0 + 8 <= W);

    float8 skip0 = 0.0f, skip1 = 0.0f;
    if (wy >= 0 && wy < H) {
        short8 x0, x1;
        if (interior) {
            ushort16 xv;
            intel_sub_group_2d_block_read_16b_8r16x2c(
                X + ((size_t)wy * (size_t)W + (size_t)wx0) * 32u, 64, 8, 64, (int2)(0, 0), (ushort *)&xv);
            x0 = as_short8(xv.lo); x1 = as_short8(xv.hi);
        } else {
            short xv0[8], xv1[8];
            global half *rp = X + (size_t)wy * (size_t)W * 32u;
            for (int t = 0; t < 8; ++t) {
                int x = wx0 + t;
                if (x >= 0 && x < W) { xv0[t] = as_short(rp[(size_t)x * 32u + lane]); xv1[t] = as_short(rp[(size_t)x * 32u + 16 + lane]); }
                else { xv0[t] = 0; xv1[t] = 0; }
            }
            x0 = (short8)(xv0[0], xv0[1], xv0[2], xv0[3], xv0[4], xv0[5], xv0[6], xv0[7]);
            x1 = (short8)(xv1[0], xv1[1], xv1[2], xv1[3], xv1[4], xv1[5], xv1[6], xv1[7]);
        }
        float8 fo0, fo1;
        FFN_C32_8ROW_ACC(x0, x1, W1, W2, fo0, fo1);
        float fc0 = FfnCos[lane], fc1 = FfnCos[16 + lane];
        if (ffn_skip_mode == 2) {
            skip0 = fma(convert_float8(as_half8(x0)), fc0, fo0);
            skip1 = fma(convert_float8(as_half8(x1)), fc1, fo1);
        } else if (ffn_skip_mode == 1) {
            float8 fs0, fs1;
            if (interior) {
                ushort16 sv;
                intel_sub_group_2d_block_read_16b_8r16x2c(
                    ((global half *)FfnSkip_raw) + ((size_t)wy * (size_t)W + (size_t)wx0) * 32u,
                    64, 8, 64, (int2)(0, 0), (ushort *)&sv);
                fs0 = convert_float8(as_half8(sv.lo)); fs1 = convert_float8(as_half8(sv.hi));
            } else {
                float sv0[8], sv1[8];
                global half *sp = ((global half *)FfnSkip_raw) + (size_t)wy * (size_t)W * 32u;
                for (int t = 0; t < 8; ++t) {
                    int x = wx0 + t;
                    if (x >= 0 && x < W) { sv0[t] = (float)sp[(size_t)x * 32u + lane]; sv1[t] = (float)sp[(size_t)x * 32u + 16 + lane]; }
                    else { sv0[t] = 0.0f; sv1[t] = 0.0f; }
                }
                fs0 = (float8)(sv0[0], sv0[1], sv0[2], sv0[3], sv0[4], sv0[5], sv0[6], sv0[7]);
                fs1 = (float8)(sv1[0], sv1[1], sv1[2], sv1[3], sv1[4], sv1[5], sv1[6], sv1[7]);
            }
            skip0 = fma(fs0, fc0, fo0); skip1 = fma(fs1, fc1, fo1);
        } else {
            float8 fs0, fs1;
            if (interior) {
                global float *sp = ((global float *)FfnSkip_raw) + ((size_t)wy * (size_t)W + (size_t)wx0) * 32u;
                uint8 s0, s1;
                intel_sub_group_2d_block_read_32b_8r16x1c(sp, 128, 8, 128, (int2)(0, 0), (uint *)&s0);
                intel_sub_group_2d_block_read_32b_8r16x1c(sp, 128, 8, 128, (int2)(16, 0), (uint *)&s1);
                fs0 = as_float8(s0); fs1 = as_float8(s1);
            } else {
                float sv0[8], sv1[8];
                global float *sp = ((global float *)FfnSkip_raw) + (size_t)wy * (size_t)W * 32u;
                for (int t = 0; t < 8; ++t) {
                    int x = wx0 + t;
                    if (x >= 0 && x < W) { sv0[t] = sp[(size_t)x * 32u + lane]; sv1[t] = sp[(size_t)x * 32u + 16 + lane]; }
                    else { sv0[t] = 0.0f; sv1[t] = 0.0f; }
                }
                fs0 = (float8)(sv0[0], sv0[1], sv0[2], sv0[3], sv0[4], sv0[5], sv0[6], sv0[7]);
                fs1 = (float8)(sv1[0], sv1[1], sv1[2], sv1[3], sv1[4], sv1[5], sv1[6], sv1[7]);
            }
            skip0 = fma(fs0, fc0, fo0); skip1 = fma(fs1, fc1, fo1);
        }
    }

    WINDOW_BLOCK_CORE_FROM_SKIP(skip0, skip1, W_qkv, W_out, Bias, ResCos, QkvScale, slm.kv.K, slm.kv.V, res0, res1);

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
    if ((sub & 1) != 0) {
        int pair = sub >> 1;
        float f0[8] = { res0.s0, res0.s1, res0.s2, res0.s3, res0.s4, res0.s5, res0.s6, res0.s7 };
        float f1[8] = { res1.s0, res1.s1, res1.s2, res1.s3, res1.s4, res1.s5, res1.s6, res1.s7 };
        #pragma unroll
        for (int t = 0; t < 8; ++t) {
            slm.odd_f32[pair][t][lane]      = f0[t];
            slm.odd_f32[pair][t][16 + lane] = f1[t];
        }
    }
    barrier(CLK_LOCAL_MEM_FENCE);

    if ((sub & 1) == 0 && wy >= 0 && wy < H) {
        int pair = sub >> 1;
        float4 ev0_l = (float4)(res0.s0, res0.s2, res0.s4, res0.s6);
        float4 ev0_r = (float4)(res0.s1, res0.s3, res0.s5, res0.s7);
        float4 od0_l = (float4)(slm.odd_f32[pair][0][lane], slm.odd_f32[pair][2][lane],
                                slm.odd_f32[pair][4][lane], slm.odd_f32[pair][6][lane]);
        float4 od0_r = (float4)(slm.odd_f32[pair][1][lane], slm.odd_f32[pair][3][lane],
                                slm.odd_f32[pair][5][lane], slm.odd_f32[pair][7][lane]);
        half4 h0 = convert_half4_rte(e4m3_4((((ev0_l + od0_l) + ev0_r) + od0_r) * 0.25f));

        float4 ev1_l = (float4)(res1.s0, res1.s2, res1.s4, res1.s6);
        float4 ev1_r = (float4)(res1.s1, res1.s3, res1.s5, res1.s7);
        float4 od1_l = (float4)(slm.odd_f32[pair][0][16 + lane], slm.odd_f32[pair][2][16 + lane],
                                slm.odd_f32[pair][4][16 + lane], slm.odd_f32[pair][6][16 + lane]);
        float4 od1_r = (float4)(slm.odd_f32[pair][1][16 + lane], slm.odd_f32[pair][3][16 + lane],
                                slm.odd_f32[pair][5][16 + lane], slm.odd_f32[pair][7][16 + lane]);
        half4 h1 = convert_half4_rte(e4m3_4((((ev1_l + od1_l) + ev1_r) + od1_r) * 0.25f));

        half a0[4] = { h0.s0, h0.s1, h0.s2, h0.s3 };
        half a1[4] = { h1.s0, h1.s1, h1.s2, h1.s3 };
        int hw = W / 2;
        size_t row_base = (size_t)(wy / 2) * (size_t)hw;
        #pragma unroll
        for (int px = 0; px < 4; ++px) {
            int xx = wx0 + 2 * px;
            if (xx >= 0 && xx < W) {
                size_t at = (row_base + (size_t)(xx / 2)) * 32u;
                PoolOut[at + lane]      = a0[px];
                PoolOut[at + 16 + lane] = a1[px];
            }
        }
    }
}

/* Decoder Stage-3 Upsample+Add + FFN + WindowBlock Mega-Kernel (eliminates raw_a FP32 + cur FP16 DRAM!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void mega_upsample_ffn_window_c32(
    global float *Above, global uchar *EncSkip_raw, global float *Factors,
    global half *W1, global half *W2, global float *FfnCos,
    global half *W_qkv, global half *W_out, global uchar *Target_raw,
    global float *Bias, global float *ResCos, global float *QkvScale,
    int num_windows, int H, int W, int above_w, int win_cols, int pad_top, int pad_left,
    uint up_flags, uint wb_flags)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int sub = get_sub_group_id(), lane = get_sub_group_local_id();
    local uint slm_K[2][4][8][16];
    local uint slm_V[2][32][16];
    int wy = (win / win_cols) * 8 + sub - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    bool interior = (wy >= 0 && wy < H && wx0 >= 0 && wx0 + 8 <= W);

    float8 skip0 = 0.0f, skip1 = 0.0f;
    if (wy >= 0 && wy < H) {
        float f0 = Factors[lane], f1 = Factors[16 + lane];
        bool sk_half = (up_flags & 0x10000u) != 0u;
        float8 m0, m1;
        if (interior && ((wx0 & 1) == 0)) {
            float8 sk0, sk1;
            if (sk_half) {
                ushort16 sk;
                intel_sub_group_2d_block_read_16b_8r16x2c(
                    ((global half *)EncSkip_raw) + ((size_t)wy * (size_t)W + (size_t)wx0) * 32u,
                    64, 8, 64, (int2)(0, 0), (ushort *)&sk);
                sk0 = convert_float8(as_half8(sk.lo)); sk1 = convert_float8(as_half8(sk.hi));
            } else {
                global float *sp = ((global float *)EncSkip_raw) + ((size_t)wy * (size_t)W + (size_t)wx0) * 32u;
                uint8 s0, s1;
                intel_sub_group_2d_block_read_32b_8r16x1c(sp, 128, 8, 128, (int2)(0, 0), (uint *)&s0);
                intel_sub_group_2d_block_read_32b_8r16x1c(sp, 128, 8, 128, (int2)(16, 0), (uint *)&s1);
                sk0 = as_float8(s0); sk1 = as_float8(s1);
            }
            global float *ap = Above + ((size_t)(wy >> 1) * (size_t)above_w + (size_t)(wx0 >> 1)) * 32u;
            float a00 = ap[0 * 32 + lane], a01 = ap[0 * 32 + 16 + lane];
            float a10 = ap[1 * 32 + lane], a11 = ap[1 * 32 + 16 + lane];
            float a20 = ap[2 * 32 + lane], a21 = ap[2 * 32 + 16 + lane];
            float a30 = ap[3 * 32 + lane], a31 = ap[3 * 32 + 16 + lane];
            float8 sc0 = sk0 * f0, sc1 = sk1 * f1;
            m0 = (float8)(a00, a00, a10, a10, a20, a20, a30, a30) + sc0;
            m1 = (float8)(a01, a01, a11, a11, a21, a21, a31, a31) + sc1;
        } else {
            float s0v[8], s1v[8], a0v[8], a1v[8];
            global float *arp = Above + (size_t)(wy >> 1) * (size_t)above_w * 32u;
            for (int t = 0; t < 8; ++t) {
                int x = wx0 + t;
                if (x >= 0 && x < W) {
                    size_t si = ((size_t)wy * (size_t)W + (size_t)x) * 32u;
                    if (sk_half) {
                        s0v[t] = (float)((global half *)EncSkip_raw)[si + lane];
                        s1v[t] = (float)((global half *)EncSkip_raw)[si + 16 + lane];
                    } else {
                        s0v[t] = ((global float *)EncSkip_raw)[si + lane];
                        s1v[t] = ((global float *)EncSkip_raw)[si + 16 + lane];
                    }
                    size_t ax = (size_t)(x >> 1) * 32u;
                    a0v[t] = arp[ax + lane]; a1v[t] = arp[ax + 16 + lane];
                } else { s0v[t] = 0.0f; s1v[t] = 0.0f; a0v[t] = 0.0f; a1v[t] = 0.0f; }
            }
            float8 sc0 = (float8)(s0v[0], s0v[1], s0v[2], s0v[3], s0v[4], s0v[5], s0v[6], s0v[7]) * f0;
            float8 sc1 = (float8)(s1v[0], s1v[1], s1v[2], s1v[3], s1v[4], s1v[5], s1v[6], s1v[7]) * f1;
            m0 = (float8)(a0v[0], a0v[1], a0v[2], a0v[3], a0v[4], a0v[5], a0v[6], a0v[7]) + sc0;
            m1 = (float8)(a1v[0], a1v[1], a1v[2], a1v[3], a1v[4], a1v[5], a1v[6], a1v[7]) + sc1;
        }
        short8 x0 = as_short8(convert_half8_rte(e4m3_8(m0)));
        short8 x1 = as_short8(convert_half8_rte(e4m3_8(m1)));
        float8 fo0, fo1;
        FFN_C32_8ROW_ACC(x0, x1, W1, W2, fo0, fo1);
        skip0 = fma(m0, FfnCos[lane], fo0);
        skip1 = fma(m1, FfnCos[16 + lane], fo1);
    }

    WINDOW_BLOCK_CORE_FROM_SKIP(skip0, skip1, W_qkv, W_out, Bias, ResCos, QkvScale, slm_K, slm_V, res0, res1);

    uint epi = (wb_flags >> 8) & 0xFu;
    bool narrow = (wb_flags & 0x1000u) != 0u;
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

/* ============================================================================
 * 7e. Wide Fused Window Blocks for C=64 (2 heads, 16 SGs, 16 KB SLM)
 *     and C=128 (4 heads, 32 SGs, 32 KB SLM) — ZERO Q/K/V/Merged DRAM!
 * ============================================================================ */

#define WINDOW_BLOCK_WIDE_CORE(C_DIM, H_HEADS) \
    int win = get_group_id(0); \
    if (win >= num_windows) return; \
    int sg = get_sub_group_id(), lane = get_sub_group_local_id(); \
    int head = sg >> 3; \
    int sub  = sg & 7; \
    local union { \
        struct { uint K[H_HEADS][2][4][8][16]; uint V[H_HEADS][2][32][16]; } kv; \
        ushort att[8][H_HEADS * 2][8][16]; \
        float odd_f32[H_HEADS][4][8][32]; \
    } slm; \
    int wy = (win / win_cols) * 8 + sub - pad_top; \
    int wx0 = (win % win_cols) * 8 - pad_left; \
    bool interior = (wy >= 0 && wy < H && wx0 >= 0 && wx0 + 8 <= W); \
    \
    short8 xv[C_DIM / 16]; \
    if (wy >= 0 && wy < H) { \
        global half *rp = Img + (size_t)wy * (size_t)W * (size_t)(C_DIM); \
        _Pragma("unroll") \
        for (int g = 0; g < (H_HEADS); ++g) { \
            ushort16 u; \
            intel_sub_group_2d_block_read_16b_8r16x2c(rp, (C_DIM) * 2, W, (C_DIM) * 2, (int2)(g * 32, wx0), (ushort *)&u); \
            xv[g * 2 + 0] = as_short8(u.lo); \
            xv[g * 2 + 1] = as_short8(u.hi); \
        } \
    } else { \
        _Pragma("unroll") \
        for (int c16 = 0; c16 < (C_DIM) / 16; ++c16) xv[c16] = (short8)(0); \
    } \
    short8 sk0 = (short8)(0), sk1 = (short8)(0); \
    _Pragma("unroll") \
    for (int g = 0; g < (H_HEADS); ++g) { \
        if (g == head) { sk0 = xv[g * 2 + 0]; sk1 = xv[g * 2 + 1]; } \
    } \
    \
    const int wq_pitch = (C_DIM) * 6; \
    int col_q = head * 32; \
    int col_k = (C_DIM) + head * 32; \
    int col_v = (C_DIM) * 2 + head * 32; \
    uint16 w01; \
    \
    float8 q0 = 0.0f, q1 = 0.0f; \
    _Pragma("unroll") \
    for (int c16 = 0; c16 < (C_DIM) / 16; ++c16) { \
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, wq_pitch, (C_DIM), wq_pitch, (int2)(col_q, c16 * 16), (uint *)&w01); \
        q0 = intel_sub_group_f16_f16_matrix_mad_k16(xv[c16], as_int8(w01.lo), q0); \
        q1 = intel_sub_group_f16_f16_matrix_mad_k16(xv[c16], as_int8(w01.hi), q1); \
    } \
    float qscale = half_round(QkvScale[head]); \
    short8 q_a0, q_a1; \
    { \
        float8 h0v = half_round8(q0), h1v = half_round8(q1); \
        float a0[8] = { h0v.s0, h0v.s1, h0v.s2, h0v.s3, h0v.s4, h0v.s5, h0v.s6, h0v.s7 }; \
        float a1[8] = { h1v.s0, h1v.s1, h1v.s2, h1v.s3, h1v.s4, h1v.s5, h1v.s6, h1v.s7 }; \
        float rcp[8]; \
        for (int r = 0; r < 8; ++r) rcp[r] = cosine_rcp_sg16(a0[r], a1[r]); \
        float8 rv = (float8)(rcp[0], rcp[1], rcp[2], rcp[3], rcp[4], rcp[5], rcp[6], rcp[7]); \
        q_a0 = as_short8(publish_half8(convert_half8_rte(h0v * rv) * (half)qscale)); \
        q_a1 = as_short8(publish_half8(convert_half8_rte(h1v * rv) * (half)qscale)); \
    } \
    \
    float8 k0 = 0.0f, k1 = 0.0f; \
    _Pragma("unroll") \
    for (int c16 = 0; c16 < (C_DIM) / 16; ++c16) { \
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, wq_pitch, (C_DIM), wq_pitch, (int2)(col_k, c16 * 16), (uint *)&w01); \
        k0 = intel_sub_group_f16_f16_matrix_mad_k16(xv[c16], as_int8(w01.lo), k0); \
        k1 = intel_sub_group_f16_f16_matrix_mad_k16(xv[c16], as_int8(w01.hi), k1); \
    } \
    { \
        float8 h0v = half_round8(k0), h1v = half_round8(k1); \
        float a0[8] = { h0v.s0, h0v.s1, h0v.s2, h0v.s3, h0v.s4, h0v.s5, h0v.s6, h0v.s7 }; \
        float a1[8] = { h1v.s0, h1v.s1, h1v.s2, h1v.s3, h1v.s4, h1v.s5, h1v.s6, h1v.s7 }; \
        float rcp[8]; \
        for (int r = 0; r < 8; ++r) rcp[r] = cosine_rcp_sg16(a0[r], a1[r]); \
        float8 rv = (float8)(rcp[0], rcp[1], rcp[2], rcp[3], rcp[4], rcp[5], rcp[6], rcp[7]); \
        half8 kv0v = publish_half8(convert_half8_rte(h0v * rv)); \
        half8 kv1v = publish_half8(convert_half8_rte(h1v * rv)); \
        half k0o[8] = { kv0v.s0, kv0v.s1, kv0v.s2, kv0v.s3, kv0v.s4, kv0v.s5, kv0v.s6, kv0v.s7 }; \
        half k1o[8] = { kv1v.s0, kv1v.s1, kv1v.s2, kv1v.s3, kv1v.s4, kv1v.s5, kv1v.s6, kv1v.s7 }; \
        int pair_idx = lane >> 1; \
        bool is_even = (lane & 1) == 0; \
        for (int r = 0; r < 8; ++r) { \
            half kv0_p = sub_group_shuffle_xor(k0o[r], 1u); \
            half kv1_p = sub_group_shuffle_xor(k1o[r], 1u); \
            if (is_even) { \
                slm.kv.K[head][0][sub >> 1][pair_idx][(sub & 1) * 8 + r] = pack2h(k0o[r], kv0_p); \
                slm.kv.K[head][1][sub >> 1][pair_idx][(sub & 1) * 8 + r] = pack2h(k1o[r], kv1_p); \
            } \
        } \
    } \
    \
    float8 v0 = 0.0f, v1 = 0.0f; \
    _Pragma("unroll") \
    for (int c16 = 0; c16 < (C_DIM) / 16; ++c16) { \
        intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_qkv, wq_pitch, (C_DIM), wq_pitch, (int2)(col_v, c16 * 16), (uint *)&w01); \
        v0 = intel_sub_group_f16_f16_matrix_mad_k16(xv[c16], as_int8(w01.lo), v0); \
        v1 = intel_sub_group_f16_f16_matrix_mad_k16(xv[c16], as_int8(w01.hi), v1); \
    } \
    half8 hv0 = convert_half8_rte(e4m3_8(v0)); \
    half8 hv1 = convert_half8_rte(e4m3_8(v1)); \
    slm.kv.V[head][0][sub * 4 + 0][lane] = pack2h(hv0.s0, hv0.s1); \
    slm.kv.V[head][0][sub * 4 + 1][lane] = pack2h(hv0.s2, hv0.s3); \
    slm.kv.V[head][0][sub * 4 + 2][lane] = pack2h(hv0.s4, hv0.s5); \
    slm.kv.V[head][0][sub * 4 + 3][lane] = pack2h(hv0.s6, hv0.s7); \
    slm.kv.V[head][1][sub * 4 + 0][lane] = pack2h(hv1.s0, hv1.s1); \
    slm.kv.V[head][1][sub * 4 + 1][lane] = pack2h(hv1.s2, hv1.s3); \
    slm.kv.V[head][1][sub * 4 + 2][lane] = pack2h(hv1.s4, hv1.s5); \
    slm.kv.V[head][1][sub * 4 + 3][lane] = pack2h(hv1.s6, hv1.s7); \
    barrier(CLK_LOCAL_MEM_FENCE); \
    \
    global float *BiasH = Bias + (size_t)head * 4096u; \
    half8 w_att[4]; \
    float8 row_sum = 0.0f; \
    _Pragma("unroll") \
    for (int kt = 0; kt < 4; ++kt) { \
        uint8 kt0 = intel_sub_group_block_read8(&slm.kv.K[head][0][kt][0][0]); \
        uint8 kt1 = intel_sub_group_block_read8(&slm.kv.K[head][1][kt][0][0]); \
        float8 logit = intel_sub_group_f16_f16_matrix_mad_k16(q_a0, as_int8(kt0), (float8)(0.0f)); \
        logit        = intel_sub_group_f16_f16_matrix_mad_k16(q_a1, as_int8(kt1), logit); \
        uint8 bias_u; \
        intel_sub_group_2d_block_read_32b_8r16x1c(BiasH, 256, 64, 256, (int2)(kt * 16, sub * 8), (uint *)&bias_u); \
        logit += as_float8(bias_u); \
        w_att[kt] = window_weight_h8(logit); \
        row_sum += convert_float8(w_att[kt]); \
    } \
    row_sum = sg_reduce_add8(row_sum); \
    half8 inv_h = convert_half8_rte((float8)(1.0f) / half_round8(row_sum)); \
    \
    float8 ctx0 = 0.0f, ctx1 = 0.0f; \
    _Pragma("unroll") \
    for (int kt = 0; kt < 4; ++kt) { \
        short8 p_a = as_short8(publish_half8(w_att[kt] * inv_h)); \
        int tb = kt * 8; \
        uint8 vb0 = intel_sub_group_block_read8(&slm.kv.V[head][0][tb][0]); \
        uint8 vb1 = intel_sub_group_block_read8(&slm.kv.V[head][1][tb][0]); \
        ctx0 = intel_sub_group_f16_f16_matrix_mad_k16(p_a, as_int8(vb0), ctx0); \
        ctx1 = intel_sub_group_f16_f16_matrix_mad_k16(p_a, as_int8(vb1), ctx1); \
    } \
    ushort8 att0 = as_ushort8(convert_half8_rte(e4m3_8(ctx0))); \
    ushort8 att1 = as_ushort8(convert_half8_rte(e4m3_8(ctx1))); \
    barrier(CLK_LOCAL_MEM_FENCE); \
    intel_sub_group_block_write_us8(&slm.att[sub][head * 2 + 0][0][0], att0); \
    intel_sub_group_block_write_us8(&slm.att[sub][head * 2 + 1][0][0], att1); \
    barrier(CLK_LOCAL_MEM_FENCE); \
    \
    float8 res0 = 0.0f, res1 = 0.0f; \
    if (wy >= 0 && wy < H) { \
        float8 proj0 = 0.0f, proj1 = 0.0f; \
        const int wo_pitch = (C_DIM) * 2; \
        _Pragma("unroll") \
        for (int c16 = 0; c16 < (C_DIM) / 16; ++c16) { \
            short8 a_k = as_short8(intel_sub_group_block_read_us8(&slm.att[sub][c16][0][0])); \
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W_out, wo_pitch, (C_DIM), wo_pitch, (int2)(col_q, c16 * 16), (uint *)&w01); \
            proj0 = intel_sub_group_f16_f16_matrix_mad_k16(a_k, as_int8(w01.lo), proj0); \
            proj1 = intel_sub_group_f16_f16_matrix_mad_k16(a_k, as_int8(w01.hi), proj1); \
        } \
        float c0 = ResCos[col_q + lane], c1 = ResCos[col_q + 16 + lane]; \
        res0 = fma(convert_float8(as_half8(sk0)), c0, proj0); \
        res1 = fma(convert_float8(as_half8(sk1)), c1, proj1); \
    }

#define DEFINE_WINDOW_BLOCK_WIDE(NAME, C_DIM, H_HEADS) \
__attribute__((intel_reqd_sub_group_size(16))) \
kernel void NAME( \
    global half *Img, global half *W_qkv, global half *W_out, global uchar *Target_raw, \
    global float *Bias, global float *ResCos, global float *QkvScale, \
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left, uint flags) \
{ \
    WINDOW_BLOCK_WIDE_CORE(C_DIM, H_HEADS) \
    if (wy < 0 || wy >= H) return; \
    uint epi = (flags >> 8) & 0xFu; \
    bool narrow = (flags & 0x1000u) != 0u; \
    if (epi != 0u) { res0 = apply_epi_8(epi, res0); res1 = apply_epi_8(epi, res1); } \
    if (interior) { \
        size_t base_px = (size_t)wy * (size_t)W + (size_t)wx0; \
        if (narrow) { \
            global half *dp = ((global half *)Target_raw) + base_px * (size_t)(C_DIM); \
            ushort8 o0 = as_ushort8(convert_half8_rte(res0)), o1 = as_ushort8(convert_half8_rte(res1)); \
            intel_sub_group_2d_block_write_16b_8r16x1c(dp, (C_DIM) * 2, 8, (C_DIM) * 2, (int2)(col_q,      0), (ushort *)&o0); \
            intel_sub_group_2d_block_write_16b_8r16x1c(dp, (C_DIM) * 2, 8, (C_DIM) * 2, (int2)(col_q + 16, 0), (ushort *)&o1); \
        } else { \
            global float *dp = ((global float *)Target_raw) + base_px * (size_t)(C_DIM); \
            uint8 o0 = as_uint8(res0), o1 = as_uint8(res1); \
            intel_sub_group_2d_block_write_32b_8r16x1c(dp, (C_DIM) * 4, 8, (C_DIM) * 4, (int2)(col_q,      0), (uint *)&o0); \
            intel_sub_group_2d_block_write_32b_8r16x1c(dp, (C_DIM) * 4, 8, (C_DIM) * 4, (int2)(col_q + 16, 0), (uint *)&o1); \
        } \
    } else { \
        float o0[8] = { res0.s0, res0.s1, res0.s2, res0.s3, res0.s4, res0.s5, res0.s6, res0.s7 }; \
        float o1[8] = { res1.s0, res1.s1, res1.s2, res1.s3, res1.s4, res1.s5, res1.s6, res1.s7 }; \
        for (int t = 0; t < 8; ++t) { \
            int x = wx0 + t; \
            if (x >= 0 && x < W) { \
                size_t idx = ((size_t)wy * (size_t)W + (size_t)x) * (size_t)(C_DIM) + (size_t)col_q; \
                if (narrow) { ((global half *)Target_raw)[idx + lane] = convert_half_rte(o0[t]); ((global half *)Target_raw)[idx + 16 + lane] = convert_half_rte(o1[t]); } \
                else        { ((global float *)Target_raw)[idx + lane] = o0[t]; ((global float *)Target_raw)[idx + 16 + lane] = o1[t]; } \
            } \
        } \
    } \
}

#define DEFINE_WINDOW_BLOCK_WIDE_POOL(NAME, C_DIM, H_HEADS) \
__attribute__((intel_reqd_sub_group_size(16))) \
kernel void NAME( \
    global half *Img, global half *W_qkv, global half *W_out, global half *SkipOut, \
    global float *Bias, global float *ResCos, global float *QkvScale, global half *PoolOut, \
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left) \
{ \
    WINDOW_BLOCK_WIDE_CORE(C_DIM, H_HEADS) \
    if (wy >= 0 && wy < H) { \
        half8 pub0 = convert_half8_rte(e4m3_8(res0)); \
        half8 pub1 = convert_half8_rte(e4m3_8(res1)); \
        if (interior) { \
            global half *dp = SkipOut + ((size_t)wy * (size_t)W + (size_t)wx0) * (size_t)(C_DIM); \
            ushort8 o0 = as_ushort8(pub0), o1 = as_ushort8(pub1); \
            intel_sub_group_2d_block_write_16b_8r16x1c(dp, (C_DIM) * 2, 8, (C_DIM) * 2, (int2)(col_q,      0), (ushort *)&o0); \
            intel_sub_group_2d_block_write_16b_8r16x1c(dp, (C_DIM) * 2, 8, (C_DIM) * 2, (int2)(col_q + 16, 0), (ushort *)&o1); \
        } else { \
            half o0[8] = { pub0.s0, pub0.s1, pub0.s2, pub0.s3, pub0.s4, pub0.s5, pub0.s6, pub0.s7 }; \
            half o1[8] = { pub1.s0, pub1.s1, pub1.s2, pub1.s3, pub1.s4, pub1.s5, pub1.s6, pub1.s7 }; \
            global half *rp = SkipOut + (size_t)wy * (size_t)W * (size_t)(C_DIM); \
            for (int t = 0; t < 8; ++t) { \
                int x = wx0 + t; \
                if (x >= 0 && x < W) { \
                    size_t idx = (size_t)x * (size_t)(C_DIM) + (size_t)col_q; \
                    rp[idx + lane] = o0[t]; rp[idx + 16 + lane] = o1[t]; \
                } \
            } \
        } \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    if ((sub & 1) != 0) { \
        int pair = sub >> 1; \
        float f0[8] = { res0.s0, res0.s1, res0.s2, res0.s3, res0.s4, res0.s5, res0.s6, res0.s7 }; \
        float f1[8] = { res1.s0, res1.s1, res1.s2, res1.s3, res1.s4, res1.s5, res1.s6, res1.s7 }; \
        _Pragma("unroll") \
        for (int t = 0; t < 8; ++t) { \
            slm.odd_f32[head][pair][t][lane]      = f0[t]; \
            slm.odd_f32[head][pair][t][16 + lane] = f1[t]; \
        } \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    if ((sub & 1) == 0 && wy >= 0 && wy < H) { \
        int pair = sub >> 1; \
        float4 ev0_l = (float4)(res0.s0, res0.s2, res0.s4, res0.s6); \
        float4 ev0_r = (float4)(res0.s1, res0.s3, res0.s5, res0.s7); \
        float4 od0_l = (float4)(slm.odd_f32[head][pair][0][lane], slm.odd_f32[head][pair][2][lane], \
                                slm.odd_f32[head][pair][4][lane], slm.odd_f32[head][pair][6][lane]); \
        float4 od0_r = (float4)(slm.odd_f32[head][pair][1][lane], slm.odd_f32[head][pair][3][lane], \
                                slm.odd_f32[head][pair][5][lane], slm.odd_f32[head][pair][7][lane]); \
        half4 h0 = convert_half4_rte(e4m3_4((((ev0_l + od0_l) + ev0_r) + od0_r) * 0.25f)); \
        float4 ev1_l = (float4)(res1.s0, res1.s2, res1.s4, res1.s6); \
        float4 ev1_r = (float4)(res1.s1, res1.s3, res1.s5, res1.s7); \
        float4 od1_l = (float4)(slm.odd_f32[head][pair][0][16 + lane], slm.odd_f32[head][pair][2][16 + lane], \
                                slm.odd_f32[head][pair][4][16 + lane], slm.odd_f32[head][pair][6][16 + lane]); \
        float4 od1_r = (float4)(slm.odd_f32[head][pair][1][16 + lane], slm.odd_f32[head][pair][3][16 + lane], \
                                slm.odd_f32[head][pair][5][16 + lane], slm.odd_f32[head][pair][7][16 + lane]); \
        half4 h1 = convert_half4_rte(e4m3_4((((ev1_l + od1_l) + ev1_r) + od1_r) * 0.25f)); \
        half a0[4] = { h0.s0, h0.s1, h0.s2, h0.s3 }; \
        half a1[4] = { h1.s0, h1.s1, h1.s2, h1.s3 }; \
        int hw = W / 2; \
        size_t row_base = (size_t)(wy / 2) * (size_t)hw; \
        _Pragma("unroll") \
        for (int px = 0; px < 4; ++px) { \
            int xx = wx0 + 2 * px; \
            if (xx >= 0 && xx < W) { \
                size_t at = (row_base + (size_t)(xx / 2)) * (size_t)(C_DIM) + (size_t)col_q; \
                PoolOut[at + lane]      = a0[px]; \
                PoolOut[at + 16 + lane] = a1[px]; \
            } \
        } \
    } \
}

DEFINE_WINDOW_BLOCK_WIDE(window_block_c64,  64,  2)
DEFINE_WINDOW_BLOCK_WIDE(window_block_c128, 128, 4)
DEFINE_WINDOW_BLOCK_WIDE_POOL(window_block_c64_pool,  64,  2)
DEFINE_WINDOW_BLOCK_WIDE_POOL(window_block_c128_pool, 128, 4)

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
    local uint slm_K[2][4][8][16];
    local uint slm_V[2][32][16];

    size_t base = (size_t)batch * 64u * 32u;
    global half *Qb = Q + base, *Kb = K + base, *Vb = V + base;

    ushort16 ku, vu, qu;
    intel_sub_group_2d_block_read_16b_8r16x2c(Kb, 64, 64, 64, (int2)(0, sub * 8), (ushort *)&ku);
    intel_sub_group_2d_block_read_16b_8r16x2c(Vb, 64, 64, 64, (int2)(0, sub * 8), (ushort *)&vu);
    intel_sub_group_2d_block_read_16b_8r16x2c(Qb, 64, 64, 64, (int2)(0, sub * 8), (ushort *)&qu);

    half8 kh0 = as_half8(ku.lo), kh1 = as_half8(ku.hi);
    half k0a[8] = { kh0.s0, kh0.s1, kh0.s2, kh0.s3, kh0.s4, kh0.s5, kh0.s6, kh0.s7 };
    half k1a[8] = { kh1.s0, kh1.s1, kh1.s2, kh1.s3, kh1.s4, kh1.s5, kh1.s6, kh1.s7 };
    int pair_idx = lane >> 1;
    bool is_even = (lane & 1) == 0;
    #pragma unroll
    for (int r = 0; r < 8; ++r) {
        half p0 = sub_group_shuffle_xor(k0a[r], 1u);
        half p1 = sub_group_shuffle_xor(k1a[r], 1u);
        if (is_even) {
            slm_K[0][sub >> 1][pair_idx][(sub & 1) * 8 + r] = pack2h(k0a[r], p0);
            slm_K[1][sub >> 1][pair_idx][(sub & 1) * 8 + r] = pack2h(k1a[r], p1);
        }
    }
    half8 vh0 = as_half8(vu.lo), vh1 = as_half8(vu.hi);
    slm_V[0][sub * 4 + 0][lane] = pack2h(vh0.s0, vh0.s1);
    slm_V[0][sub * 4 + 1][lane] = pack2h(vh0.s2, vh0.s3);
    slm_V[0][sub * 4 + 2][lane] = pack2h(vh0.s4, vh0.s5);
    slm_V[0][sub * 4 + 3][lane] = pack2h(vh0.s6, vh0.s7);
    slm_V[1][sub * 4 + 0][lane] = pack2h(vh1.s0, vh1.s1);
    slm_V[1][sub * 4 + 1][lane] = pack2h(vh1.s2, vh1.s3);
    slm_V[1][sub * 4 + 2][lane] = pack2h(vh1.s4, vh1.s5);
    slm_V[1][sub * 4 + 3][lane] = pack2h(vh1.s6, vh1.s7);
    short8 q_a0 = as_short8(qu.lo), q_a1 = as_short8(qu.hi);

    barrier(CLK_LOCAL_MEM_FENCE);

    int head = batch % heads;
    global float *BiasH = has_bias ? (Bias + (size_t)head * 4096u) : (global float *)0;
    half8 w_att[4];
    float8 row_sum = 0.0f;
    #pragma unroll
    for (int kt = 0; kt < 4; ++kt) {
        uint8 kt0 = intel_sub_group_block_read8(&slm_K[0][kt][0][0]);
        uint8 kt1 = intel_sub_group_block_read8(&slm_K[1][kt][0][0]);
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
        short8 p_a = as_short8(publish_half8(w_att[kt] * inv_h));
        int tb = kt * 8;
        uint8 vb0 = intel_sub_group_block_read8(&slm_V[0][tb][0]);
        uint8 vb1 = intel_sub_group_block_read8(&slm_V[1][tb][0]);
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
    local uint slm_K[2][4][8][16];
    local uint slm_V[2][32][16];

    size_t plane = (size_t)head * (size_t)rows * 32u;
    global half *Qh = Q + plane, *Kh = K + plane, *Vh = V + plane;

    short8 q_a0 = (short8)(0), q_a1 = (short8)(0);
    if (busy) {
        ushort16 qu;
        intel_sub_group_2d_block_read_16b_8r16x2c(Qh, 64, rows, 64, (int2)(0, row0), (ushort *)&qu);
        q_a0 = as_short8(qu.lo); q_a1 = as_short8(qu.hi);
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
        ushort16 ku = (ushort16)(0), vu = (ushort16)(0);
        if (k_row0 < rows) {
            intel_sub_group_2d_block_read_16b_8r16x2c(Kh, 64, rows, 64, (int2)(0, k_row0), (ushort *)&ku);
            intel_sub_group_2d_block_read_16b_8r16x2c(Vh, 64, rows, 64, (int2)(0, k_row0), (ushort *)&vu);
        }
        half8 kh0 = as_half8(ku.lo), kh1 = as_half8(ku.hi);
        half k0a[8] = { kh0.s0, kh0.s1, kh0.s2, kh0.s3, kh0.s4, kh0.s5, kh0.s6, kh0.s7 };
        half k1a[8] = { kh1.s0, kh1.s1, kh1.s2, kh1.s3, kh1.s4, kh1.s5, kh1.s6, kh1.s7 };
        #pragma unroll
        for (int r = 0; r < 8; ++r) {
            half p0 = sub_group_shuffle_xor(k0a[r], 1u);
            half p1 = sub_group_shuffle_xor(k1a[r], 1u);
            if (is_even) {
                slm_K[0][sub >> 1][pair_idx][(sub & 1) * 8 + r] = pack2h(k0a[r], p0);
                slm_K[1][sub >> 1][pair_idx][(sub & 1) * 8 + r] = pack2h(k1a[r], p1);
            }
        }
        half8 vh0 = as_half8(vu.lo), vh1 = as_half8(vu.hi);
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
                uint8 kt0 = intel_sub_group_block_read8(&slm_K[0][chunk][0][0]);
                uint8 kt1 = intel_sub_group_block_read8(&slm_K[1][chunk][0][0]);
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
                uint8 vb0 = intel_sub_group_block_read8(&slm_V[0][tb][0]);
                uint8 vb1 = intel_sub_group_block_read8(&slm_V[1][tb][0]);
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

/* Fused FP32 -> E4M3 FP16 Skip + 2x2 Pool (reads each 2x2 FP32 quad ONCE instead of TWICE!) */
kernel void unary_publish_pool2_v4(
    global float4 *a, global half4 *skip_out, global half4 *pool_out,
    uint H_out, uint W_out, uint src_w, uint ch4)
{
    uint idx = get_global_id(0);
    uint total = H_out * W_out * ch4;
    if (idx >= total) return;
    uint c4 = idx % ch4;
    uint px = idx / ch4;
    uint x = px % W_out, y = px / W_out;
    size_t base = ((size_t)(2u * y) * (size_t)src_w + (size_t)(2u * x)) * (size_t)ch4 + (size_t)c4;
    size_t row = (size_t)src_w * (size_t)ch4;
    float4 v0 = a[base];
    float4 v1 = a[base + row];
    float4 v2 = a[base + ch4];
    float4 v3 = a[base + row + ch4];
    skip_out[base]           = convert_half4_rte(e4m3_4(v0));
    skip_out[base + row]     = convert_half4_rte(e4m3_4(v1));
    skip_out[base + ch4]     = convert_half4_rte(e4m3_4(v2));
    skip_out[base + row + ch4] = convert_half4_rte(e4m3_4(v3));
    float4 tot = v0 + v1;
    tot += v2;
    tot += v3;
    pool_out[idx] = convert_half4_rte(e4m3_4(tot * 0.25f));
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
#endif /* !NR_GRF_256 */
