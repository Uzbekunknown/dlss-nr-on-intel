/*
 * xe2_fast_xve.cl — Fast-Mode (XMX_OPENCL=fast) C=32 to 256 kernels written for the Xe2 vector engine
 *
 * The matrix unit takes 16 clocks for one 8x8 DPAS and a core loads a 512-byte weight tile in about 21
 * a thread, so kernels that load a tile for eight rows wait for the loads. Here a subgroup owns sixteen
 * rows: two pixel rows of a window, four subgroups a window (and head). Sums stay in half precision,
 * which halves the registers and keeps every kernel in the 128-GRF mode with its eight threads, and the
 * arithmetic between the DPAS runs 32 halves an instruction through inline vISA.
 *
 * A program of its own: where a driver refuses it, the host keeps the kernels of xe2_kernels.cl.
 * The host derives three weights for these kernels (see xve_* packers below):
 *   W2    times 0.89453125, the gate's constant factor;
 *   W_qkv with the V columns over 8, so attention sums stay inside a half;
 *   Bias  as the offset of the softmax weight's saturating form, in half.
 */
#pragma OPENCL EXTENSION cl_khr_fp16 : enable
#pragma OPENCL FP_CONTRACT OFF

#define XVE_KERNEL __attribute__((intel_reqd_sub_group_size(16))) kernel void
#define COSINE_NORM_FLOOR 0.00006198883056640625f

half8 __builtin_IB_sub_group16_fdpas_hf_hf_hf_hf_8_8(half8 acc, short8 a, int8 b);
half4 __builtin_IB_sub_group16_fdpas_hf_hf_hf_hf_8_4(half4 acc, short4 a, int8 b);
/* 2D stores of 32 halves a row. The extension's own stop at sixteen, half a cache line. */
void __builtin_IB_subgroup_block_write_flat_u16_m8k32v1(long base, int width_1, int height_1, int pitch_1, int2 at, ushort16 v);
void __builtin_IB_subgroup_block_write_flat_u16_m4k32v1(long base, int width_1, int height_1, int pitch_1, int2 at, ushort8 v);
#define DPAS_H(a, w, acc) __builtin_IB_sub_group16_fdpas_hf_hf_hf_hf_8_8((acc), as_short8(a), as_int8(w))
#define DPAS_H4(a, w, acc) __builtin_IB_sub_group16_fdpas_hf_hf_hf_hf_8_4((acc), as_short4(a), as_int8(w))
#define DPAS_F(a, w, acc) intel_sub_group_f16_f16_matrix_mad_k16(as_short8(a), as_int8(w), (acc))

/* ============================================================================
 * 1. Half arithmetic, 32 lanes an instruction. A half8 of a SIMD16 subgroup is
 *    8 rows x 16 lanes in four registers, two rows a register.
 * ============================================================================ */

#define R4(L) L("0") L("1") L("2") L("3")

/* gate / 0.89453125: x + |x| (1 - e^2), e = sat(1 - |x| / 4) */
inline half8 xve_gate(half8 x) {
    half8 e, t, r;
#define L1(i) "mad.sat (M1_NM, 32) %0(" i ",0)<1> (abs)%3(" i ",0)<1;1,0> 0xb400:hf 0x3c00:hf\n"
#define L2(i) "mad (M1_NM, 32) %1(" i ",0)<1> (-)%0(" i ",0)<1;1,0> %0(" i ",0)<1;1,0> 0x3c00:hf\n"
#define L3(i) "mad (M1_NM, 32) %2(" i ",0)<1> (abs)%3(" i ",0)<1;1,0> %1(" i ",0)<1;1,0> %3(" i ",0)<1;1,0>\n"
    __asm__(R4(L1) R4(L2) R4(L3) : "=rw"(e), "=rw"(t), "=rw"(r) : "rw"(x));
#undef L1
#undef L2
#undef L3
    return r;
}

/* E4M3 rounding, as publish_half8 of xe2_kernels.cl: adding and taking away 1.5 * 2^(e + 7) leaves three
 * fraction bits, with e no lower than FLOOR's so the smallest values share one step. The network was trained
 * on it: without it between the layers some pictures come out in another style altogether. */
#define DEFINE_E4M3(NAME, TOP, FLOOR) \
inline half8 NAME(half8 x) { \
    half8 m, r; \
    ushort8 e, y; \
    __asm__("min (M1_NM, 32) %0(0,0)<1> (abs)%1(0,0)<1;1,0> " TOP ":hf\n" "min (M1_NM, 32) %0(1,0)<1> (abs)%1(1,0)<1;1,0> " TOP ":hf\n" \
            "min (M1_NM, 32) %0(2,0)<1> (abs)%1(2,0)<1;1,0> " TOP ":hf\n" "min (M1_NM, 32) %0(3,0)<1> (abs)%1(3,0)<1;1,0> " TOP ":hf\n" \
            : "=rw"(m) : "rw"(x)); \
    __asm__(R4(E4M3_EXP) \
            "max (M1_NM, 32) %0(0,0)<1> %0(0,0)<1;1,0> " FLOOR ":uw\n" "max (M1_NM, 32) %0(1,0)<1> %0(1,0)<1;1,0> " FLOOR ":uw\n" \
            "max (M1_NM, 32) %0(2,0)<1> %0(2,0)<1;1,0> " FLOOR ":uw\n" "max (M1_NM, 32) %0(3,0)<1> %0(3,0)<1;1,0> " FLOOR ":uw\n" \
            R4(E4M3_MAGIC) : "=rw"(e) : "rw"(as_ushort8(m))); \
    __asm__(R4(E4M3_ADD) R4(E4M3_SUB) : "=rw"(r) : "rw"(m), "rw"(as_half8(e))); \
    __asm__(R4(E4M3_SIGN) : "=rw"(y) : "rw"(as_ushort8(r)), "rw"(as_ushort8(x))); \
    return as_half8(y); \
}
#define E4M3_EXP(i)   "and (M1_NM, 32) %0(" i ",0)<1> %1(" i ",0)<1;1,0> 0x7c00:uw\n"
#define E4M3_MAGIC(i) "add (M1_NM, 32) %0(" i ",0)<1> %0(" i ",0)<1;1,0> 0x1e00:uw\n"
#define E4M3_ADD(i)   "add (M1_NM, 32) %0(" i ",0)<1> %1(" i ",0)<1;1,0> %2(" i ",0)<1;1,0>\n"
#define E4M3_SUB(i)   "add (M1_NM, 32) %0(" i ",0)<1> %0(" i ",0)<1;1,0> (-)%2(" i ",0)<1;1,0>\n"
#define E4M3_SIGN(i)  "bfn.xD8 (M1_NM, 32) %0(" i ",0)<1> 0x8000:uw %2(" i ",0)<1;1,0> %1(" i ",0)<1;1,0>\n"
DEFINE_E4M3(xve_e4m3, "0x5f00", "0x2400")   /* to 448 */
DEFINE_E4M3(xve_e4m3_v, "0x5300", "0x1800") /* the same for V / 8 */

/* a^2 + b^2 */
inline half8 xve_sq2(half8 a, half8 b) {
    half8 r;
#define L1(i) "mul (M1_NM, 32) %0(" i ",0)<1> %1(" i ",0)<1;1,0> %1(" i ",0)<1;1,0>\n"
#define L2(i) "mad (M1_NM, 32) %0(" i ",0)<1> %2(" i ",0)<1;1,0> %2(" i ",0)<1;1,0> %0(" i ",0)<1;1,0>\n"
    __asm__(R4(L1) R4(L2) : "=rw"(r) : "rw"(a), "rw"(b));
#undef L1
#undef L2
    return r;
}

inline half8 xve_add(half8 a, half8 b) {
    half8 r;
#define L1(i) "add (M1_NM, 32) %0(" i ",0)<1> %1(" i ",0)<1;1,0> %2(" i ",0)<1;1,0>\n"
    __asm__(R4(L1) : "=rw"(r) : "rw"(a), "rw"(b));
#undef L1
    return r;
}

/* Every row times one value a lane. */
inline half8 xve_mul_lanes(half8 a, half c) {
    half8 r;
    half2 cc;
#define L1(i) "mul (M1_NM, 32) %0(" i ",0)<1> %2(" i ",0)<1;1,0> %1(0,0)<1;1,0>\n"
    __asm__("mov (M1_NM, 32) %1(0,0)<1> %3(0,0)<0;16,1>\n" R4(L1)
            : "=rw"(r), "=rw"(cc) : "rw"(a), "rw"(c));
#undef L1
    return r;
}

/* skip * cs + (each row of `up` twice) * sn */
inline half8 xve_merge_up(half8 skip, half4 up, half cs, half sn) {
    half8 r, u;
    half2 c, s;
#define L1(i, g, at) "mov (M1_NM, 32) %1(" i ",0)<1> %5(" g "," at ")<0;16,1>\n"
#define L2(i) "mul (M1_NM, 32) %0(" i ",0)<1> %4(" i ",0)<1;1,0> %2(0,0)<1;1,0>\n"
#define L3(i) "mad (M1_NM, 32) %0(" i ",0)<1> %1(" i ",0)<1;1,0> %3(0,0)<1;1,0> %0(" i ",0)<1;1,0>\n"
    __asm__("mov (M1_NM, 32) %2(0,0)<1> %6(0,0)<0;16,1>\n" "mov (M1_NM, 32) %3(0,0)<1> %7(0,0)<0;16,1>\n"
            L1("0", "0", "0") L1("1", "0", "16") L1("2", "1", "0") L1("3", "1", "16") R4(L2) R4(L3)
            : "=rw"(r), "=rw"(u), "=rw"(c), "=rw"(s) : "rw"(skip), "rw"(up), "rw"(cs), "rw"(sn));
#undef L1
#undef L2
#undef L3
    return r;
}

/* Row i of a and b times lane FIRST + i of c. */
#define DEFINE_MUL_ROWS(NAME, C0, C2, C4, C6) \
inline void NAME(half8 *a, half8 *b, half c) { \
    half8 x = *a, y = *b, m, r, s; \
    __asm__("mov (M1_NM, 32) %2(0,0)<1> %5(0," C0 ")<1;16,0>\n" "mov (M1_NM, 32) %2(1,0)<1> %5(0," C2 ")<1;16,0>\n" \
            "mov (M1_NM, 32) %2(2,0)<1> %5(0," C4 ")<1;16,0>\n" "mov (M1_NM, 32) %2(3,0)<1> %5(0," C6 ")<1;16,0>\n" \
            "mul (M1_NM, 32) %0(0,0)<1> %3(0,0)<1;1,0> %2(0,0)<1;1,0>\n" "mul (M1_NM, 32) %0(1,0)<1> %3(1,0)<1;1,0> %2(1,0)<1;1,0>\n" \
            "mul (M1_NM, 32) %0(2,0)<1> %3(2,0)<1;1,0> %2(2,0)<1;1,0>\n" "mul (M1_NM, 32) %0(3,0)<1> %3(3,0)<1;1,0> %2(3,0)<1;1,0>\n" \
            "mul (M1_NM, 32) %1(0,0)<1> %4(0,0)<1;1,0> %2(0,0)<1;1,0>\n" "mul (M1_NM, 32) %1(1,0)<1> %4(1,0)<1;1,0> %2(1,0)<1;1,0>\n" \
            "mul (M1_NM, 32) %1(2,0)<1> %4(2,0)<1;1,0> %2(2,0)<1;1,0>\n" "mul (M1_NM, 32) %1(3,0)<1> %4(3,0)<1;1,0> %2(3,0)<1;1,0>\n" \
            : "=rw"(r), "=rw"(s), "=rw"(m) : "rw"(x), "rw"(y), "rw"(c)); \
    *a = r; \
    *b = s; \
}
DEFINE_MUL_ROWS(xve_mul_rows_lo, "0", "2", "4", "6")
DEFINE_MUL_ROWS(xve_mul_rows_hi, "8", "10", "12", "14")

