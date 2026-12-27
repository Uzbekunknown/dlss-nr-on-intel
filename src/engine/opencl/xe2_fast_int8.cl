/*
 * xe2_fast_int8.cl — Fast-Mode (XMX_OPENCL=fast / -DNO_E4M3=1) Intel Xe2 OpenCL Kernels
 *
 * Appended after xe2_kernels.cl only when NO_E4M3 is enabled. Provides Blocked-B W8A8 INT8
 * DPAS GEMMs, fused C=256/512/1024 FFNs, 8-bit Q_i8/K_i8/V_e4m3 QKV & attention, and
 * weight/activation/bias packers. Exact mode (XMX_OPENCL=1) never compiles this unit.
 */
#ifdef NO_E4M3

inline float fast_reduce_max8_f(float8 v) {
    uint lane = get_sub_group_local_id();
    bool b4 = (lane & 4u) != 0u;
    float t0 = fmax(b4 ? v.s4 : v.s0, sub_group_shuffle_xor(b4 ? v.s0 : v.s4, 4u));
    float t1 = fmax(b4 ? v.s5 : v.s1, sub_group_shuffle_xor(b4 ? v.s1 : v.s5, 4u));
    float t2 = fmax(b4 ? v.s6 : v.s2, sub_group_shuffle_xor(b4 ? v.s2 : v.s6, 4u));
    float t3 = fmax(b4 ? v.s7 : v.s3, sub_group_shuffle_xor(b4 ? v.s3 : v.s7, 4u));
    bool b2 = (lane & 2u) != 0u;
    float o0 = fmax(b2 ? t2 : t0, sub_group_shuffle_xor(b2 ? t0 : t2, 2u));
    float o1 = fmax(b2 ? t3 : t1, sub_group_shuffle_xor(b2 ? t1 : t3, 2u));
    bool b1 = (lane & 1u) != 0u;
    float s = fmax(b1 ? o1 : o0, sub_group_shuffle_xor(b1 ? o0 : o1, 1u));
    return fmax(s, sub_group_shuffle_xor(s, 8u));
}

inline short8 pack_8x32_i8(char8 q0, char8 q1, uint lane) {
    uint2 u0 = as_uint2(q0), u1 = as_uint2(q1);
    uint a0 = sub_group_shuffle_xor(u0.x, 1u), a1 = sub_group_shuffle_xor(u0.y, 1u);
    uint b0 = sub_group_shuffle_xor(u1.x, 1u), b1 = sub_group_shuffle_xor(u1.y, 1u);
    bool odd = (lane & 1u) != 0u;
    uchar4 L0 = as_uchar4(odd ? b0 : u0.x), H0 = as_uchar4(odd ? u1.x : a0);
    uchar4 L1 = as_uchar4(odd ? b1 : u0.y), H1 = as_uchar4(odd ? u1.y : a1);
    uint p01 = as_uint((uchar4)(L0.s0, H0.s0, L0.s1, H0.s1));
    uint p23 = as_uint((uchar4)(L0.s2, H0.s2, L0.s3, H0.s3));
    uint p45 = as_uint((uchar4)(L1.s0, H1.s0, L1.s1, H1.s1));
    uint p67 = as_uint((uchar4)(L1.s2, H1.s2, L1.s3, H1.s3));
    uint src = ((lane & 7u) << 1) | (lane >> 3);
    return as_short8((uint4)(
        sub_group_shuffle(p01, src), sub_group_shuffle(p23, src),
        sub_group_shuffle(p45, src), sub_group_shuffle(p67, src)));
}

inline ushort4 pack_e4m3_rows4(float8 v) {
    half8 h = clamp(convert_half8_rte(v), (half8)(-448.0h), (half8)(448.0h)) * (half8)(0.00390625h);
    ushort8 u = as_ushort8(h);
    ushort8 e = ((u & (ushort8)(0x8000u)) >> 8) | (((u & (ushort8)(0x7FFFu)) + (ushort8)(0x0040u)) >> 7);
    return (ushort4)(e.s0 | (e.s1 << 8), e.s2 | (e.s3 << 8), e.s4 | (e.s5 << 8), e.s6 | (e.s7 << 8));
}

inline uint4 unpack_e4m3_vnni4(ushort4 raw) {
    uint4 r = convert_uint4(raw);
    uint4 x = ((r & 0x00FFu) << 7) | ((r & 0xFF00u) << 15);
    return x + (x & 0x40004000u);
}

inline void store_keys_i8_from_short8(local uint keys[4][8][16], short8 k_s, int sub, uint lane) {
    uint4 p = as_uint4(k_s), n;
    #pragma unroll
    for (int i = 0; i < 4; ++i)
        n[i] = sub_group_shuffle_xor(p[i], 1u);
    if ((lane & 1u) == 0u) {
        ushort16 pair = (ushort16)(as_ushort8(k_s), as_ushort8(n));
        vstore8(as_uint8(pair.s08192a3b4c5d6e7f), sub & 1, &keys[sub >> 1][lane >> 1][0]);
    }
}

inline void quant64_to_dpas(
    float8 v0, float8 v1, float8 v2, float8 v3,
    short8 *out_q0, short8 *out_q1, float8 *out_sc, uint lane)
{
    float pk = fast_reduce_max8_f(fmax(fmax(fabs(v0), fabs(v1)), fmax(fabs(v2), fabs(v3))));
    float sc = fmax(1e-10f, pk) * (1.0f / 127.0f);
    float inv = native_recip(sc);
    *out_sc = (float8)(
        sub_group_broadcast(sc, 0), sub_group_broadcast(sc, 1),
        sub_group_broadcast(sc, 2), sub_group_broadcast(sc, 3),
        sub_group_broadcast(sc, 4), sub_group_broadcast(sc, 5),
        sub_group_broadcast(sc, 6), sub_group_broadcast(sc, 7));
    float8 inv8 = (float8)(
        sub_group_broadcast(inv, 0), sub_group_broadcast(inv, 1),
        sub_group_broadcast(inv, 2), sub_group_broadcast(inv, 3),
        sub_group_broadcast(inv, 4), sub_group_broadcast(inv, 5),
        sub_group_broadcast(inv, 6), sub_group_broadcast(inv, 7));
    *out_q0 = pack_8x32_i8(convert_char8_sat_rte(v0 * inv8), convert_char8_sat_rte(v1 * inv8), lane);
    *out_q1 = pack_8x32_i8(convert_char8_sat_rte(v2 * inv8), convert_char8_sat_rte(v3 * inv8), lane);
}

#ifndef NR_GRF_256