/* Sums of sixteen rows, row i's in lane i. DPAS against ones leaves each row's sum in all its lanes. */
inline float xve_row_sums(half8 a, half8 b) {
    int8 ones = (int8)(0x3c003c00);
    float8 x = DPAS_F(a, ones, (float8)(0.0f)), y = DPAS_F(b, ones, (float8)(0.0f));
    float r;
#define L1(i, at) "mov (M1_NM, 1) %0(0," at ")<1> %1(" i ",0)<0;1,0>\n"
#define L2(i, at) "mov (M1_NM, 1) %0(0," at ")<1> %2(" i ",0)<0;1,0>\n"
    __asm__(L1("0", "0") L1("1", "1") L1("2", "2") L1("3", "3") L1("4", "4") L1("5", "5") L1("6", "6") L1("7", "7")
            L2("0", "8") L2("1", "9") L2("2", "10") L2("3", "11") L2("4", "12") L2("5", "13") L2("6", "14") L2("7", "15")
            : "=rw"(r) : "rw"(x), "rw"(y));
#undef L1
#undef L2
    return r;
}

/* The softmax weight: a = clamp(logit * 0.044921875 + bias * 0.044921875 + 1.30078125, 1.03125, 1.5693359375),
 * its bits shifted left by five. Written as y = sat(logit * A + bias'), a = y * 0.5380859375 + 1.03125. The
 * shift leaves the sign set on every weight, which the division by their sum cancels. */
inline half8 xve_weight(half8 logit, half8 bias) {
    half8 y;
#define L1(i) "mad.sat (M1_NM, 32) %0(" i ",0)<1> %1(" i ",0)<1;1,0> 0x2d58:hf %2(" i ",0)<1;1,0>\n"
#define L2(i) "mad (M1_NM, 32) %0(" i ",0)<1> %0(" i ",0)<1;1,0> 0x384e:hf 0x3c20:hf\n"
    __asm__(R4(L1) R4(L2) : "=rw"(y) : "rw"(logit), "rw"(bias));
#undef L1
#undef L2
    ushort8 u = as_ushort8(y), v;
#define L1(i) "shl (M1_NM, 32) %0(" i ",0)<1> %1(" i ",0)<1;1,0> 5:uw\n"
    __asm__(R4(L1) : "=rw"(v) : "rw"(u));
#undef L1
    return as_half8(v);
}

/* Sixteen key rows of two 16-channel tiles into DPAS's b layout, [8 channel pairs][16 keys]: each pass takes
 * every other dword of a register pair. The aliases are names, so a kernel may use this once. */
#define TRANSPOSE_16X8(A, B, D, T, U) \
    "mov (M1_NM, 16) " T "(0,0)<1> " A "(0,0)<2;1,0>\n" "mov (M1_NM, 16) " T "(1,0)<1> " A "(2,0)<2;1,0>\n" \
    "mov (M1_NM, 16) " T "(2,0)<1> " B "(0,0)<2;1,0>\n" "mov (M1_NM, 16) " T "(3,0)<1> " B "(2,0)<2;1,0>\n" \
    "mov (M1_NM, 16) " T "(4,0)<1> " A "(0,1)<2;1,0>\n" "mov (M1_NM, 16) " T "(5,0)<1> " A "(2,1)<2;1,0>\n" \
    "mov (M1_NM, 16) " T "(6,0)<1> " B "(0,1)<2;1,0>\n" "mov (M1_NM, 16) " T "(7,0)<1> " B "(2,1)<2;1,0>\n" \
    "mov (M1_NM, 16) " U "(0,0)<1> " T "(0,0)<2;1,0>\n" "mov (M1_NM, 16) " U "(1,0)<1> " T "(2,0)<2;1,0>\n" \
    "mov (M1_NM, 16) " U "(2,0)<1> " T "(0,1)<2;1,0>\n" "mov (M1_NM, 16) " U "(3,0)<1> " T "(2,1)<2;1,0>\n" \
    "mov (M1_NM, 16) " U "(4,0)<1> " T "(4,0)<2;1,0>\n" "mov (M1_NM, 16) " U "(5,0)<1> " T "(6,0)<2;1,0>\n" \
    "mov (M1_NM, 16) " U "(6,0)<1> " T "(4,1)<2;1,0>\n" "mov (M1_NM, 16) " U "(7,0)<1> " T "(6,1)<2;1,0>\n" \
    "mov (M1_NM, 16) " D "(0,0)<1> " U "(0,0)<2;1,0>\n" "mov (M1_NM, 16) " D "(4,0)<1> " U "(0,1)<2;1,0>\n" \
    "mov (M1_NM, 16) " D "(2,0)<1> " U "(2,0)<2;1,0>\n" "mov (M1_NM, 16) " D "(6,0)<1> " U "(2,1)<2;1,0>\n" \
    "mov (M1_NM, 16) " D "(1,0)<1> " U "(4,0)<2;1,0>\n" "mov (M1_NM, 16) " D "(5,0)<1> " U "(4,1)<2;1,0>\n" \
    "mov (M1_NM, 16) " D "(3,0)<1> " U "(6,0)<2;1,0>\n" "mov (M1_NM, 16) " D "(7,0)<1> " U "(6,1)<2;1,0>\n"
inline void xve_key_tiles(half8 a0, half8 a1, half8 b0, half8 b1, uint8 *ka, uint8 *kb) {
    uint8 x, y, t, u, t2, u2;
    __asm__(".decl NRKA0 v_type=G type=ud num_elts=64 align=GRF alias=<%6,0>\n" ".decl NRKA1 v_type=G type=ud num_elts=64 align=GRF alias=<%7,0>\n"
            ".decl NRKB0 v_type=G type=ud num_elts=64 align=GRF alias=<%8,0>\n" ".decl NRKB1 v_type=G type=ud num_elts=64 align=GRF alias=<%9,0>\n"
            TRANSPOSE_16X8("NRKA0", "NRKA1", "%0", "%2", "%3") TRANSPOSE_16X8("NRKB0", "NRKB1", "%1", "%4", "%5")
            : "=rw"(x), "=rw"(y), "=rw"(t), "=rw"(u), "=rw"(t2), "=rw"(u2) : "rw"(a0), "rw"(a1), "rw"(b0), "rw"(b1));
    *ka = x;
    *kb = y;
}

/* ============================================================================
 * 2. Weights derived once by the host's xve pass
 * ============================================================================ */

/* Columns first..row-1 of each row times scale, the rest as they are. */
kernel void xve_scale_weights(global const half *src, global half *dst, uint n, uint row, uint first, float scale) {
    uint i = get_global_id(0);
    if (i >= n) return;
    float v = convert_float(src[i]);
    dst[i] = convert_half_rte((i % row) >= first ? v * scale : v);
}

kernel void xve_pack_bias(global const float *src, global half *dst, uint n) {
    uint i = get_global_id(0);
    if (i < n)
        dst[i] = convert_half_rte((src[i] * 0.044921875f + (1.30078125f - 1.03125f)) * (1.0f / 0.5380859375f));
}

/* ============================================================================
 * 3. Sixteen-row stages. Arrays of two hold rows 0-7 and 8-15: the two pixel rows of a strip.
 * ============================================================================ */

/* One weight tile of 16 inputs x 32 outputs. */
#define LOAD_W32(W, bytes, rows, col, row, w) \
    intel_sub_group_2d_block_read_transform_16b_16r16x2c((W), (bytes), (rows), (bytes), (int2)((col), (row)), (uint *)&(w))

/* s0/s1 += W2 gate(W1 x), C = 32, hidden 128 */
inline void ffn_c32(const half8 *x0, const half8 *x1, half8 *s0, half8 *s1, global half *W1, global half *W2) {
    #pragma unroll
    for (int hc = 0; hc < 128; hc += 16) {
        uint8 wa, wb;
        uint16 wc;
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1, 256, 32, 256, (int2)(hc, 0),  (uint *)&wa);
        intel_sub_group_2d_block_read_transform_16b_16r16x1c(W1, 256, 32, 256, (int2)(hc, 16), (uint *)&wb);
        LOAD_W32(W2, 64, 128, 0, hc, wc);
        half8 h0 = DPAS_H(x0[0], wa, (half8)(0.0h));
        half8 h1 = DPAS_H(x0[1], wa, (half8)(0.0h));
        h0 = xve_gate(DPAS_H(x1[0], wb, h0));
        h1 = xve_gate(DPAS_H(x1[1], wb, h1));
        s0[0] = DPAS_H(h0, wc.lo, s0[0]);
        s0[1] = DPAS_H(h1, wc.lo, s0[1]);
        s1[0] = DPAS_H(h0, wc.hi, s1[0]);
        s1[1] = DPAS_H(h1, wc.hi, s1[1]);
    }
}

/* Rows of (a, b) to unit length times scale. */
inline void normalize16(half8 *a, half8 *b, float scale) {
    float t = xve_row_sums(xve_sq2(a[0], b[0]), xve_sq2(a[1], b[1]));
    half n = convert_half_rte(native_rsqrt(fmax(t, COSINE_NORM_FLOOR)) * scale);
    xve_mul_rows_lo(&a[0], &b[0], n);
    xve_mul_rows_hi(&a[1], &b[1], n);
}

/* K and V of one head of a window: a strip writes one tile of each half of the channels. */
typedef struct { uint K[2][4][8][16]; uint V[2][4][8][16]; } head_slm;

inline void store_v(local head_slm *s, int strip, const half8 *v0, const half8 *v1) {
    half8 a = xve_e4m3_v(v0[0]), b = xve_e4m3_v(v0[1]), c = xve_e4m3_v(v1[0]), d = xve_e4m3_v(v1[1]);
    intel_sub_group_block_write8(&s->V[0][strip][0][0], (uint8)(as_uint4(a), as_uint4(b)));
    intel_sub_group_block_write8(&s->V[1][strip][0][0], (uint8)(as_uint4(c), as_uint4(d)));
}

inline void store_k(local head_slm *s, int strip, const half8 *k0, const half8 *k1) {
    uint8 a, b;
    xve_key_tiles(k0[0], k0[1], k1[0], k1[1], &a, &b);
    intel_sub_group_block_write8(&s->K[0][strip][0][0], a);
    intel_sub_group_block_write8(&s->K[1][strip][0][0], b);
}