/* 8b. Fast-mode 8-bit Q_i8, K_i8, V_e4m3 Window Attention (128-GRF, 50% QKV DRAM, 4 i8 DPAS!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void window_attention_8b(
    global ushort *Q_i8, global ushort *K_i8, global ushort *V_e4,
    global half *Bias, global float *Scale, global half *Out,
    int batches, int heads)
{
    int batch = get_group_id(0);
    if (batch >= batches) return;
    int sub = get_sub_group_id();
    uint lane = (uint)get_sub_group_local_id();
    local uint slm_K[4][8][16];
    local uint slm_V[2][32][16];

    size_t base_i8 = (size_t)batch * 64u * 16u;
    ushort8 ku, qu;
    ushort4 v0, v1;
    intel_sub_group_2d_block_read_16b_8r16x1c(K_i8 + base_i8, 32, 64, 32, (int2)(0, sub * 8), (ushort *)&ku);
    intel_sub_group_2d_block_read_16b_4r16x1c(V_e4 + base_i8, 64, 32, 64, (int2)(0,  sub * 4), (ushort *)&v0);
    intel_sub_group_2d_block_read_16b_4r16x1c(V_e4 + base_i8, 64, 32, 64, (int2)(16, sub * 4), (ushort *)&v1);
    intel_sub_group_2d_block_read_16b_8r16x1c(Q_i8 + base_i8, 32, 64, 32, (int2)(0, sub * 8), (ushort *)&qu);

    store_keys_i8_from_short8(slm_K, as_short8(ku), sub, lane);
    intel_sub_group_block_write4(&slm_V[0][sub * 4][0], unpack_e4m3_vnni4(v0));
    intel_sub_group_block_write4(&slm_V[1][sub * 4][0], unpack_e4m3_vnni4(v1));
    short8 qa = as_short8(qu);
    barrier(CLK_LOCAL_MEM_FENCE);

    int head = batch % heads;
    global half *BiasH = Bias + (size_t)head * 4096u;
    float qk_sc = Scale[head] * (1.0f / 16129.0f);
    half8 w_att[4];
    float8 row_sum = 0.0f;
    #pragma unroll
    for (int kt = 0; kt < 4; kt += 2) {
        ushort16 bh;
        intel_sub_group_2d_block_read_16b_8r16x2c(BiasH, 128, 64, 128, (int2)(kt * 16, sub * 8), (ushort *)&bh);
        uint8 kt0 = intel_sub_group_block_read8(&slm_K[kt][0][0]);
        int8 d0 = intel_sub_group_i8_i8_matrix_mad_k32(qa, as_int8(kt0), (int8)0);
        w_att[kt] = window_weight_h8_bias(convert_float8(d0) * qk_sc, as_half8(bh.lo));
        row_sum += convert_float8(w_att[kt]);
        uint8 kt1 = intel_sub_group_block_read8(&slm_K[kt + 1][0][0]);
        int8 d1 = intel_sub_group_i8_i8_matrix_mad_k32(qa, as_int8(kt1), (int8)0);
        w_att[kt + 1] = window_weight_h8_bias(convert_float8(d1) * qk_sc, as_half8(bh.hi));
        row_sum += convert_float8(w_att[kt + 1]);
    }
    half8 inv_h = inv_half_reduce_sum8(row_sum);

    float8 ctx0 = 0.0f, ctx1 = 0.0f;
    #pragma unroll
    for (int kt = 0; kt < 4; ++kt) {
        short8 pa = as_short8(w_att[kt] * inv_h);
        int tb = kt * 8;
        uint8 vb0 = intel_sub_group_block_read8(&slm_V[0][tb][0]);
        uint8 vb1 = intel_sub_group_block_read8(&slm_V[1][tb][0]);
        ctx0 = intel_sub_group_f16_f16_matrix_mad_k16(pa, as_int8(vb0), ctx0);
        ctx1 = intel_sub_group_f16_f16_matrix_mad_k16(pa, as_int8(vb1), ctx1);
    }

    int win = batch / heads;
    int channels = heads * 32;
    global half *dp = Out + (size_t)win * 64u * (size_t)channels;
    ushort8 o0 = as_ushort8(convert_half8_rte(ctx0 * 256.0f));
    ushort8 o1 = as_ushort8(convert_half8_rte(ctx1 * 256.0f));
    int pitch = channels * 2;
    intel_sub_group_2d_block_write_16b_8r16x1c(dp, pitch, 64, pitch, (int2)(head * 32,      sub * 8), (ushort *)&o0);
    intel_sub_group_2d_block_write_16b_8r16x1c(dp, pitch, 64, pitch, (int2)(head * 32 + 16, sub * 8), (ushort *)&o1);
}

/* 8c. Fast-mode 8-bit Q_i8, K_i8, V_e4m3 Global ViT Attention (128-GRF, 4 i8 DPAS!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void global_attention_8b(
    global ushort *Q_i8, global ushort *K_i8, global ushort *V_e4,
    global float *Scale, global half *Out,
    int rows, int tokens, int heads)
{
    int head = get_group_id(1);
    int sub = get_sub_group_id();
    uint lane = (uint)get_sub_group_local_id();
    int row0 = get_group_id(0) * 64 + sub * 8;
    bool busy = (row0 < rows);
    local uint slm_K[4][8][16];
    local uint slm_V[2][32][16];

    size_t plane_i8 = (size_t)head * (size_t)rows * 16u;
    short8 qa = (short8)(0);
    if (busy) {
        ushort8 qu;
        intel_sub_group_2d_block_read_16b_8r16x1c(Q_i8 + plane_i8, 32, rows, 32, (int2)(0, row0), (ushort *)&qu);
        qa = as_short8(qu);
    }

    float qk_sc = Scale[head] * (VIT_ROOT / 16129.0f);
    int blocks = (rows + 63) / 64;
    float total_f = 0.0f;
    float8 ctx0 = 0.0f, ctx1 = 0.0f;

    for (int blk = 0; blk < blocks; ++blk) {
        int first = blk * 64;
        barrier(CLK_LOCAL_MEM_FENCE);
        int kr = first + sub * 8;
        ushort8 ku = (ushort8)(0);
        ushort4 v0 = (ushort4)(0), v1 = (ushort4)(0);
        if (kr < rows) {
            intel_sub_group_2d_block_read_16b_8r16x1c(K_i8 + plane_i8, 32, rows, 32, (int2)(0, kr), (ushort *)&ku);
            intel_sub_group_2d_block_read_16b_4r16x1c(V_e4 + plane_i8, 64, rows >> 1, 64, (int2)(0,  kr >> 1), (ushort *)&v0);
            intel_sub_group_2d_block_read_16b_4r16x1c(V_e4 + plane_i8, 64, rows >> 1, 64, (int2)(16, kr >> 1), (ushort *)&v1);
        }
        store_keys_i8_from_short8(slm_K, as_short8(ku), sub, lane);
        intel_sub_group_block_write4(&slm_V[0][sub * 4][0], unpack_e4m3_vnni4(v0));
        intel_sub_group_block_write4(&slm_V[1][sub * 4][0], unpack_e4m3_vnni4(v1));
        barrier(CLK_LOCAL_MEM_FENCE);
        if (!busy) continue;

        float8 col_f = 0.0f;
        #pragma unroll
        for (int chunk = 0; chunk < 4; ++chunk) {
            int start = first + chunk * 16;
            int key_id = start + (int)lane;
            float8 acc = (float8)(0.0f);
            if (start < rows) {
                uint8 kt = intel_sub_group_block_read8(&slm_K[chunk][0][0]);
                int8 d = intel_sub_group_i8_i8_matrix_mad_k32(qa, as_int8(kt), (int8)0);
                acc = convert_float8(d) * qk_sc;
            }
            half8 w = (key_id < tokens) ? vit_weight_h8(acc) : (half8)(0.0h);
            col_f += convert_float8(w);
            if (start < rows) {
                short8 pa = as_short8(w);
                int tb = chunk * 8;
                uint8 vb0 = intel_sub_group_block_read8(&slm_V[0][tb][0]);
                uint8 vb1 = intel_sub_group_block_read8(&slm_V[1][tb][0]);
                ctx0 = intel_sub_group_f16_f16_matrix_mad_k16(pa, as_int8(vb0), ctx0);
                ctx1 = intel_sub_group_f16_f16_matrix_mad_k16(pa, as_int8(vb1), ctx1);
            }
        }
        total_f += fast_reduce_sum8_f(col_f);
    }
    if (!busy) return;

    float rl = native_recip(total_f) * 256.0f;
    float8 rcp_v = (float8)(
        sub_group_broadcast(rl, 0), sub_group_broadcast(rl, 1),
        sub_group_broadcast(rl, 2), sub_group_broadcast(rl, 3),
        sub_group_broadcast(rl, 4), sub_group_broadcast(rl, 5),
        sub_group_broadcast(rl, 6), sub_group_broadcast(rl, 7));
    int pitch = heads * 64;
    ushort8 u0 = as_ushort8(convert_half8_rte(ctx0 * rcp_v));
    ushort8 u1 = as_ushort8(convert_half8_rte(ctx1 * rcp_v));
    intel_sub_group_2d_block_write_16b_8r16x1c(Out, pitch, rows, pitch, (int2)(head * 32,      row0), (ushort *)&u0);
    intel_sub_group_2d_block_write_16b_8r16x1c(Out, pitch, rows, pitch, (int2)(head * 32 + 16, row0), (ushort *)&u1);
}

kernel void pack_bias_h16(global const float *src, global half *dst, uint n) {
    uint i = get_global_id(0);
    if (i < n) dst[i] = convert_half_rte(fma(src[i], 0.044921875f, 1.30078125f));
}

inline float4 i8_weight4(global const ushort *w, int n, int k4, int N, int packed_e4m3) {
    if (!packed_e4m3) {
        global const half *h = ((global const half *)w) + (size_t)(4 * k4) * (size_t)N + (size_t)n;
        return convert_float4((half4)(h[0], h[N], h[2 * N], h[3 * N]));
    }
    ushort2 v = (ushort2)(w[(size_t)(2 * k4) * (size_t)N + (size_t)n],
                          w[(size_t)(2 * k4 + 1) * (size_t)N + (size_t)n]);
    ushort4 bits = convert_ushort4(as_uchar4(v)) << (ushort)7;
    return convert_float4(as_half4(bits + (bits & (ushort)0x4000))) * 256.0f;
}

/* Pack row-major FP16 or Pre-VNNI E4M3 weights [G, K, N] into Blocked-B INT8
 * layout [G, N/32, K/32, 2, 8, 16] uint32 for linear 1024B block_read8 loads. */
kernel void pack_weights_i8_blk(
    global const ushort *w, global uint *dst, global float *scales,
    int N, int K, int packed_e4m3)
{
    int n = get_global_id(0);
    if (n >= N) return;
    int g = get_group_id(1);
    w += (size_t)g * (size_t)(packed_e4m3 ? (K >> 1) : K) * (size_t)N;
    dst += (size_t)g * (size_t)(N >> 5) * (size_t)(K >> 5) * 256u;
    scales += (size_t)g * (size_t)N;

    float4 peak = (float4)(0.0f);
    int k4_n = K >> 2;
    for (int k4 = 0; k4 < k4_n; ++k4)
        peak = fmax(peak, fabs(i8_weight4(w, n, k4, N, packed_e4m3)));
    float2 p2 = fmax(peak.lo, peak.hi);
    float sc = fmax(1e-10f, fmax(p2.x, p2.y)) * (1.0f / 127.0f);
    scales[n] = sc;
    float inv = 1.0f / sc;

    size_t cb = (size_t)(n >> 5);
    size_t hn = (size_t)((n >> 4) & 1);
    size_t lane = (size_t)(n & 15);
    size_t kblks = (size_t)(K >> 5);
    size_t base = cb * kblks * 256u + hn * 128u + lane;
    for (int kb = 0; kb < (K >> 5); ++kb) {
        size_t o = base + (size_t)kb * 256u;
        #pragma unroll
        for (int kp = 0; kp < 8; ++kp) {
            float4 v = i8_weight4(w, n, kb * 8 + kp, N, packed_e4m3);
            char4 q = convert_char4_sat_rte(v * inv);
            dst[o + (size_t)kp * 16u] = as_uint(q);
        }
    }
}

inline float i8_peak16(float16 a) {
    float8 x = fmax(fabs(a.lo), fabs(a.hi));
    float4 y = fmax(x.lo, x.hi);
    float2 z = fmax(y.lo, y.hi);
    return fmax(z.x, z.y);
}

__attribute__((intel_reqd_sub_group_size(16)))
kernel void pack_rows_i8_short(
    global const uint *src, global ushort *dst, global float *scales, int M, int K)
{
    int row = get_group_id(0) * 8 + get_sub_group_id();
    if (row >= M) return;
    int lane = get_sub_group_local_id();
    size_t off = (size_t)row * (size_t)(K >> 1);
    global const uint *su = src + off;
    global ushort *du = dst + off;
    uint8 u0 = intel_sub_group_block_read8(su);
    float16 a = convert_float16(as_half16(u0));
    float pk = i8_peak16(a);
    float16 b = (float16)(0.0f);
    if (K == 512) {
        uint8 u1 = intel_sub_group_block_read8(su + 128u);
        b = convert_float16(as_half16(u1));
        pk = fmax(pk, i8_peak16(b));
    }
    float peak = sub_group_reduce_max(pk);
    float sc = fmax(1e-10f, peak) * (1.0f / 127.0f);
    if (lane == 0) scales[row] = sc;
    float inv = native_recip(sc);
    intel_sub_group_block_write_us8(du, as_ushort8(convert_char16_sat_rte(a * inv)));
    if (K == 512)
        intel_sub_group_block_write_us8(du + 128u, as_ushort8(convert_char16_sat_rte(b * inv)));
}

__attribute__((intel_reqd_sub_group_size(16)))
kernel void pack_rows_i8_long(
    global const uint *src, global ushort *dst, global float *scales)
{
    int row = get_group_id(0);
    int sg = get_sub_group_id();
    int nsg = get_num_sub_groups();
    size_t off = ((size_t)row * (size_t)nsg + (size_t)sg) * 128u;
    uint8 u = intel_sub_group_block_read8(src + off);
    float16 x = convert_float16(as_half16(u));
    local float partial[16];
    float pk = sub_group_reduce_max(i8_peak16(x));
    if (get_sub_group_local_id() == 0) partial[sg] = pk;
    barrier(CLK_LOCAL_MEM_FENCE);
    pk = sub_group_reduce_max(partial[get_sub_group_local_id() & (nsg - 1)]);
    float sc = fmax(1e-10f, pk) * (1.0f / 127.0f);
    if (get_local_id(0) == 0) scales[row] = sc;
    intel_sub_group_block_write_us8(dst + off, as_ushort8(convert_char16_sat_rte(x * native_recip(sc))));
}

#else /* NR_GRF_256 */

/* ============================================================================
 * Blocked-B W8A8 INT8 DPAS Kernels (256-GRF, 32x64 tile, K+=64)
 * Uses [N/32, K/32, 2, 8, 16] uint32 weights -> zero L1 set aliasing!
 * ============================================================================ */

#define I8_B32X64_K64_STEP(x0, x1, p0, p1, c0, c1, c2, c3) do { \
    uint8 b0_ = intel_sub_group_block_read8(p0); \
    uint8 b1_ = intel_sub_group_block_read8((p0) + 128); \
    uint8 b2_ = intel_sub_group_block_read8(p1); \
    uint8 b3_ = intel_sub_group_block_read8((p1) + 128); \
    c0[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[0].lo), as_int8(b0_), c0[0]); \
    c1[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[0].lo), as_int8(b1_), c1[0]); \
    c2[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[0].lo), as_int8(b2_), c2[0]); \
    c3[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[0].lo), as_int8(b3_), c3[0]); \
    c0[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[0].hi), as_int8(b0_), c0[1]); \
    c1[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[0].hi), as_int8(b1_), c1[1]); \
    c2[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[0].hi), as_int8(b2_), c2[1]); \
    c3[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[0].hi), as_int8(b3_), c3[1]); \
    c0[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[0].lo), as_int8(b0_), c0[2]); \
    c1[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[0].lo), as_int8(b1_), c1[2]); \
    c2[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[0].lo), as_int8(b2_), c2[2]); \
    c3[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[0].lo), as_int8(b3_), c3[2]); \
    c0[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[0].hi), as_int8(b0_), c0[3]); \
    c1[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[0].hi), as_int8(b1_), c1[3]); \
    c2[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[0].hi), as_int8(b2_), c2[3]); \
    c3[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[0].hi), as_int8(b3_), c3[3]); \
    b0_ = intel_sub_group_block_read8((p0) + 256); \
    b1_ = intel_sub_group_block_read8((p0) + 384); \
    b2_ = intel_sub_group_block_read8((p1) + 256); \
    b3_ = intel_sub_group_block_read8((p1) + 384); \
    c0[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[1].lo), as_int8(b0_), c0[0]); \
    c1[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[1].lo), as_int8(b1_), c1[0]); \
    c2[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[1].lo), as_int8(b2_), c2[0]); \
    c3[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[1].lo), as_int8(b3_), c3[0]); \
    c0[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[1].hi), as_int8(b0_), c0[1]); \
    c1[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[1].hi), as_int8(b1_), c1[1]); \
    c2[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[1].hi), as_int8(b2_), c2[1]); \
    c3[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x0)[1].hi), as_int8(b3_), c3[1]); \
    c0[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[1].lo), as_int8(b0_), c0[2]); \
    c1[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[1].lo), as_int8(b1_), c1[2]); \
    c2[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[1].lo), as_int8(b2_), c2[2]); \
    c3[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[1].lo), as_int8(b3_), c3[2]); \
    c0[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[1].hi), as_int8(b0_), c0[3]); \
    c1[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[1].hi), as_int8(b1_), c1[3]); \
    c2[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[1].hi), as_int8(b2_), c2[3]); \
    c3[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8((x1)[1].hi), as_int8(b3_), c3[3]); \
} while (0)

__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_i8_b32x64(
    global ushort *A, global uint *B, global float *sx, global float *sw,
    global uchar *C_raw, global uchar *Skip_raw, global float *Cos,
    int M, int N, int K, uint flags, int sg_n, int SK, int swap_grid)
{
    int sg = get_sub_group_id();
    int sx_i = (sg_n == 1) ? 0 : (sg & (sg_n - 1));
    int sy_i = (sg_n == 1) ? sg : (sg / sg_n);
    int wm = (get_local_size(0) * get_local_size(1) / 16) / sg_n;
    int gx = swap_grid ? get_group_id(1) : get_group_id(0);
    int gy = swap_grid ? get_group_id(0) : get_group_id(1);
    int cb = (gx * sg_n + sx_i) * 2;
    int col = cb * 32;
    int row = (gy * wm + sy_i) * 32;
    int sk = get_group_id(2);
    if (row >= M || col >= N) return;

    int k_per = ((K / SK) + 63) & ~63;
    int k0 = sk * k_per;
    int k1 = min(k0 + k_per, K);
    size_t b_stride = (size_t)(K >> 2) * 32u;
    global uint *Bp0 = B + (size_t)cb * b_stride;
    global uint *Bp1 = Bp0 + b_stride;

    int8 c0[4] = {0}, c1[4] = {0}, c2[4] = {0}, c3[4] = {0};
    for (int k = k0; k < k1; k += 64) {
        ushort16 x0[2], x1[2];
        intel_sub_group_2d_block_read_16b_16r16x2c(A, K, M, K, (int2)(k >> 1, row),      (ushort *)x0);
        intel_sub_group_2d_block_read_16b_16r16x2c(A, K, M, K, (int2)(k >> 1, row + 16), (ushort *)x1);
        global uint *p0 = Bp0 + (size_t)(k >> 2) * 32u;
        global uint *p1 = Bp1 + (size_t)(k >> 2) * 32u;
        I8_B32X64_K64_STEP(x0, x1, p0, p1, c0, c1, c2, c3);
    }

    int lane = get_sub_group_local_id();
    float w0 = sw[col + lane], w1 = sw[col + 16 + lane];
    float w2 = sw[col + 32 + lane], w3 = sw[col + 48 + lane];
    if (SK > 1) {
        global float *dst = ((global float *)C_raw) + (size_t)sk * (size_t)M * (size_t)N;
        int wc = N * 4;
        #pragma unroll
        for (int i = 0; i < 4; ++i) {
            int r = row + 8 * i;
            if (r < M) {
                float8 sc = vload8(0, sx + r);
                uint8 u0 = as_uint8(convert_float8(c0[i]) * (w0 * sc));
                uint8 u1 = as_uint8(convert_float8(c1[i]) * (w1 * sc));
                uint8 u2 = as_uint8(convert_float8(c2[i]) * (w2 * sc));
                uint8 u3 = as_uint8(convert_float8(c3[i]) * (w3 * sc));
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(col,      r), (uint *)&u0);
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(col + 16, r), (uint *)&u1);
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(col + 32, r), (uint *)&u2);
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(col + 48, r), (uint *)&u3);
            }
        }
        return;
    }
    if ((flags & 0x61000u) == 0x61000u && ((flags >> 8) & 0xFu) <= 1u) {
        global half *SkipH = (global half *)Skip_raw;
        global half *CH = (global half *)C_raw;
        float cv0 = Cos[col + lane], cv1 = Cos[col + 16 + lane];
        float cv2 = Cos[col + 32 + lane], cv3 = Cos[col + 48 + lane];
        int wc = N * 2;
        bool do_cl = ((flags >> 8) & 0xFu) == 1u;
        #pragma unroll
        for (int i = 0; i < 4; ++i) {
            int r = row + 8 * i;
            if (r < M) {
                float8 sc = vload8(0, sx + r);
                ushort16 s01, s23;
                intel_sub_group_2d_block_read_16b_8r16x2c(SkipH, wc, M, wc, (int2)(col,      r), (ushort *)&s01);
                intel_sub_group_2d_block_read_16b_8r16x2c(SkipH, wc, M, wc, (int2)(col + 32, r), (ushort *)&s23);
                float8 v0 = fma(convert_float8(as_half8(s01.lo)), cv0, convert_float8(c0[i]) * (w0 * sc));
                float8 v1 = fma(convert_float8(as_half8(s01.hi)), cv1, convert_float8(c1[i]) * (w1 * sc));
                float8 v2 = fma(convert_float8(as_half8(s23.lo)), cv2, convert_float8(c2[i]) * (w2 * sc));
                float8 v3 = fma(convert_float8(as_half8(s23.hi)), cv3, convert_float8(c3[i]) * (w3 * sc));
                if (do_cl) { v0 = e4m3_8(v0); v1 = e4m3_8(v1); v2 = e4m3_8(v2); v3 = e4m3_8(v3); }
                ushort8 o0 = as_ushort8(convert_half8_rte(v0)), o1 = as_ushort8(convert_half8_rte(v1));
                ushort8 o2 = as_ushort8(convert_half8_rte(v2)), o3 = as_ushort8(convert_half8_rte(v3));
                intel_sub_group_2d_block_write_16b_8r16x1c(CH, wc, M, wc, (int2)(col,      r), (ushort *)&o0);
                intel_sub_group_2d_block_write_16b_8r16x1c(CH, wc, M, wc, (int2)(col + 16, r), (ushort *)&o1);
                intel_sub_group_2d_block_write_16b_8r16x1c(CH, wc, M, wc, (int2)(col + 32, r), (ushort *)&o2);
                intel_sub_group_2d_block_write_16b_8r16x1c(CH, wc, M, wc, (int2)(col + 48, r), (ushort *)&o3);
            }
        }
        return;
    }
    #pragma unroll
    for (int i = 0; i < 4; ++i) {
        int r = row + 8 * i;
        if (r < M) {
            float8 sc = vload8(0, sx + r);
            store_tile_plain_res(convert_float8(c0[i]) * (w0 * sc), r, col,      M, N, lane, C_raw, Skip_raw, Cos, flags);
            store_tile_plain_res(convert_float8(c1[i]) * (w1 * sc), r, col + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
            store_tile_plain_res(convert_float8(c2[i]) * (w2 * sc), r, col + 32, M, N, lane, C_raw, Skip_raw, Cos, flags);
            store_tile_plain_res(convert_float8(c3[i]) * (w3 * sc), r, col + 48, M, N, lane, C_raw, Skip_raw, Cos, flags);
        }
    }
}

/* FFN_up (M x 4096 x 1024): fuses gate_half8 + per-64-col INT8 quantization directly into output! */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_i8_b32x64_qup(
    global ushort *A, global uint *B, global float *sx, global float *sw,
    global ushort *Out_i8, global float *sx_out,
    int M, int N, int K, int sg_n, int swap_grid)
{
    int sg = get_sub_group_id();
    int sx_i = (sg_n == 1) ? 0 : (sg & (sg_n - 1));
    int sy_i = (sg_n == 1) ? sg : (sg / sg_n);
    int wm = (get_local_size(0) * get_local_size(1) / 16) / sg_n;
    int gx = swap_grid ? get_group_id(1) : get_group_id(0);
    int gy = swap_grid ? get_group_id(0) : get_group_id(1);
    int cb = (gx * sg_n + sx_i) * 2;
    int col = cb * 32;
    int row = (gy * wm + sy_i) * 32;
    if (row >= M || col >= N) return;

    size_t b_stride = (size_t)(K >> 2) * 32u;
    global uint *Bp0 = B + (size_t)cb * b_stride;
    global uint *Bp1 = Bp0 + b_stride;

    int8 c0[4] = {0}, c1[4] = {0}, c2[4] = {0}, c3[4] = {0};
    for (int k = 0; k < K; k += 64) {
        ushort16 x0[2], x1[2];
        intel_sub_group_2d_block_read_16b_16r16x2c(A, K, M, K, (int2)(k >> 1, row),      (ushort *)x0);
        intel_sub_group_2d_block_read_16b_16r16x2c(A, K, M, K, (int2)(k >> 1, row + 16), (ushort *)x1);
        global uint *p0 = Bp0 + (size_t)(k >> 2) * 32u;
        global uint *p1 = Bp1 + (size_t)(k >> 2) * 32u;
        I8_B32X64_K64_STEP(x0, x1, p0, p1, c0, c1, c2, c3);
    }

    uint lane = (uint)get_sub_group_local_id();
    float w0 = sw[col + lane], w1 = sw[col + 16 + lane];
    float w2 = sw[col + 32 + lane], w3 = sw[col + 48 + lane];
    global float *sx_col = sx_out + (size_t)(col >> 6) * (size_t)M;
    #pragma unroll
    for (int i = 0; i < 4; ++i) {
        int r = row + 8 * i;
        if (r < M) {
            float8 sc = vload8(0, sx + r);
            float8 g0 = convert_float8(gate_half8(convert_float8(c0[i]) * (w0 * sc)));
            float8 g1 = convert_float8(gate_half8(convert_float8(c1[i]) * (w1 * sc)));
            float8 g2 = convert_float8(gate_half8(convert_float8(c2[i]) * (w2 * sc)));
            float8 g3 = convert_float8(gate_half8(convert_float8(c3[i]) * (w3 * sc)));
            float8 pk = fmax(fmax(fabs(g0), fabs(g1)), fmax(fabs(g2), fabs(g3)));
            float bsc = fmax(1e-10f, fast_reduce_max8_f(pk)) * (1.0f / 127.0f);
            if (lane < 8u && r + (int)lane < M) sx_col[r + (int)lane] = bsc;
            float binv = native_recip(bsc);
            float8 inv8 = (float8)(
                sub_group_broadcast(binv, 0), sub_group_broadcast(binv, 1),
                sub_group_broadcast(binv, 2), sub_group_broadcast(binv, 3),
                sub_group_broadcast(binv, 4), sub_group_broadcast(binv, 5),
                sub_group_broadcast(binv, 6), sub_group_broadcast(binv, 7));
            ushort8 u0 = as_ushort8(pack_8x32_i8(
                convert_char8_sat_rte(g0 * inv8), convert_char8_sat_rte(g1 * inv8), lane));
            ushort8 u1 = as_ushort8(pack_8x32_i8(
                convert_char8_sat_rte(g2 * inv8), convert_char8_sat_rte(g3 * inv8), lane));
            intel_sub_group_2d_block_write_16b_8r16x1c(Out_i8, N, M, N, (int2)(col >> 1,        r), (ushort *)&u0);
            intel_sub_group_2d_block_write_16b_8r16x1c(Out_i8, N, M, N, (int2)((col >> 1) + 16, r), (ushort *)&u1);
        }
    }
}