/* c0/c1 = softmax(q K^T + bias) V for sixteen queries of one head */
inline void attend16(local head_slm *s, global half *Bias, int strip, const half8 *q0, const half8 *q1, half8 *c0, half8 *c1) {
    half8 t0 = 0.0h, t1 = 0.0h;
    c0[0] = c0[1] = c1[0] = c1[1] = (half8)(0.0h);
    #pragma unroll
    for (int kt = 0; kt < 4; ++kt) {
        uint8 ka = intel_sub_group_block_read8(&s->K[0][kt][0][0]);
        uint8 kb = intel_sub_group_block_read8(&s->K[1][kt][0][0]);
        half8 l0 = DPAS_H(q0[0], ka, (half8)(0.0h));
        half8 l1 = DPAS_H(q0[1], ka, (half8)(0.0h));
        l0 = DPAS_H(q1[0], kb, l0);
        l1 = DPAS_H(q1[1], kb, l1);
        ushort16 bh;
        intel_sub_group_2d_block_read_16b_16r16x1c(Bias, 128, 64, 128, (int2)(kt * 16, strip * 16), (ushort *)&bh);
        l0 = xve_weight(l0, as_half8(bh.lo));
        l1 = xve_weight(l1, as_half8(bh.hi));
        t0 = kt ? xve_add(t0, l0) : l0;
        t1 = kt ? xve_add(t1, l1) : l1;
        uint8 va = intel_sub_group_block_read8(&s->V[0][kt][0][0]);
        uint8 vb = intel_sub_group_block_read8(&s->V[1][kt][0][0]);
        c0[0] = DPAS_H(l0, va, c0[0]);
        c0[1] = DPAS_H(l1, va, c0[1]);
        c1[0] = DPAS_H(l0, vb, c1[0]);
        c1[1] = DPAS_H(l1, vb, c1[1]);
    }
    half n = convert_half_rte(native_recip(xve_row_sums(t0, t1)) * 8.0f); /* 8: V is stored over 8 */
    xve_mul_rows_lo(&c0[0], &c1[0], n);
    xve_mul_rows_hi(&c0[1], &c1[1], n);
    #pragma unroll
    for (int i = 0; i < 2; ++i) { c0[i] = xve_e4m3(c0[i]); c1[i] = xve_e4m3(c1[i]); }
}

/* The C = 32 window block on sixteen rows: s0/s1 in, the block's sums before the rounding in e/f. */
inline void window_c32(local head_slm *slm, global half *W_qkv, global half *W_out, global half *Bias,
                       global float *ResCos, global float *QkvScale, int strip,
                       const half8 *s0, const half8 *s1, half8 *e, half8 *f) {
    half8 r0[2], r1[2], a[2], b[2], q0[2], q1[2];
    #pragma unroll
    for (int i = 0; i < 2; ++i) { r0[i] = xve_e4m3(s0[i]); r1[i] = xve_e4m3(s1[i]); }
#define PROJECT_C32(col, o0, o1) do { \
        uint16 wa_, wb_; \
        LOAD_W32(W_qkv, 192, 32, (col), 0, wa_); \
        LOAD_W32(W_qkv, 192, 32, (col), 16, wb_); \
        o0[0] = DPAS_H(r0[0], wa_.lo, (half8)(0.0h)); o0[1] = DPAS_H(r0[1], wa_.lo, (half8)(0.0h)); \
        o1[0] = DPAS_H(r0[0], wa_.hi, (half8)(0.0h)); o1[1] = DPAS_H(r0[1], wa_.hi, (half8)(0.0h)); \
        o0[0] = DPAS_H(r1[0], wb_.lo, o0[0]); o0[1] = DPAS_H(r1[1], wb_.lo, o0[1]); \
        o1[0] = DPAS_H(r1[0], wb_.hi, o1[0]); o1[1] = DPAS_H(r1[1], wb_.hi, o1[1]); \
    } while (0)
    PROJECT_C32(64, a, b);
    store_v(slm, strip, a, b);
    PROJECT_C32(32, a, b);
    normalize16(a, b, 1.0f);
    store_k(slm, strip, a, b);
    PROJECT_C32(0, q0, q1);
    normalize16(q0, q1, QkvScale[0]);
#undef PROJECT_C32
    barrier(CLK_LOCAL_MEM_FENCE);
    attend16(slm, Bias, strip, q0, q1, a, b);
    int lane = get_sub_group_local_id();
    half rc0 = convert_half_rte(ResCos[lane]), rc1 = convert_half_rte(ResCos[16 + lane]);
    uint16 oa, ob;
    LOAD_W32(W_out, 64, 32, 0, 0, oa);
    LOAD_W32(W_out, 64, 32, 0, 16, ob);
    #pragma unroll
    for (int i = 0; i < 2; ++i) {
        half8 u = DPAS_H(a[i], oa.lo, xve_mul_lanes(s0[i], rc0));
        half8 v = DPAS_H(a[i], oa.hi, xve_mul_lanes(s1[i], rc1));
        e[i] = DPAS_H(b[i], ob.lo, u);
        f[i] = DPAS_H(b[i], ob.hi, v);
    }
}

/* Eight pixels of a row of C-channel halves: columns col..col+31. Pixels outside the row read zero. */
inline void read_px8(global half *img, int C, int col, int wy, int wx0, int H, int W, half8 *lo, half8 *hi) {
    ushort16 v = (ushort16)(0);
    if (wy >= 0 && wy < H)
        intel_sub_group_2d_block_read_16b_8r16x2c(img + (size_t)wy * (size_t)W * (size_t)C, C * 2, W, C * 2,
                                                  (int2)(col, wx0), (ushort *)&v);
    *lo = as_half8(v.lo);
    *hi = as_half8(v.hi);
}

/* The same for a float image of 32 channels. */
inline void read_px8_f32(global float *img, int wy, int wx0, int H, int W, half8 *lo, half8 *hi) {
    uint8 u = (uint8)(0), v = (uint8)(0);
    if (wy >= 0 && wy < H) {
        global float *row = img + (size_t)wy * (size_t)W * 32u;
        intel_sub_group_2d_block_read_32b_8r16x1c(row, 128, W, 128, (int2)(0, wx0), (uint *)&u);
        intel_sub_group_2d_block_read_32b_8r16x1c(row, 128, W, 128, (int2)(16, wx0), (uint *)&v);
    }
    *lo = convert_half8_rte(as_float8(u));
    *hi = convert_half8_rte(as_float8(v));
}

inline void store_px8(global half *img, int C, int col, int wy, int wx0, int W, half8 lo, half8 hi) {
    ushort8 a = as_ushort8(lo), b = as_ushort8(hi);
    __builtin_IB_subgroup_block_write_flat_u16_m8k32v1((long)(img + (size_t)wy * (size_t)W * (size_t)C), C * 2 - 1, W - 1, C * 2 - 1,
        (int2)(col, wx0), (ushort16)(a.s0, b.s0, a.s1, b.s1, a.s2, b.s2, a.s3, b.s3, a.s4, b.s4, a.s5, b.s5, a.s6, b.s6, a.s7, b.s7));
}

/* Four pixels: channels col..col+15 in the low four rows, the next sixteen in the high. */
inline void store_px4(global half *img, int C, int col, int y, int x, int W, half8 v) {
    ushort4 a = as_ushort4(v.lo), b = as_ushort4(v.hi);
    __builtin_IB_subgroup_block_write_flat_u16_m4k32v1((long)(img + (size_t)y * (size_t)W * (size_t)C), C * 2 - 1, W - 1, C * 2 - 1,
        (int2)(col, x), (ushort8)(a.s0, b.s0, a.s1, b.s1, a.s2, b.s2, a.s3, b.s3));
}

/* The same columns written, as halves rounded to E4M3 where epi asks for it, or widened to float. */
inline void write_px8(global uchar *dst, uint flags, int C, int col, int wy, int wx0, int H, int W, half8 lo, half8 hi) {
    if (wy < 0 || wy >= H) return;
    if (((flags >> 8) & 0xFu) != 0u) { lo = xve_e4m3(lo); hi = xve_e4m3(hi); }
    if (flags & 0x1000u) {
        store_px8((global half *)dst, C, col, wy, wx0, W, lo, hi);
    } else {
        global float *row = (global float *)dst + (size_t)wy * (size_t)W * (size_t)C;
        uint8 a = as_uint8(convert_float8(lo)), b = as_uint8(convert_float8(hi));
        intel_sub_group_2d_block_write_32b_8r16x1c(row, C * 4, W, C * 4, (int2)(col, wx0), (uint *)&a);
        intel_sub_group_2d_block_write_32b_8r16x1c(row, C * 4, W, C * 4, (int2)(col + 16, wx0), (uint *)&b);
    }
}

/* 2x2 means of two pixel rows, before the rounding: four pixels of channels 0-15, then of 16-31. */
inline half8 pool_pair(const half8 *e, const half8 *f) {
    half8 a = xve_add(e[0], e[1]), b = xve_add(f[0], f[1]);
    return xve_e4m3((half8)((a.even + a.odd) * 0.25h, (b.even + b.odd) * 0.25h));
}

/* The skip of both pixel rows and their 2x2 mean, C channels a pixel, columns col..col+31. */
inline void write_skip_pool(global half *SkipOut, global half *PoolOut, int C, int col, int wy, int wx0, int H, int W,
                            const half8 *e, const half8 *f) {
    if (wy < 0 || wy >= H) return;
    #pragma unroll
    for (int i = 0; i < 2; ++i) store_px8(SkipOut, C, col, wy + i, wx0, W, xve_e4m3(e[i]), xve_e4m3(f[i]));
    store_px4(PoolOut, C, col, wy / 2, wx0 / 2, W / 2, pool_pair(e, f));
}

/* ============================================================================
 * 4. C = 32: feed-forward and window block in one kernel, four subgroups a window
 * ============================================================================ */

/* The host fuses the stem only for an unshifted grid of whole windows. */
XVE_KERNEL xve_stem_window_pool(
    global half *Feat, global half *Adapter, global half *W1, global half *W2, global float *FfnCos,
    global half *W_qkv, global half *W_out, global half *SkipOut,
    global half *Bias, global float *ResCos, global float *QkvScale, global half *PoolOut,
    int num_windows, int H, int W, int win_cols)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int strip = get_sub_group_id(), lane = get_sub_group_local_id();
    local head_slm slm;
    int wy = (win / win_cols) * 8 + strip * 2;
    int wx0 = (win % win_cols) * 8;
    half8 x0[2], x1[2], s0[2], s1[2], e[2], f[2];
    half fc0 = convert_half_rte(FfnCos[lane]), fc1 = convert_half_rte(FfnCos[16 + lane]);
    uint16 ad;
    LOAD_W32(Adapter, 64, 16, 0, 0, ad);
    #pragma unroll
    for (int i = 0; i < 2; ++i) {
        ushort8 fa = intel_sub_group_block_read_us8((const global ushort *)(Feat + ((size_t)(wy + i) * W + wx0) * 16u));
        half8 a = DPAS_H(fa, ad.lo, (half8)(0.0h)), b = DPAS_H(fa, ad.hi, (half8)(0.0h));
        x0[i] = xve_e4m3(a);
        x1[i] = xve_e4m3(b);
        s0[i] = xve_mul_lanes(a, fc0);
        s1[i] = xve_mul_lanes(b, fc1);
    }
    ffn_c32(x0, x1, s0, s1, W1, W2);
    window_c32(&slm, W_qkv, W_out, Bias, ResCos, QkvScale, strip, s0, s1, e, f);

    /* Whole aligned windows: four pixels a block write beat the two column halves of a 2D one. */
    #pragma unroll
    for (int i = 0; i < 2; ++i) {
        global ushort *dst = (global ushort *)(SkipOut + ((size_t)(wy + i) * W + wx0) * 32u);
        ushort16 data = (ushort16)(as_ushort8(xve_e4m3(e[i])), as_ushort8(xve_e4m3(f[i])));
        intel_sub_group_block_write_us8(dst, data.s08192a3b);
        intel_sub_group_block_write_us8(dst + 128, data.s4c5d6e7f);
    }
    intel_sub_group_block_write_us8((global ushort *)(PoolOut + ((size_t)(wy / 2) * (W / 2) + wx0 / 2) * 32u),
                                    as_ushort8(pool_pair(e, f)).s04152637);
}