/* Zero-spill FFN_down (M x 1024 x 4096): 32x32 tile (only 8 float8 accs -> ZERO SPILLS!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_i8_b32x32_blk(
    global ushort *A, global uint *B, global float *sx_blk, global float *sw,
    global uchar *C_raw, global uchar *Skip_raw, global float *Cos,
    int M, int N, int K, uint flags, int sg_n, int SK, int swap_grid)
{
    int sg = get_sub_group_id();
    int sx_i = (sg_n == 1) ? 0 : (sg & (sg_n - 1));
    int sy_i = (sg_n == 1) ? sg : (sg / sg_n);
    int wm = (get_local_size(0) * get_local_size(1) / 16) / sg_n;
    int gx = swap_grid ? get_group_id(1) : get_group_id(0);
    int gy = swap_grid ? get_group_id(0) : get_group_id(1);
    int cb = gx * sg_n + sx_i;
    int col = cb * 32;
    int row = (gy * wm + sy_i) * 32;
    int sk = get_group_id(2);
    if (row >= M || col >= N) return;

    int k_per = ((K / SK) + 63) & ~63;
    int k0 = sk * k_per;
    int k1 = min(k0 + k_per, K);
    global uint *Bp = B + (size_t)cb * (size_t)(K >> 2) * 32u;

    float8 f0[4] = {0}, f1[4] = {0};
    for (int k = k0; k < k1; k += 64) {
        global uint *p0 = Bp + (size_t)(k >> 2) * 32u;
        uint8 b0 = intel_sub_group_block_read8(p0);
        uint8 b1 = intel_sub_group_block_read8(p0 + 128);
        uint8 b2 = intel_sub_group_block_read8(p0 + 256);
        uint8 b3 = intel_sub_group_block_read8(p0 + 384);
        global const float *sx_k = sx_blk + (size_t)(k >> 6) * (size_t)M + (size_t)row;
        #pragma unroll
        for (int i = 0; i < 4; i += 2) {
            ushort16 x[2];
            intel_sub_group_2d_block_read_16b_16r16x2c(A, K, M, K, (int2)(k >> 1, row + 8 * i), (ushort *)x);
            int8 d0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].lo), as_int8(b0), (int8)0);
            int8 d1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].lo), as_int8(b1), (int8)0);
            d0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].lo), as_int8(b2), d0);
            d1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].lo), as_int8(b3), d1);
            float8 sc0 = (row + 8 * i < M) ? vload8(0, sx_k + 8 * i) : (float8)(0.0f);
            f0[i] = fma(convert_float8(d0), sc0, f0[i]);
            f1[i] = fma(convert_float8(d1), sc0, f1[i]);
            int8 e0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].hi), as_int8(b0), (int8)0);
            int8 e1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].hi), as_int8(b1), (int8)0);
            e0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].hi), as_int8(b2), e0);
            e1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].hi), as_int8(b3), e1);
            float8 sc1 = (row + 8 * i + 8 < M) ? vload8(0, sx_k + 8 * i + 8) : (float8)(0.0f);
            f0[i + 1] = fma(convert_float8(e0), sc1, f0[i + 1]);
            f1[i + 1] = fma(convert_float8(e1), sc1, f1[i + 1]);
        }
    }

    int lane = get_sub_group_local_id();
    float w0 = sw[col + lane], w1 = sw[col + 16 + lane];
    if (SK > 1) {
        global float *dst = ((global float *)C_raw) + (size_t)sk * (size_t)M * (size_t)N;
        int wc = N * 4;
        #pragma unroll
        for (int i = 0; i < 4; ++i) {
            int r = row + 8 * i;
            if (r < M) {
                uint8 u0 = as_uint8(f0[i] * w0);
                uint8 u1 = as_uint8(f1[i] * w1);
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(col,      r), (uint *)&u0);
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(col + 16, r), (uint *)&u1);
            }
        }
        return;
    }
    #pragma unroll
    for (int i = 0; i < 4; ++i) {
        int r = row + 8 * i;
        if (r < M) {
            store_tile_plain_res(f0[i] * w0, r, col,      M, N, lane, C_raw, Skip_raw, Cos, flags);
            store_tile_plain_res(f1[i] * w1, r, col + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
        }
    }
}

/* Zero-spill FFN_down (M x 1024 x 4096): 16x64 tile (only 8 float8 accs -> ZERO SPILLS, SK=1 winner at M>=384!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_i8_b16x64_blk(
    global ushort *A, global uint *B, global float *sx_blk, global float *sw,
    global uchar *C_raw, global uchar *Skip_raw, global float *Cos,
    int M, int N, int K, uint flags, int sg_n, int SK, int swap_grid)
{
    int sg = get_sub_group_id();
    int sx_i = (sg_n == 1) ? 0 : (sg & (sg_n - 1));
    int sy_i = (sg_n == 1) ? sg : (sg / sg_n);
    int wm = (get_local_size(0) * get_local_size(1) / 16) / sg_n;
    int gx = swap_grid ? get_group_id(1) : get_group_id(0);
    int gy = swap_grid ? get_group_id(0) : get_group_id(1);
    int cb = (gx * sg_n + sx_i) * 2;
    int col = cb * 32;
    int row = (gy * wm + sy_i) * 16;
    int sk = get_group_id(2);
    if (row >= M || col >= N) return;

    int k_per = ((K / SK) + 63) & ~63;
    int k0 = sk * k_per;
    int k1 = min(k0 + k_per, K);
    size_t b_stride = (size_t)(K >> 2) * 32u;
    global uint *Bp0 = B + (size_t)cb * b_stride;
    global uint *Bp1 = Bp0 + b_stride;

    float8 f0[2] = {0}, f1[2] = {0}, f2[2] = {0}, f3[2] = {0};
    for (int k = k0; k < k1; k += 64) {
        ushort16 x[2];
        intel_sub_group_2d_block_read_16b_16r16x2c(A, K, M, K, (int2)(k >> 1, row), (ushort *)x);
        global uint *p0 = Bp0 + (size_t)(k >> 2) * 32u;
        global uint *p1 = Bp1 + (size_t)(k >> 2) * 32u;
        if (k + 64 < k1) { /* the next step's weights */
            intel_sub_group_2d_block_prefetch_16b_32r16x2c((global ushort *)(p0 + 512), 64, 32, 64, (int2)(0, 0));
            intel_sub_group_2d_block_prefetch_16b_32r16x2c((global ushort *)(p1 + 512), 64, 32, 64, (int2)(0, 0));
        }
        global const float *sx_k = sx_blk + (size_t)(k >> 6) * (size_t)M + (size_t)row;
        float8 sc0 = vload8(0, sx_k);
        float8 sc1 = (row + 8 < M) ? vload8(0, sx_k + 8) : (float8)(0.0f);
        uint8 b0 = intel_sub_group_block_read8(p0), b1 = intel_sub_group_block_read8(p0 + 128);
        uint8 b2 = intel_sub_group_block_read8(p0 + 256), b3 = intel_sub_group_block_read8(p0 + 384);
        int8 d0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].lo), as_int8(b0), (int8)0);
        int8 d1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].lo), as_int8(b1), (int8)0);
        d0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].lo), as_int8(b2), d0);
        d1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].lo), as_int8(b3), d1);
        f0[0] = fma(convert_float8(d0), sc0, f0[0]); f1[0] = fma(convert_float8(d1), sc0, f1[0]);
        d0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].hi), as_int8(b0), (int8)0);
        d1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].hi), as_int8(b1), (int8)0);
        d0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].hi), as_int8(b2), d0);
        d1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].hi), as_int8(b3), d1);
        f0[1] = fma(convert_float8(d0), sc1, f0[1]); f1[1] = fma(convert_float8(d1), sc1, f1[1]);
        b0 = intel_sub_group_block_read8(p1); b1 = intel_sub_group_block_read8(p1 + 128);
        b2 = intel_sub_group_block_read8(p1 + 256); b3 = intel_sub_group_block_read8(p1 + 384);
        d0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].lo), as_int8(b0), (int8)0);
        d1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].lo), as_int8(b1), (int8)0);
        d0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].lo), as_int8(b2), d0);
        d1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].lo), as_int8(b3), d1);
        f2[0] = fma(convert_float8(d0), sc0, f2[0]); f3[0] = fma(convert_float8(d1), sc0, f3[0]);
        d0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].hi), as_int8(b0), (int8)0);
        d1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[0].hi), as_int8(b1), (int8)0);
        d0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].hi), as_int8(b2), d0);
        d1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x[1].hi), as_int8(b3), d1);
        f2[1] = fma(convert_float8(d0), sc1, f2[1]); f3[1] = fma(convert_float8(d1), sc1, f3[1]);
    }

    int lane = get_sub_group_local_id();
    float w0 = sw[col + lane], w1 = sw[col + 16 + lane];
    float w2 = sw[col + 32 + lane], w3 = sw[col + 48 + lane];
    if (SK > 1) {
        global float *dst = ((global float *)C_raw) + (size_t)sk * (size_t)M * (size_t)N;
        int wc = N * 4;
        #pragma unroll
        for (int i = 0; i < 2; ++i) {
            int r = row + 8 * i;
            if (r < M) {
                uint8 u0 = as_uint8(f0[i] * w0), u1 = as_uint8(f1[i] * w1);
                uint8 u2 = as_uint8(f2[i] * w2), u3 = as_uint8(f3[i] * w3);
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(col,      r), (uint *)&u0);
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(col + 16, r), (uint *)&u1);
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(col + 32, r), (uint *)&u2);
                intel_sub_group_2d_block_write_32b_8r16x1c(dst, wc, M, wc, (int2)(col + 48, r), (uint *)&u3);
            }
        }
        return;
    }
    if ((flags & 0x61000u) == 0x61000u && ((flags >> 8) & 0xFu) <= 1u) {
        global half *SkipH = (global half *)Skip_raw;
        global half *CH = (global half *)C_raw;
        float cv0 = Cos[col + lane], cv1 = Cos[col + 16 + lane];
        float cv2 = Cos[col + 32 + lane], cv3 = Cos[col + 48 + lane];
        int wc = N * 2;
        bool do_cl = ((flags >> 8) & 0xFu) == 1u;
        #pragma unroll
        for (int i = 0; i < 2; ++i) {
            int r = row + 8 * i;
            if (r < M) {
                ushort16 s01, s23;
                intel_sub_group_2d_block_read_16b_8r16x2c(SkipH, wc, M, wc, (int2)(col,      r), (ushort *)&s01);
                intel_sub_group_2d_block_read_16b_8r16x2c(SkipH, wc, M, wc, (int2)(col + 32, r), (ushort *)&s23);
                float8 v0 = fma(convert_float8(as_half8(s01.lo)), cv0, f0[i] * w0);
                float8 v1 = fma(convert_float8(as_half8(s01.hi)), cv1, f1[i] * w1);
                float8 v2 = fma(convert_float8(as_half8(s23.lo)), cv2, f2[i] * w2);
                float8 v3 = fma(convert_float8(as_half8(s23.hi)), cv3, f3[i] * w3);
                if (do_cl) { v0 = e4m3_8(v0); v1 = e4m3_8(v1); v2 = e4m3_8(v2); v3 = e4m3_8(v3); }
                ushort8 o0 = as_ushort8(convert_half8_rte(v0)), o1 = as_ushort8(convert_half8_rte(v1));
                ushort8 o2 = as_ushort8(convert_half8_rte(v2)), o3 = as_ushort8(convert_half8_rte(v3));
                intel_sub_group_2d_block_write_16b_8r16x1c(CH, wc, M, wc, (int2)(col,      r), (ushort *)&o0);
                intel_sub_group_2d_block_write_16b_8r16x1c(CH, wc, M, wc, (int2)(col + 16, r), (ushort *)&o1);
                intel_sub_group_2d_block_write_16b_8r16x1c(CH, wc, M, wc, (int2)(col + 32, r), (ushort *)&o2);
                intel_sub_group_2d_block_write_16b_8r16x1c(CH, wc, M, wc, (int2)(col + 48, r), (ushort *)&o3);
            }
        }
        return;
    }
    #pragma unroll
    for (int i = 0; i < 2; ++i) {
        int r = row + 8 * i;
        if (r < M) {
            store_tile_plain_res(f0[i] * w0, r, col,      M, N, lane, C_raw, Skip_raw, Cos, flags);
            store_tile_plain_res(f1[i] * w1, r, col + 16, M, N, lane, C_raw, Skip_raw, Cos, flags);
            store_tile_plain_res(f2[i] * w2, r, col + 32, M, N, lane, C_raw, Skip_raw, Cos, flags);
            store_tile_plain_res(f3[i] * w3, r, col + 48, M, N, lane, C_raw, Skip_raw, Cos, flags);
        }
    }
}