/* The host asks for even padding, so both rows of a strip lie under one row of the half-size input. */
XVE_KERNEL xve_merge_window_head(
    global half *Above, global half *Skip0, global float *SinCos,
    global half *W1, global half *W2, global float *FfnCos,
    global half *W_qkv, global half *W_out, global float *HeadOut,
    global half *Bias, global float *ResCos, global float *QkvScale, global half *HeadW,
    int num_windows, int H, int W, int above_w, int win_cols, int pad_top, int pad_left, int out_cols)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int strip = get_sub_group_id(), lane = get_sub_group_local_id();
    local head_slm slm;
    int wy = (win / win_cols) * 8 + strip * 2 - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    half8 x0[2], x1[2], s0[2], s1[2], e[2], f[2];
    half sn0 = convert_half_rte(SinCos[lane]), sn1 = convert_half_rte(SinCos[16 + lane]);
    half cs0 = convert_half_rte(SinCos[32 + lane]), cs1 = convert_half_rte(SinCos[48 + lane]);
    half fc0 = convert_half_rte(FfnCos[lane]), fc1 = convert_half_rte(FfnCos[16 + lane]);
    ushort8 up = (ushort8)(0);
    if (wy >= 0 && wy < H)
        intel_sub_group_2d_block_read_16b_4r16x2c(Above + (size_t)(wy >> 1) * (size_t)above_w * 32u, 64, W / 2, 64,
                                                  (int2)(0, wx0 / 2), (ushort *)&up);
    #pragma unroll
    for (int i = 0; i < 2; ++i) {
        half8 a, b;
        read_px8(Skip0, 32, 0, wy + i, wx0, H, W, &a, &b);
        a = xve_merge_up(a, as_half4(up.lo), cs0, sn0);
        b = xve_merge_up(b, as_half4(up.hi), cs1, sn1);
        x0[i] = xve_e4m3(a);
        x1[i] = xve_e4m3(b);
        s0[i] = xve_mul_lanes(a, fc0);
        s1[i] = xve_mul_lanes(b, fc1);
    }
    ffn_c32(x0, x1, s0, s1, W1, W2);
    window_c32(&slm, W_qkv, W_out, Bias, ResCos, QkvScale, strip, s0, s1, e, f);

    if (wy < 0 || wy >= H) return;
    uint8 hw0, hw1;
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(HeadW, 32, 32, 32, (int2)(0, 0), (uint *)&hw0);
    intel_sub_group_2d_block_read_transform_16b_16r16x1c(HeadW, 32, 32, 32, (int2)(0, 16), (uint *)&hw1);
    #pragma unroll
    for (int i = 0; i < 2; ++i) {
        float8 acc = DPAS_F(f[i], hw1, DPAS_F(e[i], hw0, (float8)(0.0f)));
        uint8 outv = as_uint8(acc);
        global float *row = HeadOut + (size_t)(wy + i) * (size_t)W * (size_t)out_cols;
        intel_sub_group_2d_block_write_32b_8r16x1c(row, out_cols * 4, W, out_cols * 4, (int2)(0, wx0), (uint *)&outv);
    }
}

/* x and the feed-forward's skip: x itself (mode 2), a half image (1) or a float one (0). */
inline void read_ffn_c32(global half *X, global uchar *Skip, int mode, int wy, int wx0, int H, int W, half fc0, half fc1,
                         half8 *x0, half8 *x1, half8 *s0, half8 *s1) {
    #pragma unroll
    for (int i = 0; i < 2; ++i) {
        half8 a, b;
        read_px8(X, 32, 0, wy + i, wx0, H, W, &x0[i], &x1[i]);
        if (mode == 2) {
            a = x0[i];
            b = x1[i];
        } else if (mode == 1) {
            read_px8((global half *)Skip, 32, 0, wy + i, wx0, H, W, &a, &b);
        } else {
            read_px8_f32((global float *)Skip, wy + i, wx0, H, W, &a, &b);
        }
        s0[i] = xve_mul_lanes(a, fc0);
        s1[i] = xve_mul_lanes(b, fc1);
    }
}

XVE_KERNEL xve_ffn_window_c32(
    global half *X, global half *W1, global half *W2, global uchar *FfnSkip, global float *FfnCos,
    global half *W_qkv, global half *W_out, global uchar *Target,
    global half *Bias, global float *ResCos, global float *QkvScale,
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left, int skip_mode, uint flags)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int strip = get_sub_group_id(), lane = get_sub_group_local_id();
    local head_slm slm;
    int wy = (win / win_cols) * 8 + strip * 2 - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    half8 x0[2], x1[2], s0[2], s1[2], e[2], f[2];
    read_ffn_c32(X, FfnSkip, skip_mode, wy, wx0, H, W, convert_half_rte(FfnCos[lane]), convert_half_rte(FfnCos[16 + lane]),
                 x0, x1, s0, s1);
    ffn_c32(x0, x1, s0, s1, W1, W2);
    window_c32(&slm, W_qkv, W_out, Bias, ResCos, QkvScale, strip, s0, s1, e, f);
    #pragma unroll
    for (int i = 0; i < 2; ++i) write_px8(Target, flags, 32, 0, wy + i, wx0, H, W, e[i], f[i]);
}

XVE_KERNEL xve_ffn_window_c32_pool(
    global half *X, global half *W1, global half *W2, global uchar *FfnSkip, global float *FfnCos,
    global half *W_qkv, global half *W_out, global half *SkipOut,
    global half *Bias, global float *ResCos, global float *QkvScale, global half *PoolOut,
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left, int skip_mode)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int strip = get_sub_group_id(), lane = get_sub_group_local_id();
    local head_slm slm;
    int wy = (win / win_cols) * 8 + strip * 2 - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    half8 x0[2], x1[2], s0[2], s1[2], e[2], f[2];
    read_ffn_c32(X, FfnSkip, skip_mode, wy, wx0, H, W, convert_half_rte(FfnCos[lane]), convert_half_rte(FfnCos[16 + lane]),
                 x0, x1, s0, s1);
    ffn_c32(x0, x1, s0, s1, W1, W2);
    window_c32(&slm, W_qkv, W_out, Bias, ResCos, QkvScale, strip, s0, s1, e, f);
    write_skip_pool(SkipOut, PoolOut, 32, 0, wy, wx0, H, W, e, f);
}

/* The pool projected to the next level's 64 channels in place of a pass of its own. */
XVE_KERNEL xve_ffn_window_c32_down(
    global half *X, global half *W1, global half *W2, global uchar *FfnSkip, global float *FfnCos,
    global half *W_qkv, global half *W_out, global half *SkipOut,
    global half *Bias, global float *ResCos, global float *QkvScale, global half *DownOut,
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left, int skip_mode, global half *W_down)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int strip = get_sub_group_id(), lane = get_sub_group_local_id();
    local head_slm slm;
    int wy = (win / win_cols) * 8 + strip * 2 - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    half8 x0[2], x1[2], s0[2], s1[2], e[2], f[2];
    read_ffn_c32(X, FfnSkip, skip_mode, wy, wx0, H, W, convert_half_rte(FfnCos[lane]), convert_half_rte(FfnCos[16 + lane]),
                 x0, x1, s0, s1);
    ffn_c32(x0, x1, s0, s1, W1, W2);
    window_c32(&slm, W_qkv, W_out, Bias, ResCos, QkvScale, strip, s0, s1, e, f);
    if (wy < 0 || wy >= H) return;
    #pragma unroll
    for (int i = 0; i < 2; ++i) store_px8(SkipOut, 32, 0, wy + i, wx0, W, xve_e4m3(e[i]), xve_e4m3(f[i]));
    half8 p = pool_pair(e, f);
    #pragma unroll
    for (int c = 0; c < 64; c += 32) {
        uint16 wa, wb;
        LOAD_W32(W_down, 128, 32, c, 0, wa);
        LOAD_W32(W_down, 128, 32, c, 16, wb);
        half4 a = DPAS_H4(p.hi, wb.lo, DPAS_H4(p.lo, wa.lo, (half4)(0.0h)));
        half4 b = DPAS_H4(p.hi, wb.hi, DPAS_H4(p.lo, wa.hi, (half4)(0.0h)));
        store_px4(DownOut, 64, c, wy / 2, wx0 / 2, W / 2, xve_e4m3((half8)(a, b)));
    }
}

/* Four pixels of a 2C-channel image times W_up: columns col..col+31 of the C outputs. */
inline void project_px4(global half *img, global half *W_up, int C, int col, int y, int x, int w, half4 *lo, half4 *hi) {
    half4 a = 0.0h, b = 0.0h;
    #pragma unroll
    for (int k = 0; k < 2 * C; k += 32) {
        ushort8 v;
        uint16 wa, wb;
        intel_sub_group_2d_block_read_16b_4r16x2c(img + (size_t)y * (size_t)w * (size_t)(2 * C), 4 * C, w, 4 * C,
                                                  (int2)(k, x), (ushort *)&v);
        LOAD_W32(W_up, 2 * C, 2 * C, col, k, wa);
        LOAD_W32(W_up, 2 * C, 2 * C, col, k + 16, wb);
        a = DPAS_H4(v.hi, wb.lo, DPAS_H4(v.lo, wa.lo, a));
        b = DPAS_H4(v.hi, wb.hi, DPAS_H4(v.lo, wa.hi, b));
    }
    *lo = a;
    *hi = b;
}