__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm_i8_rev_b32x64(
    global ushort *A, global uint *B, global float *sx, global float *sw,
    global uchar *C_raw, global uchar *Skip_raw, global float *Cos,
    int M, int N, int K, uint flags,
    int H, int W, int win_cols, int pad_top, int pad_left, int sg_n, int swap_grid)
{
    int sg = get_sub_group_id();
    int sx_i = (sg_n == 1) ? 0 : (sg & (sg_n - 1));
    int sy_i = (sg_n == 1) ? sg : (sg / sg_n);
    int wm = (get_local_size(0) * get_local_size(1) / 16) / sg_n;
    int gx = swap_grid ? get_group_id(1) : get_group_id(0);
    int gy = swap_grid ? get_group_id(0) : get_group_id(1);
    int cb = (gx * sg_n + sx_i) * 2;
    int col = cb * 32;
    int row = (gy * wm + sy_i) * 32;
    if (row >= M || col >= N) return;

    size_t b_stride = (size_t)(K >> 2) * 32u;
    global uint *Bp0 = B + (size_t)cb * b_stride;
    global uint *Bp1 = Bp0 + b_stride;

    int8 c0[4] = {0}, c1[4] = {0}, c2[4] = {0}, c3[4] = {0};
    for (int k = 0; k < K; k += 64) {
        ushort16 x0[2], x1[2];
        intel_sub_group_2d_block_read_16b_16r16x2c(A, K, M, K, (int2)(k >> 1, row),      (ushort *)x0);
        intel_sub_group_2d_block_read_16b_16r16x2c(A, K, M, K, (int2)(k >> 1, row + 16), (ushort *)x1);
        global uint *p0 = Bp0 + (size_t)(k >> 2) * 32u;
        global uint *p1 = Bp1 + (size_t)(k >> 2) * 32u;
        I8_B32X64_K64_STEP(x0, x1, p0, p1, c0, c1, c2, c3);
    }

    int lane = get_sub_group_local_id();
    float w0 = sw[col + lane], w1 = sw[col + 16 + lane];
    float w2 = sw[col + 32 + lane], w3 = sw[col + 48 + lane];
    if ((flags & 0x40000u) != 0u && ((flags >> 8) & 0xFu) <= 1u) {
        float cv0 = Cos[col + lane], cv1 = Cos[col + 16 + lane];
        float cv2 = Cos[col + 32 + lane], cv3 = Cos[col + 48 + lane];
        int win = row >> 6, sub_y0 = (row & 63) >> 3;
        int wy0 = (win / win_cols) * 8 + sub_y0 - pad_top;
        int wx0 = (win % win_cols) * 8 - pad_left;
        int wc = N * 2;
        bool narrow = (flags & 0x1000u) != 0u;
        bool do_cl = ((flags >> 8) & 0xFu) == 1u;
        #pragma unroll
        for (int i = 0; i < 4; ++i) {
            int wy = wy0 + i, r = row + 8 * i;
            if (wy >= 0 && wy < H && r < M) {
                float8 sc = vload8(0, sx + r);
                global half *sp = ((global half *)Skip_raw) + (size_t)wy * (size_t)W * (size_t)N;
                ushort16 s01, s23;
                intel_sub_group_2d_block_read_16b_8r16x2c(sp, wc, W, wc, (int2)(col,      wx0), (ushort *)&s01);
                intel_sub_group_2d_block_read_16b_8r16x2c(sp, wc, W, wc, (int2)(col + 32, wx0), (ushort *)&s23);
                float8 v0 = fma(convert_float8(as_half8(s01.lo)), cv0, convert_float8(c0[i]) * (w0 * sc));
                float8 v1 = fma(convert_float8(as_half8(s01.hi)), cv1, convert_float8(c1[i]) * (w1 * sc));
                float8 v2 = fma(convert_float8(as_half8(s23.lo)), cv2, convert_float8(c2[i]) * (w2 * sc));
                float8 v3 = fma(convert_float8(as_half8(s23.hi)), cv3, convert_float8(c3[i]) * (w3 * sc));
                if (do_cl) { v0 = e4m3_8(v0); v1 = e4m3_8(v1); v2 = e4m3_8(v2); v3 = e4m3_8(v3); }
                if (narrow) {
                    global half *dp = ((global half *)C_raw) + (size_t)wy * (size_t)W * (size_t)N;
                    ushort8 o0 = as_ushort8(convert_half8_rte(v0)), o1 = as_ushort8(convert_half8_rte(v1));
                    ushort8 o2 = as_ushort8(convert_half8_rte(v2)), o3 = as_ushort8(convert_half8_rte(v3));
                    intel_sub_group_2d_block_write_16b_8r16x1c(dp, wc, W, wc, (int2)(col,      wx0), (ushort *)&o0);
                    intel_sub_group_2d_block_write_16b_8r16x1c(dp, wc, W, wc, (int2)(col + 16, wx0), (ushort *)&o1);
                    intel_sub_group_2d_block_write_16b_8r16x1c(dp, wc, W, wc, (int2)(col + 32, wx0), (ushort *)&o2);
                    intel_sub_group_2d_block_write_16b_8r16x1c(dp, wc, W, wc, (int2)(col + 48, wx0), (ushort *)&o3);
                } else {
                    global float *dp = ((global float *)C_raw) + (size_t)wy * (size_t)W * (size_t)N;
                    int wf = N * 4;
                    uint8 o0 = as_uint8(v0), o1 = as_uint8(v1), o2 = as_uint8(v2), o3 = as_uint8(v3);
                    intel_sub_group_2d_block_write_32b_8r16x1c(dp, wf, W, wf, (int2)(col,      wx0), (uint *)&o0);
                    intel_sub_group_2d_block_write_32b_8r16x1c(dp, wf, W, wf, (int2)(col + 16, wx0), (uint *)&o1);
                    intel_sub_group_2d_block_write_32b_8r16x1c(dp, wf, W, wf, (int2)(col + 32, wx0), (uint *)&o2);
                    intel_sub_group_2d_block_write_32b_8r16x1c(dp, wf, W, wf, (int2)(col + 48, wx0), (uint *)&o3);
                }
            }
        }
        return;
    }
    #pragma unroll
    for (int i = 0; i < 4; ++i) {
        int r = row + 8 * i;
        if (r < M) {
            float8 sc = vload8(0, sx + r);
            store_tile_rev_res(convert_float8(c0[i]) * (w0 * sc), r, col,      M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
            store_tile_rev_res(convert_float8(c1[i]) * (w1 * sc), r, col + 16, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
            store_tile_rev_res(convert_float8(c2[i]) * (w2 * sc), r, col + 32, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
            store_tile_rev_res(convert_float8(c3[i]) * (w3 * sc), r, col + 48, M, N, lane, C_raw, Skip_raw, Cos, flags, H, W, win_cols, pad_top, pad_left);
        }
    }
}

__attribute__((intel_reqd_sub_group_size(16)))
kernel void qkv_vit_i8_b32x64(
    global ushort *A, global uint *B, global float *sx, global float *sw,
    global half *Q, global half *K_out, global half *V, global float *Scale,
    int M, int channels, int heads, int tokens, int sg_n, int swap_grid)
{
    int sg = get_sub_group_id();
    int sx_i = (sg_n == 1) ? 0 : (sg & (sg_n - 1));
    int sy_i = (sg_n == 1) ? sg : (sg / sg_n);
    int wm = (get_local_size(0) * get_local_size(1) / 16) / sg_n;
    int gx = swap_grid ? get_group_id(1) : get_group_id(0);
    int gy = swap_grid ? get_group_id(0) : get_group_id(1);
    int cb = (gx * sg_n + sx_i) * 2;
    int col = cb * 32;
    int row = (gy * wm + sy_i) * 32;
    int N = channels * 3;
    if (row >= M || col >= N) return;

    size_t b_stride = (size_t)(channels >> 2) * 32u;
    global uint *Bp0 = B + (size_t)cb * b_stride;
    global uint *Bp1 = Bp0 + b_stride;

    int8 c0[4] = {0}, c1[4] = {0}, c2[4] = {0}, c3[4] = {0};
    for (int k = 0; k < channels; k += 64) {
        ushort16 x0[2], x1[2];
        intel_sub_group_2d_block_read_16b_16r16x2c(A, channels, M, channels, (int2)(k >> 1, row),      (ushort *)x0);
        intel_sub_group_2d_block_read_16b_16r16x2c(A, channels, M, channels, (int2)(k >> 1, row + 16), (ushort *)x1);
        global uint *p0 = Bp0 + (size_t)(k >> 2) * 32u;
        global uint *p1 = Bp1 + (size_t)(k >> 2) * 32u;
        I8_B32X64_K64_STEP(x0, x1, p0, p1, c0, c1, c2, c3);
    }

    int lane = get_sub_group_local_id();
    float w0 = sw[col + lane], w1 = sw[col + 16 + lane];
    float w2 = sw[col + 32 + lane], w3 = sw[col + 48 + lane];
    bool is_v = (col >= 2 * channels);
    #pragma unroll
    for (int i = 0; i < 4; ++i) {
        int r = row + 8 * i;
        if (r < M) {
            float8 sc = is_v ? vload8(0, sx + r) : (float8)(1.0f);
            qkv_epilogue_strip(convert_float8(c0[i]) * (w0 * sc), convert_float8(c1[i]) * (w1 * sc),
                               r, col,      M, channels, heads, tokens, Q, K_out, V, Scale, 1);
            qkv_epilogue_strip(convert_float8(c2[i]) * (w2 * sc), convert_float8(c3[i]) * (w3 * sc),
                               r, col + 32, M, channels, heads, tokens, Q, K_out, V, Scale, 1);
        }
    }
}

/* Direct window-gather QKV from flat Img_i8 (H x W x C) -> ZERO padded window copy! */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void qkv_win_i8_b32x64(
    global ushort *Img_i8, global uint *B, global float *sx_img, global float *sw,
    global half *Q, global half *K_out, global half *V, global float *Scale,
    int M, int channels, int heads, int H, int W, int win_cols, int pad_top, int pad_left,
    int sg_n, int swap_grid)
{
    int sg = get_sub_group_id();
    int sx_i = (sg_n == 1) ? 0 : (sg & (sg_n - 1));
    int sy_i = (sg_n == 1) ? sg : (sg / sg_n);
    int wm = (get_local_size(0) * get_local_size(1) / 16) / sg_n;
    int gx = swap_grid ? get_group_id(1) : get_group_id(0);
    int gy = swap_grid ? get_group_id(0) : get_group_id(1);
    int cb = (gx * sg_n + sx_i) * 2;
    int col = cb * 32;
    int row = (gy * wm + sy_i) * 32;
    int N = channels * 3;
    if (row >= M || col >= N) return;

    int win = row / 64;
    int sub_y0 = (row % 64) / 8;
    int wy0 = (win / win_cols) * 8 + sub_y0 - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;

    bool v0 = (wy0 + 0 >= 0 && wy0 + 0 < H);
    bool v1 = (wy0 + 1 >= 0 && wy0 + 1 < H);
    bool v2 = (wy0 + 2 >= 0 && wy0 + 2 < H);
    bool v3 = (wy0 + 3 >= 0 && wy0 + 3 < H);
    size_t row_us = (size_t)W * (size_t)(channels >> 1);
    global ushort *p0 = Img_i8 + (size_t)(v0 ? (wy0 + 0) : 0) * row_us;
    global ushort *p1 = Img_i8 + (size_t)(v1 ? (wy0 + 1) : 0) * row_us;
    global ushort *p2 = Img_i8 + (size_t)(v2 ? (wy0 + 2) : 0) * row_us;
    global ushort *p3 = Img_i8 + (size_t)(v3 ? (wy0 + 3) : 0) * row_us;

    size_t b_stride = (size_t)(channels >> 2) * 32u;
    global uint *Bp0 = B + (size_t)cb * b_stride;
    global uint *Bp1 = Bp0 + b_stride;

    int8 c0[4] = {0}, c1[4] = {0}, c2[4] = {0}, c3[4] = {0};
    for (int k = 0; k < channels; k += 64) {
        ushort16 a0 = (ushort16)(0), a1 = (ushort16)(0), a2 = (ushort16)(0), a3 = (ushort16)(0);
        if (v0) intel_sub_group_2d_block_read_16b_8r16x2c(p0, channels, W, channels, (int2)(k >> 1, wx0), (ushort *)&a0);
        if (v1) intel_sub_group_2d_block_read_16b_8r16x2c(p1, channels, W, channels, (int2)(k >> 1, wx0), (ushort *)&a1);
        if (v2) intel_sub_group_2d_block_read_16b_8r16x2c(p2, channels, W, channels, (int2)(k >> 1, wx0), (ushort *)&a2);
        if (v3) intel_sub_group_2d_block_read_16b_8r16x2c(p3, channels, W, channels, (int2)(k >> 1, wx0), (ushort *)&a3);
        global uint *q0 = Bp0 + (size_t)(k >> 2) * 32u;
        global uint *q1 = Bp1 + (size_t)(k >> 2) * 32u;
        uint8 b0 = intel_sub_group_block_read8(q0);
        uint8 b1 = intel_sub_group_block_read8(q0 + 128);
        uint8 b2 = intel_sub_group_block_read8(q1);
        uint8 b3 = intel_sub_group_block_read8(q1 + 128);
        c0[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.lo), as_int8(b0), c0[0]);
        c1[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.lo), as_int8(b1), c1[0]);
        c2[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.lo), as_int8(b2), c2[0]);
        c3[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.lo), as_int8(b3), c3[0]);
        c0[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.lo), as_int8(b0), c0[1]);
        c1[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.lo), as_int8(b1), c1[1]);
        c2[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.lo), as_int8(b2), c2[1]);
        c3[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.lo), as_int8(b3), c3[1]);
        c0[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.lo), as_int8(b0), c0[2]);
        c1[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.lo), as_int8(b1), c1[2]);
        c2[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.lo), as_int8(b2), c2[2]);
        c3[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.lo), as_int8(b3), c3[2]);
        c0[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.lo), as_int8(b0), c0[3]);
        c1[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.lo), as_int8(b1), c1[3]);
        c2[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.lo), as_int8(b2), c2[3]);
        c3[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.lo), as_int8(b3), c3[3]);
        b0 = intel_sub_group_block_read8(q0 + 256);
        b1 = intel_sub_group_block_read8(q0 + 384);
        b2 = intel_sub_group_block_read8(q1 + 256);
        b3 = intel_sub_group_block_read8(q1 + 384);
        c0[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.hi), as_int8(b0), c0[0]);
        c1[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.hi), as_int8(b1), c1[0]);
        c2[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.hi), as_int8(b2), c2[0]);
        c3[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.hi), as_int8(b3), c3[0]);
        c0[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.hi), as_int8(b0), c0[1]);
        c1[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.hi), as_int8(b1), c1[1]);
        c2[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.hi), as_int8(b2), c2[1]);
        c3[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.hi), as_int8(b3), c3[1]);
        c0[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.hi), as_int8(b0), c0[2]);
        c1[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.hi), as_int8(b1), c1[2]);
        c2[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.hi), as_int8(b2), c2[2]);
        c3[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.hi), as_int8(b3), c3[2]);
        c0[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.hi), as_int8(b0), c0[3]);
        c1[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.hi), as_int8(b1), c1[3]);
        c2[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.hi), as_int8(b2), c2[3]);
        c3[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.hi), as_int8(b3), c3[3]);
    }

    int lane = get_sub_group_local_id();
    float w0 = sw[col + lane], w1 = sw[col + 16 + lane];
    float w2 = sw[col + 32 + lane], w3 = sw[col + 48 + lane];
    int part = col / channels;
    int head0 = (col - part * channels) >> 5;
    global half *dst = (part == 0) ? Q : ((part == 1) ? K_out : V);
    float qsc0 = (part == 0) ? Scale[head0] : 1.0f;
    float qsc1 = (part == 0) ? Scale[head0 + 1] : 1.0f;
    bool interior_x = (wx0 >= 0 && wx0 + 8 <= W);
    size_t dst_win_base0 = ((size_t)win * (size_t)heads + (size_t)head0) * 64u;
    size_t dst_win_base1 = dst_win_base0 + 64u;
    int tok_base = row & 63;
    #pragma unroll
    for (int i = 0; i < 4; ++i) {
        int r = row + 8 * i;
        if (r < M) {
            float8 a0 = convert_float8(c0[i]) * w0;
            float8 a1 = convert_float8(c1[i]) * w1;
            float8 a2 = convert_float8(c2[i]) * w2;
            float8 a3 = convert_float8(c3[i]) * w3;
            ushort8 u0, u1, u2, u3;
            if (part < 2) {
                float8 rv0 = fast_norm_rcp_f8(a0, a1, qsc0);
                float8 rv1 = fast_norm_rcp_f8(a2, a3, qsc1);
                u0 = as_ushort8(convert_half8_rte(a0 * rv0));
                u1 = as_ushort8(convert_half8_rte(a1 * rv0));
                u2 = as_ushort8(convert_half8_rte(a2 * rv1));
                u3 = as_ushort8(convert_half8_rte(a3 * rv1));
            } else {
                float8 sc = (float8)(0.0f);
                int wy = wy0 + i;
                if (wy >= 0 && wy < H) {
                    if (interior_x) {
                        sc = vload8(0, sx_img + (size_t)wy * (size_t)W + (size_t)wx0);
                    } else {
                        global const float *sr = sx_img + (size_t)wy * (size_t)W;
                        float sv[8];
                        #pragma unroll
                        for (int t = 0; t < 8; ++t) {
                            int x = wx0 + t;
                            sv[t] = (x >= 0 && x < W) ? sr[x] : 0.0f;
                        }
                        sc = (float8)(sv[0], sv[1], sv[2], sv[3], sv[4], sv[5], sv[6], sv[7]);
                    }
                }
                u0 = as_ushort8(convert_half8_rte(a0 * sc));
                u1 = as_ushort8(convert_half8_rte(a1 * sc));
                u2 = as_ushort8(convert_half8_rte(a2 * sc));
                u3 = as_ushort8(convert_half8_rte(a3 * sc));
            }
            size_t tok = (size_t)(tok_base + 8 * i);
            global half *dp0 = dst + (dst_win_base0 + tok) * 32u;
            global half *dp1 = dst + (dst_win_base1 + tok) * 32u;
            intel_sub_group_2d_block_write_16b_8r16x1c(dp0, 64, 8, 64, (int2)(0,  0), (ushort *)&u0);
            intel_sub_group_2d_block_write_16b_8r16x1c(dp0, 64, 8, 64, (int2)(16, 0), (ushort *)&u1);
            intel_sub_group_2d_block_write_16b_8r16x1c(dp1, 64, 8, 64, (int2)(0,  0), (ushort *)&u2);
            intel_sub_group_2d_block_write_16b_8r16x1c(dp1, 64, 8, 64, (int2)(16, 0), (ushort *)&u3);
        }
    }
}

/* High-reuse C=256 Branched FFN (G=8, IN=256, HID=128, OUT=32): 256 rows/WG per group,
 * pure INT8 k=32 K-loop for W1 + direct FP16 DPAS for W2 (zero hidden quantization shuffles!). */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void ffn_branched_c256_i8(
    global ushort *X_i8, global float *sx,
    global uint *W1, global float *sw1,
    global half *W2, global half *Out, int M)
{
    int sg = get_sub_group_id();
    uint lane = (uint)get_sub_group_local_id();
    int tile_m = (get_group_id(0) * 8 + sg) * 32;
    int g = get_group_id(1);
    if (tile_m >= M) return;

    global uint *W1g = W1 + (size_t)g * 4u * 8u * 256u;
    global float *sw1g = sw1 + (size_t)g * 128u;
    global half *W2g = W2 + (size_t)g * 128u * 32u;

    float8 out00 = 0.0f, out01 = 0.0f, out10 = 0.0f, out11 = 0.0f;
    float8 out20 = 0.0f, out21 = 0.0f, out30 = 0.0f, out31 = 0.0f;

    #pragma unroll 1
    for (int hb = 0; hb < 4; ++hb) {
        int8 h0_0 = 0, h0_1 = 0, h1_0 = 0, h1_1 = 0;
        int8 h2_0 = 0, h2_1 = 0, h3_0 = 0, h3_1 = 0;
        global uint *w1_col = W1g + (size_t)hb * 8u * 256u;
        #pragma unroll
        for (int k = 0; k < 256; k += 64) {
            ushort16 x0[2], x1[2];
            intel_sub_group_2d_block_read_16b_16r16x2c(X_i8, 256, M, 256, (int2)(k >> 1, tile_m),      (ushort *)x0);
            intel_sub_group_2d_block_read_16b_16r16x2c(X_i8, 256, M, 256, (int2)(k >> 1, tile_m + 16), (ushort *)x1);
            global uint *wp = w1_col + (size_t)(k >> 2) * 32u;
            uint8 b0 = intel_sub_group_block_read8(wp);
            uint8 b1 = intel_sub_group_block_read8(wp + 128u);
            h0_0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x0[0].lo), as_int8(b0), h0_0);
            h0_1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x0[0].lo), as_int8(b1), h0_1);
            h1_0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x0[0].hi), as_int8(b0), h1_0);
            h1_1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x0[0].hi), as_int8(b1), h1_1);
            h2_0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x1[0].lo), as_int8(b0), h2_0);
            h2_1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x1[0].lo), as_int8(b1), h2_1);
            h3_0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x1[0].hi), as_int8(b0), h3_0);
            h3_1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x1[0].hi), as_int8(b1), h3_1);
            b0 = intel_sub_group_block_read8(wp + 256u);
            b1 = intel_sub_group_block_read8(wp + 384u);
            h0_0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x0[1].lo), as_int8(b0), h0_0);
            h0_1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x0[1].lo), as_int8(b1), h0_1);
            h1_0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x0[1].hi), as_int8(b0), h1_0);
            h1_1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x0[1].hi), as_int8(b1), h1_1);
            h2_0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x1[1].lo), as_int8(b0), h2_0);
            h2_1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x1[1].lo), as_int8(b1), h2_1);
            h3_0 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x1[1].hi), as_int8(b0), h3_0);
            h3_1 = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(x1[1].hi), as_int8(b1), h3_1);
        }
        float8 sx0 = vload8(0, sx + tile_m);
        float8 sx1 = vload8(0, sx + tile_m + 8);
        float8 sx2 = vload8(0, sx + tile_m + 16);
        float8 sx3 = vload8(0, sx + tile_m + 24);
        float w1s0 = sw1g[hb * 32 + lane], w1s1 = sw1g[hb * 32 + 16 + lane];
        {
            uint16 w2_c;
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2g, 64, 128, 64, (int2)(0, hb * 32), (uint *)&w2_c);
            short8 a0 = as_short8(gate_half8(convert_float8(h0_0) * (sx0 * w1s0)));
            short8 a1 = as_short8(gate_half8(convert_float8(h1_0) * (sx1 * w1s0)));
            short8 a2 = as_short8(gate_half8(convert_float8(h2_0) * (sx2 * w1s0)));
            short8 a3 = as_short8(gate_half8(convert_float8(h3_0) * (sx3 * w1s0)));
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
            uint16 w2_c;
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2g, 64, 128, 64, (int2)(0, hb * 32 + 16), (uint *)&w2_c);
            short8 a0 = as_short8(gate_half8(convert_float8(h0_1) * (sx0 * w1s1)));
            short8 a1 = as_short8(gate_half8(convert_float8(h1_1) * (sx1 * w1s1)));
            short8 a2 = as_short8(gate_half8(convert_float8(h2_1) * (sx2 * w1s1)));
            short8 a3 = as_short8(gate_half8(convert_float8(h3_1) * (sx3 * w1s1)));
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
    #define ST256(v0, v1, rm) do { \
        if (tile_m + (rm) < M) { \
            ushort8 o0_ = as_ushort8(convert_half8_rte(v0)); \
            ushort8 o1_ = as_ushort8(convert_half8_rte(v1)); \
            intel_sub_group_2d_block_write_16b_8r16x1c(Out, 512, M, 512, (int2)(col_base,      tile_m + (rm)), (ushort *)&o0_); \
            intel_sub_group_2d_block_write_16b_8r16x1c(Out, 512, M, 512, (int2)(col_base + 16, tile_m + (rm)), (ushort *)&o1_); \
        } \
    } while (0)
    ST256(out00, out01, 0);
    ST256(out10, out11, 8);
    ST256(out20, out21, 16);
    ST256(out30, out31, 24);
    #undef ST256
}