/* Half-size float input, each pixel four times, plus the encoder's skip times a factor a channel. */
XVE_KERNEL xve_upsample_ffn_window_c32(
    global float *Above, global uchar *EncSkip, global float *Factors,
    global half *W1, global half *W2, global float *FfnCos,
    global half *W_qkv, global half *W_out, global uchar *Target,
    global half *Bias, global float *ResCos, global float *QkvScale,
    int num_windows, int H, int W, int above_w, int win_cols, int pad_top, int pad_left,
    uint up_flags, uint flags)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int strip = get_sub_group_id(), lane = get_sub_group_local_id();
    local head_slm slm;
    int wy = (win / win_cols) * 8 + strip * 2 - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    half8 x0[2], x1[2], s0[2], s1[2], e[2], f[2];
    half fc0 = convert_half_rte(FfnCos[lane]), fc1 = convert_half_rte(FfnCos[16 + lane]);
    half g0 = convert_half_rte(Factors[lane]), g1 = convert_half_rte(Factors[16 + lane]);
    uint4 ua = (uint4)(0), ub = (uint4)(0);
    if (wy >= 0 && wy < H) {
        global float *row = Above + (size_t)(wy >> 1) * (size_t)above_w * 32u;
        intel_sub_group_2d_block_read_32b_4r16x1c(row, 128, W / 2, 128, (int2)(0, wx0 / 2), (uint *)&ua);
        intel_sub_group_2d_block_read_32b_4r16x1c(row, 128, W / 2, 128, (int2)(16, wx0 / 2), (uint *)&ub);
    }
    half4 up0 = convert_half4_rte(as_float4(ua)), up1 = convert_half4_rte(as_float4(ub));
    #pragma unroll
    for (int i = 0; i < 2; ++i) {
        half8 a, b;
        if (up_flags & 0x10000u) read_px8((global half *)EncSkip, 32, 0, wy + i, wx0, H, W, &a, &b);
        else read_px8_f32((global float *)EncSkip, wy + i, wx0, H, W, &a, &b);
        a = xve_merge_up(a, up0, g0, 1.0h);
        b = xve_merge_up(b, up1, g1, 1.0h);
        x0[i] = xve_e4m3(a);
        x1[i] = xve_e4m3(b);
        s0[i] = xve_mul_lanes(a, fc0);
        s1[i] = xve_mul_lanes(b, fc1);
    }
    ffn_c32(x0, x1, s0, s1, W1, W2);
    window_c32(&slm, W_qkv, W_out, Bias, ResCos, QkvScale, strip, s0, s1, e, f);
    #pragma unroll
    for (int i = 0; i < 2; ++i) write_px8(Target, flags, 32, 0, wy + i, wx0, H, W, e[i], f[i]);
}

/* The same with the projection from the level below: a 64-channel image of halves in, no float one between. */
XVE_KERNEL xve_project_up_ffn_window_c32(
    global half *Above, global uchar *EncSkip, global float *Factors,
    global half *W1, global half *W2, global float *FfnCos,
    global half *W_qkv, global half *W_out, global uchar *Target,
    global half *Bias, global float *ResCos, global float *QkvScale,
    int num_windows, int H, int W, int above_w, int win_cols, int pad_top, int pad_left,
    uint up_flags, uint flags, global half *W_up)
{
    int win = get_group_id(0);
    if (win >= num_windows) return;
    int strip = get_sub_group_id(), lane = get_sub_group_local_id();
    local head_slm slm;
    int wy = (win / win_cols) * 8 + strip * 2 - pad_top;
    int wx0 = (win % win_cols) * 8 - pad_left;
    half8 x0[2], x1[2], s0[2], s1[2], e[2], f[2];
    half fc0 = convert_half_rte(FfnCos[lane]), fc1 = convert_half_rte(FfnCos[16 + lane]);
    half g0 = convert_half_rte(Factors[lane]), g1 = convert_half_rte(Factors[16 + lane]);
    half4 up0 = 0.0h, up1 = 0.0h;
    if (wy >= 0 && wy < H) project_px4(Above, W_up, 32, 0, wy >> 1, wx0 / 2, above_w, &up0, &up1);
    #pragma unroll
    for (int i = 0; i < 2; ++i) {
        half8 a, b;
        if (up_flags & 0x10000u) read_px8((global half *)EncSkip, 32, 0, wy + i, wx0, H, W, &a, &b);
        else read_px8_f32((global float *)EncSkip, wy + i, wx0, H, W, &a, &b);
        a = xve_merge_up(a, up0, g0, 1.0h);
        b = xve_merge_up(b, up1, g1, 1.0h);
        x0[i] = xve_e4m3(a);
        x1[i] = xve_e4m3(b);
        s0[i] = xve_mul_lanes(a, fc0);
        s1[i] = xve_mul_lanes(b, fc1);
    }
    ffn_c32(x0, x1, s0, s1, W1, W2);
    window_c32(&slm, W_qkv, W_out, Bias, ResCos, QkvScale, strip, s0, s1, e, f);
    #pragma unroll
    for (int i = 0; i < 2; ++i) write_px8(Target, flags, 32, 0, wy + i, wx0, H, W, e[i], f[i]);
}

/* ============================================================================
 * 5. C = 64, 128 and 256: branched feed-forward with its mixing projection
 *    One subgroup a branch of 32 outputs, sixteen pixels in a row of M.
 * ============================================================================ */

/* s0/s1 = sixteen pixels of branch g's 32 outputs after both layers, from input tiles that X_TILES(C, k, x) loads
 * (channels k..k+31 of rows 0-7 and 8-15). Then the mix over every branch, with the input as residual. */
#define FFN_MIX_BODY(C_DIM, X_TILES) \
    global half *W1g = W1 + (size_t)g * (C_DIM) * 128u; \
    global half *W2g = W2 + (size_t)g * 128u * 32u; \
    half8 s0[2] = {0, 0}, s1[2] = {0, 0}; \
    _Pragma("unroll 1") \
    for (int hc = 0; hc < 128; hc += 64) { \
        half8 h[4][2] = {{0, 0}, {0, 0}, {0, 0}, {0, 0}}; \
        _Pragma("unroll") \
        for (int k = 0; k < (C_DIM); k += 32) { \
            ushort16 x[2]; \
            X_TILES(C_DIM, k, x); \
            _Pragma("unroll") \
            for (int p = 0; p < 2; ++p) { \
                uint16 wa, wb; \
                LOAD_W32(W1g, 256, (C_DIM), hc + p * 32, k, wa); \
                LOAD_W32(W1g, 256, (C_DIM), hc + p * 32, k + 16, wb); \
                h[p * 2][0]     = DPAS_H(x[0].lo, wa.lo, h[p * 2][0]); \
                h[p * 2][1]     = DPAS_H(x[1].lo, wa.lo, h[p * 2][1]); \
                h[p * 2 + 1][0] = DPAS_H(x[0].lo, wa.hi, h[p * 2 + 1][0]); \
                h[p * 2 + 1][1] = DPAS_H(x[1].lo, wa.hi, h[p * 2 + 1][1]); \
                h[p * 2][0]     = DPAS_H(x[0].hi, wb.lo, h[p * 2][0]); \
                h[p * 2][1]     = DPAS_H(x[1].hi, wb.lo, h[p * 2][1]); \
                h[p * 2 + 1][0] = DPAS_H(x[0].hi, wb.hi, h[p * 2 + 1][0]); \
                h[p * 2 + 1][1] = DPAS_H(x[1].hi, wb.hi, h[p * 2 + 1][1]); \
            } \
        } \
        _Pragma("unroll") \
        for (int p = 0; p < 4; ++p) { \
            uint16 wc; \
            LOAD_W32(W2g, 64, 128, 0, hc + p * 16, wc); \
            half8 a = xve_gate(h[p][0]), b = xve_gate(h[p][1]); \
            s0[0] = DPAS_H(a, wc.lo, s0[0]); \
            s0[1] = DPAS_H(b, wc.lo, s0[1]); \
            s1[0] = DPAS_H(a, wc.hi, s1[0]); \
            s1[1] = DPAS_H(b, wc.hi, s1[1]); \
        } \
    } \
    _Pragma("unroll") \
    for (int r = 0; r < 2; ++r) { \
        intel_sub_group_block_write_us8(&slm[g * 2][r][0][0], as_ushort8(xve_e4m3(s0[r]))); \
        intel_sub_group_block_write_us8(&slm[g * 2 + 1][r][0][0], as_ushort8(xve_e4m3(s1[r]))); \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    half c0 = convert_half_rte(Cos[col + lane]), c1 = convert_half_rte(Cos[col + 16 + lane]); \
    { \
        ushort16 x[2]; \
        X_TILES(C_DIM, col, x); \
        _Pragma("unroll") \
        for (int r = 0; r < 2; ++r) { \
            s0[r] = xve_mul_lanes(as_half8(x[r].lo), c0); \
            s1[r] = xve_mul_lanes(as_half8(x[r].hi), c1); \
        } \
    } \
    _Pragma("unroll") \
    for (int k16 = 0; k16 < (C_DIM) / 16; ++k16) { \
        uint16 wm; \
        LOAD_W32(W_mix, (C_DIM) * 2, (C_DIM), col, k16 * 16, wm); \
        ushort8 a = intel_sub_group_block_read_us8(&slm[k16][0][0][0]); \
        ushort8 b = intel_sub_group_block_read_us8(&slm[k16][1][0][0]); \
        s0[0] = DPAS_H(a, wm.lo, s0[0]); \
        s0[1] = DPAS_H(b, wm.lo, s0[1]); \
        s1[0] = DPAS_H(a, wm.hi, s1[0]); \
        s1[1] = DPAS_H(b, wm.hi, s1[1]); \
    }

#define DEFINE_XVE_FFN_MIX(NAME, C_DIM) \
XVE_KERNEL NAME( \
    global half *X, global half *W1, global half *W2, global half *W_mix, \
    global uchar *Out, global float *Cos, int M, uint flags) \
{ \
    int g = get_sub_group_id(), lane = get_sub_group_local_id(), col = g * 32; \
    int row0 = get_group_id(0) * 16; \
    local ushort slm[(C_DIM) / 16][2][8][16]; \
    FFN_MIX_BODY(C_DIM, ROWS_OF_M) \
    _Pragma("unroll") \
    for (int r = 0; r < 2; ++r) /* M pixels as one column of an image */ \
        write_px8(Out, flags, (C_DIM), col, 0, row0 + r * 8, 1, M, s0[r], s1[r]); \
}
#define ROWS_OF_M(C, k, x) do { \
    intel_sub_group_2d_block_read_16b_8r16x2c(X, (C) * 2, M, (C) * 2, (int2)((k), row0), (ushort *)&x[0]); \
    intel_sub_group_2d_block_read_16b_8r16x2c(X, (C) * 2, M, (C) * 2, (int2)((k), row0 + 8), (ushort *)&x[1]); \
} while (0)

/* The decoder's way in: eight by two pixels over four of the level below, projected, doubled and added to the
 * encoder's skip in the kernel. Each branch makes its 32 channels of the input and the rest read them here. */