/* Fused C=512 Split FFN (G=8, IN=64, HID=256, OUT=64): 128 rows/WG per group,
 * INT8 k=32 W1 (xq reused 16x!) + direct FP16 DPAS W2 (zero hidden16 DRAM, zero hidden shuffles!). */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void ffn_split_c512_i8(
    global half *X, global uint *W1, global float *sw1,
    global half *W2, global half *Out, int M)
{
    int sg = get_sub_group_id();
    uint lane = (uint)get_sub_group_local_id();
    int tile_m = (get_group_id(0) * 8 + sg) * 16;
    int g = get_group_id(1);
    if (tile_m >= M) return;

    int col_base = g * 64;
    short8 xq0[2], xq1[2];
    float8 xs[2];
    #pragma unroll
    for (int r = 0; r < 2; ++r) {
        ushort16 u0, u1;
        intel_sub_group_2d_block_read_16b_8r16x2c(X, 1024, M, 1024, (int2)(col_base,      tile_m + r * 8), (ushort *)&u0);
        intel_sub_group_2d_block_read_16b_8r16x2c(X, 1024, M, 1024, (int2)(col_base + 32, tile_m + r * 8), (ushort *)&u1);
        quant64_to_dpas(
            convert_float8(as_half8(u0.lo)), convert_float8(as_half8(u0.hi)),
            convert_float8(as_half8(u1.lo)), convert_float8(as_half8(u1.hi)),
            &xq0[r], &xq1[r], &xs[r], lane);
    }

    global uint *W1g = W1 + (size_t)g * 8u * 2u * 256u;
    global float *sw1g = sw1 + (size_t)g * 256u;
    global half *W2g = W2 + (size_t)g * 256u * 64u;

    float8 out0[2] = {0}, out1[2] = {0}, out2[2] = {0}, out3[2] = {0};
    #pragma unroll 1
    for (int hb = 0; hb < 8; ++hb) {
        global uint *w1_col = W1g + (size_t)hb * 2u * 256u;
        uint8 b00 = intel_sub_group_block_read8(w1_col);
        uint8 b01 = intel_sub_group_block_read8(w1_col + 128u);
        uint8 b10 = intel_sub_group_block_read8(w1_col + 256u);
        uint8 b11 = intel_sub_group_block_read8(w1_col + 384u);
        int8 d0[2], d1[2];
        #pragma unroll
        for (int r = 0; r < 2; ++r) {
            d0[r] = intel_sub_group_i8_i8_matrix_mad_k32(xq0[r], as_int8(b00), (int8)0);
            d1[r] = intel_sub_group_i8_i8_matrix_mad_k32(xq0[r], as_int8(b01), (int8)0);
            d0[r] = intel_sub_group_i8_i8_matrix_mad_k32(xq1[r], as_int8(b10), d0[r]);
            d1[r] = intel_sub_group_i8_i8_matrix_mad_k32(xq1[r], as_int8(b11), d1[r]);
        }
        float w1s0 = sw1g[hb * 32 + lane], w1s1 = sw1g[hb * 32 + 16 + lane];
        {
            uint16 w2a, w2b;
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2g, 128, 256, 128, (int2)(0,  hb * 32), (uint *)&w2a);
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2g, 128, 256, 128, (int2)(32, hb * 32), (uint *)&w2b);
            #pragma unroll
            for (int r = 0; r < 2; ++r) {
                short8 a = as_short8(gate_half8(convert_float8(d0[r]) * (xs[r] * w1s0)));
                out0[r] = intel_sub_group_f16_f16_matrix_mad_k16(a, as_int8(w2a.lo), out0[r]);
                out1[r] = intel_sub_group_f16_f16_matrix_mad_k16(a, as_int8(w2a.hi), out1[r]);
                out2[r] = intel_sub_group_f16_f16_matrix_mad_k16(a, as_int8(w2b.lo), out2[r]);
                out3[r] = intel_sub_group_f16_f16_matrix_mad_k16(a, as_int8(w2b.hi), out3[r]);
            }
        }
        {
            uint16 w2a, w2b;
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2g, 128, 256, 128, (int2)(0,  hb * 32 + 16), (uint *)&w2a);
            intel_sub_group_2d_block_read_transform_16b_16r16x2c(W2g, 128, 256, 128, (int2)(32, hb * 32 + 16), (uint *)&w2b);
            #pragma unroll
            for (int r = 0; r < 2; ++r) {
                short8 a = as_short8(gate_half8(convert_float8(d1[r]) * (xs[r] * w1s1)));
                out0[r] = intel_sub_group_f16_f16_matrix_mad_k16(a, as_int8(w2a.lo), out0[r]);
                out1[r] = intel_sub_group_f16_f16_matrix_mad_k16(a, as_int8(w2a.hi), out1[r]);
                out2[r] = intel_sub_group_f16_f16_matrix_mad_k16(a, as_int8(w2b.lo), out2[r]);
                out3[r] = intel_sub_group_f16_f16_matrix_mad_k16(a, as_int8(w2b.hi), out3[r]);
            }
        }
    }

    #pragma unroll
    for (int r = 0; r < 2; ++r) {
        int row0 = tile_m + r * 8;
        if (row0 >= M) continue;
        ushort8 o0 = as_ushort8(convert_half8_rte(out0[r]));
        ushort8 o1 = as_ushort8(convert_half8_rte(out1[r]));
        ushort8 o2 = as_ushort8(convert_half8_rte(out2[r]));
        ushort8 o3 = as_ushort8(convert_half8_rte(out3[r]));
        intel_sub_group_2d_block_write_16b_8r16x1c(Out, 1024, M, 1024, (int2)(col_base,      row0), (ushort *)&o0);
        intel_sub_group_2d_block_write_16b_8r16x1c(Out, 1024, M, 1024, (int2)(col_base + 16, row0), (ushort *)&o1);
        intel_sub_group_2d_block_write_16b_8r16x1c(Out, 1024, M, 1024, (int2)(col_base + 32, row0), (ushort *)&o2);
        intel_sub_group_2d_block_write_16b_8r16x1c(Out, 1024, M, 1024, (int2)(col_base + 48, row0), (ushort *)&o3);
    }
}

/* 8-bit Q_i8, K_i8, V_e4m3 Window QKV (50% QKV DRAM write, 2x faster than FP16 output!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void qkv_win_i8_8b(
    global ushort *Img_i8, global uint *B, global float *sx_img, global float *sw,
    global ushort *Q_i8, global ushort *K_i8, global ushort *V_e4,
    int M, int channels, int heads, int H, int W, int win_cols, int pad_top, int pad_left,
    int sg_n, int swap_grid)
{
    int sg = get_sub_group_id();
    int sx_i = (sg_n == 1) ? 0 : (sg & (sg_n - 1));
    int sy_i = (sg_n == 1) ? sg : (sg / sg_n);
    int wm = (get_local_size(0) * get_local_size(1) / 16) / sg_n;
    int gx = swap_grid ? get_group_id(1) : get_group_id(0);
    int gy = swap_grid ? get_group_id(0) : get_group_id(1);
    int cb = (gx * sg_n + sx_i) * 2;
    int col = cb * 32;
    int row = (gy * wm + sy_i) * 32;
    int N = channels * 3;
    if (row >= M || col >= N) return;

    int win = row >> 6;
    int sub_y0 = (row & 63) >> 3;
    int wy0 = (win / win_cols) * 8 + sub_y0 - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;

    bool v0 = (wy0 + 0 >= 0 && wy0 + 0 < H);
    bool v1 = (wy0 + 1 >= 0 && wy0 + 1 < H);
    bool v2 = (wy0 + 2 >= 0 && wy0 + 2 < H);
    bool v3 = (wy0 + 3 >= 0 && wy0 + 3 < H);
    size_t row_us = (size_t)W * (size_t)(channels >> 1);
    global ushort *p0 = Img_i8 + (size_t)(v0 ? (wy0 + 0) : 0) * row_us;
    global ushort *p1 = Img_i8 + (size_t)(v1 ? (wy0 + 1) : 0) * row_us;
    global ushort *p2 = Img_i8 + (size_t)(v2 ? (wy0 + 2) : 0) * row_us;
    global ushort *p3 = Img_i8 + (size_t)(v3 ? (wy0 + 3) : 0) * row_us;

    size_t b_stride = (size_t)(channels >> 2) * 32u;
    global uint *Bp0 = B + (size_t)cb * b_stride;
    global uint *Bp1 = Bp0 + b_stride;

    int8 c0[4] = {0}, c1[4] = {0}, c2[4] = {0}, c3[4] = {0};
    for (int k = 0; k < channels; k += 64) {
        ushort16 a0 = (ushort16)(0), a1 = (ushort16)(0), a2 = (ushort16)(0), a3 = (ushort16)(0);
        if (v0) intel_sub_group_2d_block_read_16b_8r16x2c(p0, channels, W, channels, (int2)(k >> 1, wx0), (ushort *)&a0);
        if (v1) intel_sub_group_2d_block_read_16b_8r16x2c(p1, channels, W, channels, (int2)(k >> 1, wx0), (ushort *)&a1);
        if (v2) intel_sub_group_2d_block_read_16b_8r16x2c(p2, channels, W, channels, (int2)(k >> 1, wx0), (ushort *)&a2);
        if (v3) intel_sub_group_2d_block_read_16b_8r16x2c(p3, channels, W, channels, (int2)(k >> 1, wx0), (ushort *)&a3);
        global uint *q0 = Bp0 + (size_t)(k >> 2) * 32u;
        global uint *q1 = Bp1 + (size_t)(k >> 2) * 32u;
        uint8 b0 = intel_sub_group_block_read8(q0), b1 = intel_sub_group_block_read8(q0 + 128);
        uint8 b2 = intel_sub_group_block_read8(q1), b3 = intel_sub_group_block_read8(q1 + 128);
        c0[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.lo), as_int8(b0), c0[0]);
        c1[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.lo), as_int8(b1), c1[0]);
        c2[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.lo), as_int8(b2), c2[0]);
        c3[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.lo), as_int8(b3), c3[0]);
        c0[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.lo), as_int8(b0), c0[1]);
        c1[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.lo), as_int8(b1), c1[1]);
        c2[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.lo), as_int8(b2), c2[1]);
        c3[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.lo), as_int8(b3), c3[1]);
        c0[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.lo), as_int8(b0), c0[2]);
        c1[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.lo), as_int8(b1), c1[2]);
        c2[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.lo), as_int8(b2), c2[2]);
        c3[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.lo), as_int8(b3), c3[2]);
        c0[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.lo), as_int8(b0), c0[3]);
        c1[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.lo), as_int8(b1), c1[3]);
        c2[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.lo), as_int8(b2), c2[3]);
        c3[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.lo), as_int8(b3), c3[3]);
        b0 = intel_sub_group_block_read8(q0 + 256); b1 = intel_sub_group_block_read8(q0 + 384);
        b2 = intel_sub_group_block_read8(q1 + 256); b3 = intel_sub_group_block_read8(q1 + 384);
        c0[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.hi), as_int8(b0), c0[0]);
        c1[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.hi), as_int8(b1), c1[0]);
        c2[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.hi), as_int8(b2), c2[0]);
        c3[0] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a0.hi), as_int8(b3), c3[0]);
        c0[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.hi), as_int8(b0), c0[1]);
        c1[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.hi), as_int8(b1), c1[1]);
        c2[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.hi), as_int8(b2), c2[1]);
        c3[1] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a1.hi), as_int8(b3), c3[1]);
        c0[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.hi), as_int8(b0), c0[2]);
        c1[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.hi), as_int8(b1), c1[2]);
        c2[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.hi), as_int8(b2), c2[2]);
        c3[2] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a2.hi), as_int8(b3), c3[2]);
        c0[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.hi), as_int8(b0), c0[3]);
        c1[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.hi), as_int8(b1), c1[3]);
        c2[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.hi), as_int8(b2), c2[3]);
        c3[3] = intel_sub_group_i8_i8_matrix_mad_k32(as_short8(a3.hi), as_int8(b3), c3[3]);
    }

    uint lane = (uint)get_sub_group_local_id();
    float w0 = sw[col + lane], w1 = sw[col + 16 + lane];
    float w2 = sw[col + 32 + lane], w3 = sw[col + 48 + lane];
    int part = col / channels;
    int head0 = (col - part * channels) >> 5;
    global ushort *dst = (part == 0) ? Q_i8 : ((part == 1) ? K_i8 : V_e4);
    bool interior_x = (wx0 >= 0 && wx0 + 8 <= W);
    size_t db0 = ((size_t)win * (size_t)heads + (size_t)head0) * 64u;
    size_t db1 = db0 + 64u;
    int tok_base = row & 63;
    #pragma unroll
    for (int i = 0; i < 4; ++i) {
        int r = row + 8 * i;
        if (r < M) {
            float8 a0 = convert_float8(c0[i]) * w0, a1 = convert_float8(c1[i]) * w1;
            float8 a2 = convert_float8(c2[i]) * w2, a3 = convert_float8(c3[i]) * w3;
            size_t tok = (size_t)(tok_base + 8 * i);
            global ushort *dp0 = dst + (db0 + tok) * 16u;
            global ushort *dp1 = dst + (db1 + tok) * 16u;
            if (part < 2) {
                float8 rv0 = fast_norm_rcp_f8(a0, a1, 127.0f);
                float8 rv1 = fast_norm_rcp_f8(a2, a3, 127.0f);
                ushort8 u0 = as_ushort8(pack_8x32_i8(convert_char8_sat_rte(a0 * rv0), convert_char8_sat_rte(a1 * rv0), lane));
                ushort8 u1 = as_ushort8(pack_8x32_i8(convert_char8_sat_rte(a2 * rv1), convert_char8_sat_rte(a3 * rv1), lane));
                intel_sub_group_2d_block_write_16b_8r16x1c(dp0, 32, 8, 32, (int2)(0, 0), (ushort *)&u0);
                intel_sub_group_2d_block_write_16b_8r16x1c(dp1, 32, 8, 32, (int2)(0, 0), (ushort *)&u1);
            } else {
                float8 sc = (float8)(0.0f);
                int wy = wy0 + i;
                if (wy >= 0 && wy < H) {
                    if (interior_x) {
                        sc = vload8(0, sx_img + (size_t)wy * (size_t)W + (size_t)wx0);
                    } else {
                        global const float *sr = sx_img + (size_t)wy * (size_t)W;
                        float sv[8];
                        #pragma unroll
                        for (int t = 0; t < 8; ++t) {
                            int x = wx0 + t;
                            sv[t] = (x >= 0 && x < W) ? sr[x] : 0.0f;
                        }
                        sc = (float8)(sv[0], sv[1], sv[2], sv[3], sv[4], sv[5], sv[6], sv[7]);
                    }
                }
                ushort4 e0 = pack_e4m3_rows4(a0 * sc), e1 = pack_e4m3_rows4(a1 * sc);
                ushort4 e2 = pack_e4m3_rows4(a2 * sc), e3 = pack_e4m3_rows4(a3 * sc);
                intel_sub_group_2d_block_write_16b_4r16x1c(dp0, 64, 4, 64, (int2)(0,  0), (ushort *)&e0);
                intel_sub_group_2d_block_write_16b_4r16x1c(dp0, 64, 4, 64, (int2)(16, 0), (ushort *)&e1);
                intel_sub_group_2d_block_write_16b_4r16x1c(dp1, 64, 4, 64, (int2)(0,  0), (ushort *)&e2);
                intel_sub_group_2d_block_write_16b_4r16x1c(dp1, 64, 4, 64, (int2)(16, 0), (ushort *)&e3);
            }
        }
    }
}

/* 8-bit Q_i8, K_i8, V_e4m3 Bottleneck ViT QKV (50% QKV DRAM write -> feeds global_attention_8b!) */
__attribute__((intel_reqd_sub_group_size(16)))
kernel void qkv_vit_i8_8b(
    global ushort *A, global uint *B, global float *sx, global float *sw,
    global ushort *Q_i8, global ushort *K_i8, global ushort *V_e4,
    int M, int channels, int heads, int sg_n, int swap_grid)
{
    int sg = get_sub_group_id();
    int sx_i = (sg_n == 1) ? 0 : (sg & (sg_n - 1));
    int sy_i = (sg_n == 1) ? sg : (sg / sg_n);
    int wm = (get_local_size(0) * get_local_size(1) / 16) / sg_n;
    int gx = swap_grid ? get_group_id(1) : get_group_id(0);
    int gy = swap_grid ? get_group_id(0) : get_group_id(1);
    int cb = (gx * sg_n + sx_i) * 2;
    int col = cb * 32;
    int row = (gy * wm + sy_i) * 32;
    int N = channels * 3;
    if (row >= M || col >= N) return;

    size_t b_stride = (size_t)(channels >> 2) * 32u;
    global uint *Bp0 = B + (size_t)cb * b_stride;
    global uint *Bp1 = Bp0 + b_stride;

    int8 c0[4] = {0}, c1[4] = {0}, c2[4] = {0}, c3[4] = {0};
    for (int k = 0; k < channels; k += 64) {
        ushort16 x0[2], x1[2];
        intel_sub_group_2d_block_read_16b_16r16x2c(A, channels, M, channels, (int2)(k >> 1, row),      (ushort *)x0);
        intel_sub_group_2d_block_read_16b_16r16x2c(A, channels, M, channels, (int2)(k >> 1, row + 16), (ushort *)x1);
        global uint *p0 = Bp0 + (size_t)(k >> 2) * 32u;
        global uint *p1 = Bp1 + (size_t)(k >> 2) * 32u;
        I8_B32X64_K64_STEP(x0, x1, p0, p1, c0, c1, c2, c3);
    }

    uint lane = (uint)get_sub_group_local_id();
    float w0 = sw[col + lane], w1 = sw[col + 16 + lane];
    float w2 = sw[col + 32 + lane], w3 = sw[col + 48 + lane];
    int part = col / channels;
    int head0 = (col - part * channels) >> 5;
    global ushort *dst = (part == 0) ? Q_i8 : ((part == 1) ? K_i8 : V_e4);
    size_t plane0 = (size_t)head0 * (size_t)M;
    size_t plane1 = plane0 + (size_t)M;
    #pragma unroll
    for (int i = 0; i < 4; ++i) {
        int r = row + 8 * i;
        if (r < M) {
            float8 a0 = convert_float8(c0[i]) * w0, a1 = convert_float8(c1[i]) * w1;
            float8 a2 = convert_float8(c2[i]) * w2, a3 = convert_float8(c3[i]) * w3;
            global ushort *dp0 = dst + (plane0 + (size_t)r) * 16u;
            global ushort *dp1 = dst + (plane1 + (size_t)r) * 16u;
            if (part < 2) {
                float8 rv0 = fast_norm_rcp_f8(a0, a1, 127.0f);
                float8 rv1 = fast_norm_rcp_f8(a2, a3, 127.0f);
                ushort8 u0 = as_ushort8(pack_8x32_i8(convert_char8_sat_rte(a0 * rv0), convert_char8_sat_rte(a1 * rv0), lane));
                ushort8 u1 = as_ushort8(pack_8x32_i8(convert_char8_sat_rte(a2 * rv1), convert_char8_sat_rte(a3 * rv1), lane));
                intel_sub_group_2d_block_write_16b_8r16x1c(dp0, 32, 8, 32, (int2)(0, 0), (ushort *)&u0);
                intel_sub_group_2d_block_write_16b_8r16x1c(dp1, 32, 8, 32, (int2)(0, 0), (ushort *)&u1);
            } else {
                float8 sc = vload8(0, sx + r);
                ushort4 e0 = pack_e4m3_rows4(a0 * sc), e1 = pack_e4m3_rows4(a1 * sc);
                ushort4 e2 = pack_e4m3_rows4(a2 * sc), e3 = pack_e4m3_rows4(a3 * sc);
                intel_sub_group_2d_block_write_16b_4r16x1c(dp0, 64, 4, 64, (int2)(0,  0), (ushort *)&e0);
                intel_sub_group_2d_block_write_16b_4r16x1c(dp0, 64, 4, 64, (int2)(16, 0), (ushort *)&e1);
                intel_sub_group_2d_block_write_16b_4r16x1c(dp1, 64, 4, 64, (int2)(0,  0), (ushort *)&e2);
                intel_sub_group_2d_block_write_16b_4r16x1c(dp1, 64, 4, 64, (int2)(16, 0), (ushort *)&e3);
            }
        }
    }
}

#endif /* NR_GRF_256 */
#endif /* NO_E4M3 */