#define DEFINE_XVE_UP_FFN_MIX(NAME, C_DIM) \
XVE_KERNEL NAME( \
    global half *Below, global half *W_up, global half *Skip, global float *Factors, \
    global half *W1, global half *W2, global half *W_mix, \
    global uchar *Out, global float *Cos, int H, int W, uint flags) \
{ \
    int g = get_sub_group_id(), lane = get_sub_group_local_id(), col = g * 32; \
    int at = get_group_id(0), wy = at / (W / 8) * 2, wx0 = at % (W / 8) * 8; \
    local ushort slm[(C_DIM) / 16][2][8][16]; \
    local ushort slm_x[(C_DIM) / 16][2][8][16]; \
    { \
        half4 up0, up1; \
        half f0 = convert_half_rte(Factors[col + lane]), f1 = convert_half_rte(Factors[col + 16 + lane]); \
        project_px4(Below, W_up, (C_DIM), col, wy / 2, wx0 / 2, W / 2, &up0, &up1); \
        _Pragma("unroll") \
        for (int r = 0; r < 2; ++r) { \
            half8 a, b; \
            read_px8(Skip, (C_DIM), col, wy + r, wx0, H, W, &a, &b); \
            intel_sub_group_block_write_us8(&slm_x[g * 2][r][0][0], as_ushort8(xve_e4m3(xve_merge_up(a, up0, f0, 1.0h)))); \
            intel_sub_group_block_write_us8(&slm_x[g * 2 + 1][r][0][0], as_ushort8(xve_e4m3(xve_merge_up(b, up1, f1, 1.0h)))); \
        } \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    FFN_MIX_BODY(C_DIM, TILES_IN_SLM) \
    _Pragma("unroll") \
    for (int r = 0; r < 2; ++r) write_px8(Out, flags, (C_DIM), col, wy + r, wx0, H, W, s0[r], s1[r]); \
}
#define TILES_IN_SLM(C, k, x) do { \
    x[0] = (ushort16)(intel_sub_group_block_read_us8(&slm_x[(k) / 16][0][0][0]), intel_sub_group_block_read_us8(&slm_x[(k) / 16 + 1][0][0][0])); \
    x[1] = (ushort16)(intel_sub_group_block_read_us8(&slm_x[(k) / 16][1][0][0]), intel_sub_group_block_read_us8(&slm_x[(k) / 16 + 1][1][0][0])); \
} while (0)

DEFINE_XVE_FFN_MIX(xve_ffn_mix_c64, 64)
DEFINE_XVE_FFN_MIX(xve_ffn_mix_c128, 128)
DEFINE_XVE_FFN_MIX(xve_ffn_mix_c256, 256)
DEFINE_XVE_UP_FFN_MIX(xve_up_ffn_mix_c64, 64)
DEFINE_XVE_UP_FFN_MIX(xve_up_ffn_mix_c128, 128)
DEFINE_XVE_UP_FFN_MIX(xve_up_ffn_mix_c256, 256)

/* ============================================================================
 * 6. C = 64, 128 and 256 window blocks: four subgroups a head
 * ============================================================================ */

/* V, K and Q run together over the input's channels, so no more than 32 of them sit in registers. */
#define WINDOW_WIDE_CORE(C_DIM, HEADS) \
    int win = get_group_id(0); \
    if (win >= num_windows) return; \
    int sg = get_sub_group_id(), lane = get_sub_group_local_id(); \
    int head = sg >> 2, strip = sg & 3; \
    local union { head_slm kv[HEADS]; ushort att[4][(HEADS) * 2][2][8][16]; } slm; \
    int wy = (win / win_cols) * 8 + strip * 2 - pad_top; \
    int wx0 = (win % win_cols) * 8 - pad_left; \
    int col = head * 32; \
    half8 a[2], b[2], q0[2], q1[2]; \
    { \
        half8 o[3][2][2] = {{{0, 0}, {0, 0}}, {{0, 0}, {0, 0}}, {{0, 0}, {0, 0}}}; /* Q K V, columns, rows */ \
        _Pragma("unroll") \
        for (int k = 0; k < (C_DIM); k += 32) { \
            half8 x0[2], x1[2]; \
            read_px8(Img, (C_DIM), k, wy, wx0, H, W, &x0[0], &x1[0]); \
            read_px8(Img, (C_DIM), k, wy + 1, wx0, H, W, &x0[1], &x1[1]); \
            _Pragma("unroll") \
            for (int p = 0; p < 3; ++p) { \
                uint16 wa, wb; \
                LOAD_W32(W_qkv, (C_DIM) * 6, (C_DIM), p * (C_DIM) + col, k, wa); \
                LOAD_W32(W_qkv, (C_DIM) * 6, (C_DIM), p * (C_DIM) + col, k + 16, wb); \
                o[p][0][0] = DPAS_H(x0[0], wa.lo, o[p][0][0]); \
                o[p][0][1] = DPAS_H(x0[1], wa.lo, o[p][0][1]); \
                o[p][1][0] = DPAS_H(x0[0], wa.hi, o[p][1][0]); \
                o[p][1][1] = DPAS_H(x0[1], wa.hi, o[p][1][1]); \
                o[p][0][0] = DPAS_H(x1[0], wb.lo, o[p][0][0]); \
                o[p][0][1] = DPAS_H(x1[1], wb.lo, o[p][0][1]); \
                o[p][1][0] = DPAS_H(x1[0], wb.hi, o[p][1][0]); \
                o[p][1][1] = DPAS_H(x1[1], wb.hi, o[p][1][1]); \
            } \
        } \
        store_v(&slm.kv[head], strip, o[2][0], o[2][1]); \
        normalize16(o[1][0], o[1][1], 1.0f); \
        store_k(&slm.kv[head], strip, o[1][0], o[1][1]); \
        q0[0] = o[0][0][0]; q0[1] = o[0][0][1]; q1[0] = o[0][1][0]; q1[1] = o[0][1][1]; \
        normalize16(q0, q1, QkvScale[head]); \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    attend16(&slm.kv[head], Bias + (size_t)head * 4096u, strip, q0, q1, a, b); \
    barrier(CLK_LOCAL_MEM_FENCE); /* the heads' results take K's and V's place */ \
    _Pragma("unroll") \
    for (int i = 0; i < 2; ++i) { \
        intel_sub_group_block_write_us8(&slm.att[strip][head * 2][i][0][0], as_ushort8(a[i])); \
        intel_sub_group_block_write_us8(&slm.att[strip][head * 2 + 1][i][0][0], as_ushort8(b[i])); \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    half rc0 = convert_half_rte(ResCos[col + lane]), rc1 = convert_half_rte(ResCos[col + 16 + lane]); \
    half8 e[2], f[2]; \
    _Pragma("unroll") \
    for (int i = 0; i < 2; ++i) { \
        half8 u, v; \
        read_px8(Img, (C_DIM), col, wy + i, wx0, H, W, &u, &v); \
        e[i] = xve_mul_lanes(u, rc0); \
        f[i] = xve_mul_lanes(v, rc1); \
    } \
    _Pragma("unroll") \
    for (int c16 = 0; c16 < (C_DIM) / 16; ++c16) { \
        uint16 wo; \
        LOAD_W32(W_out, (C_DIM) * 2, (C_DIM), col, c16 * 16, wo); \
        ushort8 u = intel_sub_group_block_read_us8(&slm.att[strip][c16][0][0][0]); \
        ushort8 v = intel_sub_group_block_read_us8(&slm.att[strip][c16][1][0][0]); \
        e[0] = DPAS_H(u, wo.lo, e[0]); \
        e[1] = DPAS_H(v, wo.lo, e[1]); \
        f[0] = DPAS_H(u, wo.hi, f[0]); \
        f[1] = DPAS_H(v, wo.hi, f[1]); \
    }

#define DEFINE_XVE_WINDOW(NAME, C_DIM, HEADS) \
XVE_KERNEL NAME( \
    global half *Img, global half *W_qkv, global half *W_out, global uchar *Target, \
    global half *Bias, global float *ResCos, global float *QkvScale, \
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left, uint flags) \
{ \
    WINDOW_WIDE_CORE(C_DIM, HEADS) \
    _Pragma("unroll") \
    for (int i = 0; i < 2; ++i) write_px8(Target, flags, (C_DIM), col, wy + i, wx0, H, W, e[i], f[i]); \
}

#define DEFINE_XVE_WINDOW_POOL(NAME, C_DIM, HEADS) \
XVE_KERNEL NAME( \
    global half *Img, global half *W_qkv, global half *W_out, global half *SkipOut, \
    global half *Bias, global float *ResCos, global float *QkvScale, global half *PoolOut, \
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left) \
{ \
    WINDOW_WIDE_CORE(C_DIM, HEADS) \
    write_skip_pool(SkipOut, PoolOut, (C_DIM), col, wy, wx0, H, W, e, f); \
}

DEFINE_XVE_WINDOW(xve_window_c64, 64, 2)
DEFINE_XVE_WINDOW(xve_window_c128, 128, 4)
DEFINE_XVE_WINDOW(xve_window_c256, 256, 8)
DEFINE_XVE_WINDOW_POOL(xve_window_c64_pool, 64, 2)
DEFINE_XVE_WINDOW_POOL(xve_window_c128_pool, 128, 4)

/* ============================================================================
 * 6b. Fused C = 64, 128 and 256 FFN + Mix + Window Block mega-kernels
 *     Keeps the FFN_MIX output in SLM instead of round-tripping through DRAM.
 *     4 strips x (C/32) heads per workgroup; shared union SLM:
 *       C=64:  8 SGs/WG (lws=128), 16 KB SLM
 *       C=128: 16 SGs/WG (lws=256), 32 KB SLM
 *       C=256: 32 SGs/WG (lws=512), 64 KB SLM
 * ============================================================================ */

#define XVE_MEGA_SLM_DECL(HEADS) \
    local union { \
        struct { \
            ushort x[4][(HEADS) * 2][2][8][16]; \
            ushort ffn[4][(HEADS) * 2][2][8][16]; \
        } s; \
        head_slm kv[HEADS]; \
        ushort att[4][(HEADS) * 2][2][8][16]; \
    } slm;

#define XVE_MEGA_BODY(C_DIM, HEADS) \
    { \
        global half *W1g = W1 + (size_t)head * (C_DIM) * 128u; \
        global half *W2g = W2 + (size_t)head * 128u * 32u; \
        half8 s0[2] = {0, 0}, s1[2] = {0, 0}; \
        _Pragma("unroll 1") \
        for (int hc = 0; hc < 128; hc += 64) { \
            half8 h[4][2] = {{0, 0}, {0, 0}, {0, 0}, {0, 0}}; \
            _Pragma("unroll") \
            for (int k = 0; k < (C_DIM); k += 32) { \
                ushort16 x[2]; \
                x[0] = (ushort16)(intel_sub_group_block_read_us8(&slm.s.x[strip][k / 16][0][0][0]), \
                                  intel_sub_group_block_read_us8(&slm.s.x[strip][k / 16 + 1][0][0][0])); \
                x[1] = (ushort16)(intel_sub_group_block_read_us8(&slm.s.x[strip][k / 16][1][0][0]), \
                                  intel_sub_group_block_read_us8(&slm.s.x[strip][k / 16 + 1][1][0][0])); \
                _Pragma("unroll") \
                for (int p = 0; p < 2; ++p) { \
                    uint16 wa, wb; \
                    LOAD_W32(W1g, 256, (C_DIM), hc + p * 32, k, wa); \
                    LOAD_W32(W1g, 256, (C_DIM), hc + p * 32, k + 16, wb); \
                    h[p * 2][0]     = DPAS_H(x[0].lo, wa.lo, h[p * 2][0]); \
                    h[p * 2][1]     = DPAS_H(x[1].lo, wa.lo, h[p * 2][1]); \
                    h[p * 2 + 1][0] = DPAS_H(x[0].lo, wa.hi, h[p * 2 + 1][0]); \
                    h[p * 2 + 1][1] = DPAS_H(x[1].lo, wa.hi, h[p * 2 + 1][1]); \
                    h[p * 2][0]     = DPAS_H(x[0].hi, wb.lo, h[p * 2][0]); \
                    h[p * 2][1]     = DPAS_H(x[1].hi, wb.lo, h[p * 2][1]); \
                    h[p * 2 + 1][0] = DPAS_H(x[0].hi, wb.hi, h[p * 2 + 1][0]); \
                    h[p * 2 + 1][1] = DPAS_H(x[1].hi, wb.hi, h[p * 2 + 1][1]); \
                } \
            } \
            _Pragma("unroll") \
            for (int p = 0; p < 4; ++p) { \
                uint16 wc; \
                LOAD_W32(W2g, 64, 128, 0, hc + p * 16, wc); \
                half8 a = xve_gate(h[p][0]), b = xve_gate(h[p][1]); \
                s0[0] = DPAS_H(a, wc.lo, s0[0]); \
                s0[1] = DPAS_H(b, wc.lo, s0[1]); \
                s1[0] = DPAS_H(a, wc.hi, s1[0]); \
                s1[1] = DPAS_H(b, wc.hi, s1[1]); \
            } \
        } \
        _Pragma("unroll") \
        for (int r = 0; r < 2; ++r) { \
            intel_sub_group_block_write_us8(&slm.s.ffn[strip][head * 2][r][0][0], as_ushort8(xve_e4m3(s0[r]))); \
            intel_sub_group_block_write_us8(&slm.s.ffn[strip][head * 2 + 1][r][0][0], as_ushort8(xve_e4m3(s1[r]))); \
        } \
        barrier(CLK_LOCAL_MEM_FENCE); \
        half fc0 = convert_half_rte(FfnCos[col + lane]), fc1 = convert_half_rte(FfnCos[col + 16 + lane]); \
        _Pragma("unroll") \
        for (int r = 0; r < 2; ++r) { \
            ushort8 xl = intel_sub_group_block_read_us8(&slm.s.x[strip][head * 2][r][0][0]); \
            ushort8 xh = intel_sub_group_block_read_us8(&slm.s.x[strip][head * 2 + 1][r][0][0]); \
            s0[r] = xve_mul_lanes(as_half8(xl), fc0); \
            s1[r] = xve_mul_lanes(as_half8(xh), fc1); \
        } \
        _Pragma("unroll") \
        for (int k16 = 0; k16 < (C_DIM) / 16; ++k16) { \
            uint16 wm; \
            LOAD_W32(W_mix, (C_DIM) * 2, (C_DIM), col, k16 * 16, wm); \
            ushort8 fa = intel_sub_group_block_read_us8(&slm.s.ffn[strip][k16][0][0][0]); \
            ushort8 fb = intel_sub_group_block_read_us8(&slm.s.ffn[strip][k16][1][0][0]); \
            s0[0] = DPAS_H(fa, wm.lo, s0[0]); \
            s0[1] = DPAS_H(fb, wm.lo, s0[1]); \
            s1[0] = DPAS_H(fa, wm.hi, s1[0]); \
            s1[1] = DPAS_H(fb, wm.hi, s1[1]); \
        } \
        _Pragma("unroll") \
        for (int r = 0; r < 2; ++r) { \
            intel_sub_group_block_write_us8(&slm.s.x[strip][head * 2][r][0][0], as_ushort8(xve_e4m3(s0[r]))); \
            intel_sub_group_block_write_us8(&slm.s.x[strip][head * 2 + 1][r][0][0], as_ushort8(xve_e4m3(s1[r]))); \
        } \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    half8 e[2], f[2], a[2], b[2], q0[2], q1[2]; \
    { \
        half8 o[3][2][2] = {{{0, 0}, {0, 0}}, {{0, 0}, {0, 0}}, {{0, 0}, {0, 0}}}; \
        _Pragma("unroll") \
        for (int k = 0; k < (C_DIM); k += 32) { \
            ushort8 x00 = intel_sub_group_block_read_us8(&slm.s.x[strip][k / 16][0][0][0]); \
            ushort8 x01 = intel_sub_group_block_read_us8(&slm.s.x[strip][k / 16][1][0][0]); \
            ushort8 x10 = intel_sub_group_block_read_us8(&slm.s.x[strip][k / 16 + 1][0][0][0]); \
            ushort8 x11 = intel_sub_group_block_read_us8(&slm.s.x[strip][k / 16 + 1][1][0][0]); \
            _Pragma("unroll") \
            for (int p = 0; p < 3; ++p) { \
                uint16 wa, wb; \
                LOAD_W32(W_qkv, (C_DIM) * 6, (C_DIM), p * (C_DIM) + col, k, wa); \
                LOAD_W32(W_qkv, (C_DIM) * 6, (C_DIM), p * (C_DIM) + col, k + 16, wb); \
                o[p][0][0] = DPAS_H(x00, wa.lo, o[p][0][0]); \
                o[p][0][1] = DPAS_H(x01, wa.lo, o[p][0][1]); \
                o[p][1][0] = DPAS_H(x00, wa.hi, o[p][1][0]); \
                o[p][1][1] = DPAS_H(x01, wa.hi, o[p][1][1]); \
                o[p][0][0] = DPAS_H(x10, wb.lo, o[p][0][0]); \
                o[p][0][1] = DPAS_H(x11, wb.lo, o[p][0][1]); \
                o[p][1][0] = DPAS_H(x10, wb.hi, o[p][1][0]); \
                o[p][1][1] = DPAS_H(x11, wb.hi, o[p][1][1]); \
            } \
        } \
        half rc0 = convert_half_rte(ResCos[col + lane]), rc1 = convert_half_rte(ResCos[col + 16 + lane]); \
        _Pragma("unroll") \
        for (int i = 0; i < 2; ++i) { \
            ushort8 xl = intel_sub_group_block_read_us8(&slm.s.x[strip][head * 2][i][0][0]); \
            ushort8 xh = intel_sub_group_block_read_us8(&slm.s.x[strip][head * 2 + 1][i][0][0]); \
            e[i] = xve_mul_lanes(as_half8(xl), rc0); \
            f[i] = xve_mul_lanes(as_half8(xh), rc1); \
        } \
        barrier(CLK_LOCAL_MEM_FENCE); \
        store_v(&slm.kv[head], strip, o[2][0], o[2][1]); \
        normalize16(o[1][0], o[1][1], 1.0f); \
        store_k(&slm.kv[head], strip, o[1][0], o[1][1]); \
        q0[0] = o[0][0][0]; q0[1] = o[0][0][1]; q1[0] = o[0][1][0]; q1[1] = o[0][1][1]; \
        normalize16(q0, q1, QkvScale[head]); \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    attend16(&slm.kv[head], Bias + (size_t)head * 4096u, strip, q0, q1, a, b); \
    barrier(CLK_LOCAL_MEM_FENCE); \
    _Pragma("unroll") \
    for (int i = 0; i < 2; ++i) { \
        intel_sub_group_block_write_us8(&slm.att[strip][head * 2][i][0][0], as_ushort8(a[i])); \
        intel_sub_group_block_write_us8(&slm.att[strip][head * 2 + 1][i][0][0], as_ushort8(b[i])); \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    _Pragma("unroll") \
    for (int c16 = 0; c16 < (C_DIM) / 16; ++c16) { \
        uint16 wo; \
        LOAD_W32(W_out, (C_DIM) * 2, (C_DIM), col, c16 * 16, wo); \
        ushort8 u = intel_sub_group_block_read_us8(&slm.att[strip][c16][0][0][0]); \
        ushort8 v = intel_sub_group_block_read_us8(&slm.att[strip][c16][1][0][0]); \
        e[0] = DPAS_H(u, wo.lo, e[0]); \
        e[1] = DPAS_H(v, wo.lo, e[1]); \
        f[0] = DPAS_H(u, wo.hi, f[0]); \
        f[1] = DPAS_H(v, wo.hi, f[1]); \
    }

#define DEFINE_XVE_MEGA(NAME, C_DIM, HEADS) \
XVE_KERNEL NAME( \
    global half *X, global half *W1, global half *W2, global half *W_mix, global float *FfnCos, \
    global half *W_qkv, global half *W_out, global uchar *Target, \
    global half *Bias, global float *ResCos, global float *QkvScale, \
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left, uint flags) \
{ \
    int win = get_group_id(0); \
    if (win >= num_windows) return; \
    int sg = get_sub_group_id(), lane = get_sub_group_local_id(); \
    int head = sg >> 2, strip = sg & 3, col = head * 32; \
    int wy = (win / win_cols) * 8 + strip * 2 - pad_top; \
    int wx0 = (win % win_cols) * 8 - pad_left; \
    XVE_MEGA_SLM_DECL(HEADS) \
    _Pragma("unroll") \
    for (int i = 0; i < 2; ++i) { \
        half8 xl, xh; \
        read_px8(X, (C_DIM), col, wy + i, wx0, H, W, &xl, &xh); \
        intel_sub_group_block_write_us8(&slm.s.x[strip][head * 2][i][0][0], as_ushort8(xl)); \
        intel_sub_group_block_write_us8(&slm.s.x[strip][head * 2 + 1][i][0][0], as_ushort8(xh)); \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    XVE_MEGA_BODY(C_DIM, HEADS) \
    _Pragma("unroll") \
    for (int i = 0; i < 2; ++i) write_px8(Target, flags, (C_DIM), col, wy + i, wx0, H, W, e[i], f[i]); \
}

#define DEFINE_XVE_MEGA_POOL(NAME, C_DIM, HEADS) \
XVE_KERNEL NAME( \
    global half *X, global half *W1, global half *W2, global half *W_mix, global float *FfnCos, \
    global half *W_qkv, global half *W_out, global half *SkipOut, \
    global half *Bias, global float *ResCos, global float *QkvScale, global half *PoolOut, \
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left) \
{ \
    int win = get_group_id(0); \
    if (win >= num_windows) return; \
    int sg = get_sub_group_id(), lane = get_sub_group_local_id(); \
    int head = sg >> 2, strip = sg & 3, col = head * 32; \
    int wy = (win / win_cols) * 8 + strip * 2 - pad_top; \
    int wx0 = (win % win_cols) * 8 - pad_left; \
    XVE_MEGA_SLM_DECL(HEADS) \
    _Pragma("unroll") \
    for (int i = 0; i < 2; ++i) { \
        half8 xl, xh; \
        read_px8(X, (C_DIM), col, wy + i, wx0, H, W, &xl, &xh); \
        intel_sub_group_block_write_us8(&slm.s.x[strip][head * 2][i][0][0], as_ushort8(xl)); \
        intel_sub_group_block_write_us8(&slm.s.x[strip][head * 2 + 1][i][0][0], as_ushort8(xh)); \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    XVE_MEGA_BODY(C_DIM, HEADS) \
    write_skip_pool(SkipOut, PoolOut, (C_DIM), col, wy, wx0, H, W, e, f); \
}

#define DEFINE_XVE_UP_MEGA(NAME, C_DIM, HEADS) \
XVE_KERNEL NAME( \
    global half *Below, global half *W_up, global half *Skip, global float *Factors, \
    global half *W1, global half *W2, global half *W_mix, global float *FfnCos, \
    global half *W_qkv, global half *W_out, global uchar *Target, \
    global half *Bias, global float *ResCos, global float *QkvScale, \
    int num_windows, int H, int W, int win_cols, int pad_top, int pad_left, uint flags) \
{ \
    int win = get_group_id(0); \
    if (win >= num_windows) return; \
    int sg = get_sub_group_id(), lane = get_sub_group_local_id(); \
    int head = sg >> 2, strip = sg & 3, col = head * 32; \
    int wy = (win / win_cols) * 8 + strip * 2 - pad_top; \
    int wx0 = (win % win_cols) * 8 - pad_left; \
    XVE_MEGA_SLM_DECL(HEADS) \
    { \
        half4 up0 = 0.0h, up1 = 0.0h; \
        half g0 = convert_half_rte(Factors[col + lane]), g1 = convert_half_rte(Factors[col + 16 + lane]); \
        if (wy >= 0 && wy < H) project_px4(Below, W_up, (C_DIM), col, wy >> 1, wx0 / 2, W / 2, &up0, &up1); \
        _Pragma("unroll") \
        for (int i = 0; i < 2; ++i) { \
            half8 xl, xh; \
            read_px8(Skip, (C_DIM), col, wy + i, wx0, H, W, &xl, &xh); \
            intel_sub_group_block_write_us8(&slm.s.x[strip][head * 2][i][0][0], \
                                            as_ushort8(xve_e4m3(xve_merge_up(xl, up0, g0, 1.0h)))); \
            intel_sub_group_block_write_us8(&slm.s.x[strip][head * 2 + 1][i][0][0], \
                                            as_ushort8(xve_e4m3(xve_merge_up(xh, up1, g1, 1.0h)))); \
        } \
    } \
    barrier(CLK_LOCAL_MEM_FENCE); \
    XVE_MEGA_BODY(C_DIM, HEADS) \
    _Pragma("unroll") \
    for (int i = 0; i < 2; ++i) write_px8(Target, flags, (C_DIM), col, wy + i, wx0, H, W, e[i], f[i]); \
}

DEFINE_XVE_MEGA(xve_mega_c64, 64, 2)
DEFINE_XVE_MEGA(xve_mega_c128, 128, 4)
DEFINE_XVE_MEGA(xve_mega_c256, 256, 8)
DEFINE_XVE_MEGA_POOL(xve_mega_c64_pool, 64, 2)
DEFINE_XVE_MEGA_POOL(xve_mega_c128_pool, 128, 4)
DEFINE_XVE_UP_MEGA(xve_up_mega_c64, 64, 2)
DEFINE_XVE_UP_MEGA(xve_up_mega_c128, 128, 4)
DEFINE_XVE_UP_MEGA(xve_up_mega_c256, 256, 8)

/* ============================================================================
 * 7. 16-row 8-bit Attention Kernels (4 SGs/WG = 64 rows, 2x SLM K/V reuse,
 *    32-lane vISA softmax weight, DPAS_H P*V, full cache-line m8k32v1 stores)
 * ============================================================================ */

#define VIT_ROOT 5.65625f

/* ViT softmax weight: clamp(logit * 0.08953857421875 + 1.708984375, 1.439453125, 1.9775390625),
 * shifted into the FP16 exponent/mantissa form used by vit_weight_h8. */
inline half8 xve_vit_weight(half8 logit) {
    half8 y;
#define L1(i) "mad.sat (M1_NM, 32) %0(" i ",0)<1> %1(" i ",0)<1;1,0> 0x3153:hf 0x3802:hf\n"
#define L2(i) "mad (M1_NM, 32) %0(" i ",0)<1> %0(" i ",0)<1;1,0> 0x384e:hf 0x3dc2:hf\n"
    __asm__(R4(L1) R4(L2) : "=rw"(y) : "rw"(logit));
#undef L1
#undef L2
    ushort8 u = as_ushort8(y), v;
#define L1(i) "shl (M1_NM, 32) %0(" i ",0)<1> %1(" i ",0)<1;1,0> 4:uw\n"
#define L2(i) "add (M1_NM, 32) %0(" i ",0)<1> %0(" i ",0)<1;1,0> 0x4000:uw\n"
    __asm__(R4(L1) R4(L2) : "=rw"(v) : "rw"(u));
#undef L1
#undef L2
    return as_half8(v);
}

inline uint4 xve_unpack_e4m3_vnni4(ushort4 raw) {
    uint4 r = convert_uint4(raw);
    uint4 x = ((r & 0x00FFu) << 7) | ((r & 0xFF00u) << 15);
    return x + (x & 0x40004000u);
}

inline void xve_store_keys_i8(local uint keys[4][8][16], short8 k_s, int sub8, uint lane) {
    uint4 p = as_uint4(k_s), n;
    #pragma unroll
    for (int i = 0; i < 4; ++i)
        n[i] = sub_group_shuffle_xor(p[i], 1u);
    if ((lane & 1u) == 0u) {
        ushort16 pair = (ushort16)(as_ushort8(k_s), as_ushort8(n));
        vstore8(as_uint8(pair.s08192a3b4c5d6e7f), sub8 & 1, &keys[sub8 >> 1][lane >> 1][0]);
    }
}

XVE_KERNEL xve_global_attention_8b(
    global ushort *Q_i8, global ushort *K_i8, global ushort *V_e4,
    global float *Scale, global half *Out,
    int rows, int tokens, int heads)
{
    int head = get_group_id(1);
    int sg = get_sub_group_id();
    uint lane = (uint)get_sub_group_local_id();
    int row0 = get_group_id(0) * 64 + sg * 16;
    bool busy0 = (row0 < rows);
    bool busy1 = (row0 + 8 < rows);
    local uint slm_K[4][8][16];
    local uint slm_V[2][32][16];

    size_t plane_i8 = (size_t)head * (size_t)rows * 16u;
    short8 qa0 = (short8)(0), qa1 = (short8)(0);
    if (busy0) {
        ushort8 qu;
        intel_sub_group_2d_block_read_16b_8r16x1c(Q_i8 + plane_i8, 32, rows, 32, (int2)(0, row0), (ushort *)&qu);
        qa0 = as_short8(qu);
    }
    if (busy1) {
        ushort8 qu;
        intel_sub_group_2d_block_read_16b_8r16x1c(Q_i8 + plane_i8, 32, rows, 32, (int2)(0, row0 + 8), (ushort *)&qu);
        qa1 = as_short8(qu);
    }

    float qk_sc = Scale[head] * (VIT_ROOT / 16129.0f);
    int blocks = (rows + 63) / 64;
    float total_f = 0.0f;
    half8 c00 = 0.0h, c01 = 0.0h, c10 = 0.0h, c11 = 0.0h;

    for (int blk = 0; blk < blocks; ++blk) {
        int first = blk * 64;
        barrier(CLK_LOCAL_MEM_FENCE);
        #pragma unroll
        for (int r = 0; r < 2; ++r) {
            int s8 = sg * 2 + r;
            int kr = first + s8 * 8;
            ushort8 ku = (ushort8)(0);
            ushort4 v0 = (ushort4)(0), v1 = (ushort4)(0);
            if (kr < rows) {
                intel_sub_group_2d_block_read_16b_8r16x1c(K_i8 + plane_i8, 32, rows, 32, (int2)(0, kr), (ushort *)&ku);
                intel_sub_group_2d_block_read_16b_4r16x1c(V_e4 + plane_i8, 64, rows >> 1, 64, (int2)(0,  kr >> 1), (ushort *)&v0);
                intel_sub_group_2d_block_read_16b_4r16x1c(V_e4 + plane_i8, 64, rows >> 1, 64, (int2)(16, kr >> 1), (ushort *)&v1);
            }
            xve_store_keys_i8(slm_K, as_short8(ku), s8, lane);
            intel_sub_group_block_write4(&slm_V[0][s8 * 4][0], xve_unpack_e4m3_vnni4(v0));
            intel_sub_group_block_write4(&slm_V[1][s8 * 4][0], xve_unpack_e4m3_vnni4(v1));
        }
        barrier(CLK_LOCAL_MEM_FENCE);
        if (!busy0) continue;

        half8 t0 = 0.0h, t1 = 0.0h;
        if (first + 64 <= tokens) {
            #pragma unroll
            for (int chunk = 0; chunk < 4; ++chunk) {
                uint8 kt = intel_sub_group_block_read8(&slm_K[chunk][0][0]);
                uint8 vb0 = intel_sub_group_block_read8(&slm_V[0][chunk * 8][0]);
                uint8 vb1 = intel_sub_group_block_read8(&slm_V[1][chunk * 8][0]);
                int8 d0 = intel_sub_group_i8_i8_matrix_mad_k32(qa0, as_int8(kt), (int8)0);
                int8 d1 = intel_sub_group_i8_i8_matrix_mad_k32(qa1, as_int8(kt), (int8)0);
                half8 w0 = xve_vit_weight(convert_half8_rte(convert_float8(d0) * qk_sc));
                half8 w1 = xve_vit_weight(convert_half8_rte(convert_float8(d1) * qk_sc));
                t0 = chunk ? xve_add(t0, w0) : w0;
                t1 = chunk ? xve_add(t1, w1) : w1;
                c00 = DPAS_H(w0, vb0, c00);
                c01 = DPAS_H(w0, vb1, c01);
                c10 = DPAS_H(w1, vb0, c10);
                c11 = DPAS_H(w1, vb1, c11);
            }
        } else {
            #pragma unroll
            for (int chunk = 0; chunk < 4; ++chunk) {
                int start = first + chunk * 16;
                int key_id = start + (int)lane;
                half8 w0 = (half8)(0.0h), w1 = (half8)(0.0h);
                if (start < rows) {
                    uint8 kt = intel_sub_group_block_read8(&slm_K[chunk][0][0]);
                    uint8 vb0 = intel_sub_group_block_read8(&slm_V[0][chunk * 8][0]);
                    uint8 vb1 = intel_sub_group_block_read8(&slm_V[1][chunk * 8][0]);
                    int8 d0 = intel_sub_group_i8_i8_matrix_mad_k32(qa0, as_int8(kt), (int8)0);
                    int8 d1 = intel_sub_group_i8_i8_matrix_mad_k32(qa1, as_int8(kt), (int8)0);
                    w0 = (key_id < tokens) ? xve_vit_weight(convert_half8_rte(convert_float8(d0) * qk_sc)) : (half8)(0.0h);
                    w1 = (key_id < tokens) ? xve_vit_weight(convert_half8_rte(convert_float8(d1) * qk_sc)) : (half8)(0.0h);
                    t0 = chunk ? xve_add(t0, w0) : w0;
                    t1 = chunk ? xve_add(t1, w1) : w1;
                    c00 = DPAS_H(w0, vb0, c00);
                    c01 = DPAS_H(w0, vb1, c01);
                    c10 = DPAS_H(w1, vb0, c10);
                    c11 = DPAS_H(w1, vb1, c11);
                }
            }
        }
        total_f += xve_row_sums(t0, t1);
    }
    if (!busy0) return;

    half n = convert_half_rte(native_recip(total_f) * 16.0f);
    xve_mul_rows_lo(&c00, &c01, n);
    xve_mul_rows_hi(&c10, &c11, n);
    c00 *= (half8)(16.0h); c01 *= (half8)(16.0h);
    c10 *= (half8)(16.0h); c11 *= (half8)(16.0h);
    store_px8(Out, heads * 32, head * 32, 0, row0, rows, c00, c01);
    if (busy1)
        store_px8(Out, heads * 32, head * 32, 0, row0 + 8, rows, c10, c11);
}
