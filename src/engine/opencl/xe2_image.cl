/*
 * xe2_image.cl — Bit-exact OpenCL ports of image_preprocess.comp, image_compose.comp,
 * image_stats.comp, image_history.comp, plus cl_write_stamp for D3D12 release stamps.
 *
 * Keeps FP_CONTRACT OFF and exact float64/bit-math helpers so output matches the CPU
 * reference and Vulkan image shaders bit-for-bit.
 */
#pragma OPENCL EXTENSION cl_khr_fp16 : enable
#pragma OPENCL EXTENSION cl_khr_fp64 : enable
#pragma OPENCL EXTENSION cl_khr_subgroups : enable
#pragma OPENCL FP_CONTRACT OFF

inline float unit_f(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

inline float clamp_to(float value, float lower, float upper) {
    value = value < lower ? lower : value;
    return value > upper ? upper : value;
}

inline float divide_exact(float a, float b) {
    float q = a / b;
    float err = fma(-q, b, a);
    return q + err / b;
}

inline float half_round_exact(float x) {
    return convert_float(sub_group_shuffle(convert_half_rte(x), get_sub_group_local_id()));
}

inline uint pack_half2(float a, float b) {
    ushort ha = as_ushort(convert_half_rte(a));
    ushort hb = as_ushort(convert_half_rte(b));
    return (uint)ha | ((uint)hb << 16u);
}

inline float2 unpack_half2(uint u) {
    half ha = as_half((ushort)(u & 0xffffu));
    half hb = as_half((ushort)(u >> 16u));
    return (float2)(convert_float(ha), convert_float(hb));
}

inline float decoded_byte(uint value) {
    if (value == 0u) return 0.0f;
    uint highest = 31u - (uint)clz(value);
    uint repeated = value * 0x01010101u;
    uint mantissa = (repeated >> (highest + 1u)) + ((repeated >> highest) & 1u);
    return as_float(((highest + 119u) << 23u) + (mantissa - 0x800000u));
}

inline float decoded_ten(uint value) {
    if (value == 0u) return 0.0f;
    uint highest = 31u - (uint)clz(value);
    ulong repeated = ((ulong)value << 30u) | ((ulong)value << 20u) |
                     ((ulong)value << 10u) | (ulong)value;
    uint mantissa = (uint)(repeated >> (7u + highest)) + (uint)((repeated >> (6u + highest)) & 1ul);
    return as_float(((highest + 117u) << 23u) + (mantissa - 0x800000u));
}

inline float trunc_half(float v) {
    uint bits = as_uint(v);
    float kept = as_float(bits & 0xffffe000u);
    float small = floor(fabs(v) * 16777216.0f) * (1.0f / 16777216.0f);
    small = v < 0.0f ? -small : small;
    return (bits & 0x7fffffffu) >= 0x38800000u ? kept : small;
}

inline bool interface_marked(global const uint *mask, uint index) {
    uint word = mask[4u + (index >> 2u)];
    return ((word >> ((index & 3u) * 8u)) & 255u) > 127u;
}

inline bool interface_held(global const uint *mask, uint frame_width, uint frame_height,
                           uint x, uint y) {
    uint marked = 0u;
    for (int dy = -3; dy <= 3; ++dy) {
        int row = (int)y + dy;
        if (row < 0 || row >= (int)frame_height) continue;
        for (int dx = -3; dx <= 3; ++dx) {
            int col = (int)x + dx;
            if (col < 0 || col >= (int)frame_width) continue;
            if (interface_marked(mask, (uint)row * frame_width + (uint)col)) marked++;
        }
    }
    return 4u * marked >= 147u;
}

/* ============================================================================
 * History sampling helpers (history_sample.glsl)
 * ========================================================================== */

inline void catmull(float normalized, uint dimension,
                    float *outer0, float *middle, float *outer3,
                    float *w0, float *w3, float *g) {
    float pixel = normalized * (float)dimension - 0.5f;
    float base_index = floor(pixel);
    float t = clamp_to(pixel - base_index, 0.0f, 1.0f);
    float square = t * t;
    float cube = square * t;
    float w1 = 1.0f - 2.5f * square + 1.5f * cube;
    float w2 = 0.5f * t + 2.0f * square - 1.5f * cube;
    float first = -0.5f * t + square - 0.5f * cube;
    float last = -0.5f * square + 0.5f * cube;
    float gain = w1 + w2;
    *w0 = first;
    *w3 = last;
    *g = gain;
    float base = base_index + 0.5f;
    float lower = 0.5f, upper = (float)dimension - 0.5f;
    float before = base - 1.0f;
    float inside = base + divide_exact(w2, gain);
    float after = base + 2.0f;
    *outer0 = clamp_to(before, lower, upper);
    *middle = clamp_to(inside, lower, upper);
    *outer3 = clamp_to(after, lower, upper);
}

inline float3 linear_tap(global const float *image, uint height, uint width, float x, float y) {
    float px = x - 0.5f;
    float py = y - 0.5f;
    float fx = floor(px), fy = floor(py);
    int x0 = fx < 0.0f ? 0 : (fx > (float)(width - 1u) ? (int)(width - 1u) : (int)fx);
    int y0 = fy < 0.0f ? 0 : (fy > (float)(height - 1u) ? (int)(height - 1u) : (int)fy);
    int x1 = x0 + 1 < (int)width ? x0 + 1 : (int)width - 1;
    int y1 = y0 + 1 < (int)height ? y0 + 1 : (int)height - 1;
    float tx = clamp_to(px - (float)x0, 0.0f, 1.0f);
    float ty = clamp_to(py - (float)y0, 0.0f, 1.0f);
    float r[3];
    for (uint c = 0u; c < 3u; ++c) {
        float top = image[((uint)y0 * width + (uint)x0) * 3u + c] * (1.0f - tx)
                  + image[((uint)y0 * width + (uint)x1) * 3u + c] * tx;
        float bot = image[((uint)y1 * width + (uint)x0) * 3u + c] * (1.0f - tx)
                  + image[((uint)y1 * width + (uint)x1) * 3u + c] * tx;
        r[c] = top * (1.0f - ty) + bot * ty;
    }
    return (float3)(r[0], r[1], r[2]);
}

inline float3 history_sample(global const float *image, uint height, uint width, float u, float v) {
    float xo0, xm, xo3, xw0, xw3, xg, yo0, ym, yo3, yw0, yw3, yg;
    catmull(u, width, &xo0, &xm, &xo3, &xw0, &xw3, &xg);
    catmull(v, height, &yo0, &ym, &yo3, &yw0, &yw3, &yg);
    float k0 = xw0 * yg;
    float k1 = xg * yw0;
    float k2 = xg * yg;
    float k3 = xg * yw3;
    float k4 = xw3 * yg;
    float3 t0 = linear_tap(image, height, width, xo0, ym);
    float3 t1 = linear_tap(image, height, width, xm, yo0);
    float3 t2 = linear_tap(image, height, width, xm, ym);
    float3 t3 = linear_tap(image, height, width, xm, yo3);
    float3 t4 = linear_tap(image, height, width, xo3, ym);
    float sum = 0.0f;
    sum = sum + k0;
    sum = sum + k1;
    sum = sum + k2;
    sum = sum + k3;
    sum = sum + k4;
    float r0 = 0.0f, r1 = 0.0f, r2 = 0.0f;
    r0 = r0 + k0 * t0.x; r0 = r0 + k1 * t1.x; r0 = r0 + k2 * t2.x; r0 = r0 + k3 * t3.x; r0 = r0 + k4 * t4.x;
    r1 = r1 + k0 * t0.y; r1 = r1 + k1 * t1.y; r1 = r1 + k2 * t2.y; r1 = r1 + k3 * t3.y; r1 = r1 + k4 * t4.y;
    r2 = r2 + k0 * t0.z; r2 = r2 + k1 * t1.z; r2 = r2 + k2 * t2.z; r2 = r2 + k3 * t3.z; r2 = r2 + k4 * t4.z;
    return (float3)(divide_exact(r0, sum), divide_exact(r1, sum), divide_exact(r2, sum));
}

inline float apart(float3 a, float3 b) {
    float3 step = fabs(a - b);
    return fmax(fmax(step.x, step.y), step.z);
}

inline bool moved_to(global const float *motion, uint frame_width, uint left, uint top,
                     uint mx, uint my, uint x, uint y, uint width, uint height,
                     uint active_width, uint active_height,
                     float *u_out, float *v_out) {
    uint at = 2u * ((my + top) * frame_width + mx + left);
    float dx = motion[at], dy = motion[at + 1u];
    bool known = !isnan(dx) && !isinf(dx) && !isnan(dy) && !isinf(dy);
    float u = divide_exact((float)x + 0.5f, (float)width);
    float v = divide_exact((float)y + 0.5f, (float)height);
    if (known) {
        u = u + divide_exact(dx, (float)active_width);
        v = v + divide_exact(dy, (float)active_height);
    }
    *u_out = u;
    *v_out = v;
    return known;
}

/* ============================================================================
 * 1. cl_image_preprocess (image_preprocess.comp)
 * ========================================================================== */

inline float3 prep_source_rgb(global const uint *raw_u32, uint source_w, uint left, uint top,
                              uint flags, uint y, uint x) {
    if ((flags & 4u) != 0u) {
        global const float *src = (global const float *)raw_u32;
        uint base = ((top + y) * source_w + left + x) * 3u;
        return (float3)(src[base], src[base + 1u], src[base + 2u]);
    }
    uint word = raw_u32[(top + y) * source_w + left + x];
    if ((flags & 16u) != 0u) {
        return (float3)(decoded_ten(word & 1023u),
                        decoded_ten((word >> 10u) & 1023u),
                        decoded_ten((word >> 20u) & 1023u));
    }
    float b0 = decoded_byte(word & 255u);
    float b1 = decoded_byte((word >> 8u) & 255u);
    float b2 = decoded_byte((word >> 16u) & 255u);
    return ((flags & 1u) != 0u) ? (float3)(b2, b1, b0) : (float3)(b0, b1, b2);
}

inline float3 bilinear_mix(float3 s0, float3 s1, float other, float weight) {
    float a0 = s0.x * other, b0 = s1.x * weight, r0 = a0 + b0;
    float a1 = s0.y * other, b1 = s1.y * weight, r1 = a1 + b1;
    float a2 = s0.z * other, b2 = s1.z * weight, r2 = a2 + b2;
    return (float3)(r0, r1, r2);
}

inline float3 prep_inner_rgb(global const uint *raw_u32, uint source_w, uint left, uint top,
                             uint active_w, uint active_h, uint inner_w, uint inner_h,
                             uint flags, float ratio_y, float ratio_x, uint y, uint x) {
    if (active_h == inner_h && active_w == inner_w)
        return prep_source_rgb(raw_u32, source_w, left, top, flags, y, x);
    if (active_h > inner_h && active_w > inner_w &&
        (active_h % inner_h) == 0u && (active_w % inner_w) == 0u) {
        uint fy = active_h / inner_h, fx = active_w / inner_w;
        float3 first = prep_source_rgb(raw_u32, source_w, left, top, flags, y * fy, x * fx);
        float t0 = first.x, t1 = first.y, t2 = first.z;
        for (uint dy = 0u; dy < fy; ++dy) {
            for (uint dx = 0u; dx < fx; ++dx) {
                if (dy != 0u || dx != 0u) {
                    float3 s = prep_source_rgb(raw_u32, source_w, left, top, flags,
                                               y * fy + dy, x * fx + dx);
                    t0 = t0 + s.x;
                    t1 = t1 + s.y;
                    t2 = t2 + s.z;
                }
            }
        }
        float cnt = (float)(fy * fx);
        return (float3)(divide_exact(t0, cnt), divide_exact(t1, cnt), divide_exact(t2, cnt));
    }
    uint y_low = y, y_high = y;
    float y_weight = 0.0f, y_other = 1.0f;
    bool scale_y = (active_h != inner_h);
    if (scale_y) {
        float centre = ((float)y + 0.5f) * ratio_y - 0.5f;
        y_low = (uint)clamp_to(floor(centre), 0.0f, (float)(active_h - 1u));
        y_high = min(y_low + 1u, active_h - 1u);
        y_weight = clamp_to(centre - (float)y_low, 0.0f, 1.0f);
        y_other = 1.0f - y_weight;
    }
    if (active_w == inner_w) {
        return scale_y
            ? bilinear_mix(prep_source_rgb(raw_u32, source_w, left, top, flags, y_low, x),
                           prep_source_rgb(raw_u32, source_w, left, top, flags, y_high, x),
                           y_other, y_weight)
            : prep_source_rgb(raw_u32, source_w, left, top, flags, y, x);
    }
    float centre_x = ((float)x + 0.5f) * ratio_x - 0.5f;
    uint x_low = (uint)clamp_to(floor(centre_x), 0.0f, (float)(active_w - 1u));
    uint x_high = min(x_low + 1u, active_w - 1u);
    float x_weight = clamp_to(centre_x - (float)x_low, 0.0f, 1.0f);
    float x_other = 1.0f - x_weight;
    float3 r_low = scale_y
        ? bilinear_mix(prep_source_rgb(raw_u32, source_w, left, top, flags, y_low, x_low),
                       prep_source_rgb(raw_u32, source_w, left, top, flags, y_high, x_low),
                       y_other, y_weight)
        : prep_source_rgb(raw_u32, source_w, left, top, flags, y, x_low);
    float3 r_high = scale_y
        ? bilinear_mix(prep_source_rgb(raw_u32, source_w, left, top, flags, y_low, x_high),
                       prep_source_rgb(raw_u32, source_w, left, top, flags, y_high, x_high),
                       y_other, y_weight)
        : prep_source_rgb(raw_u32, source_w, left, top, flags, y, x_high);
    return bilinear_mix(r_low, r_high, x_other, x_weight);
}

inline uint source_index(uint index, uint extent) {
    return index < extent ? index : (uint)max(0, 2 * (int)extent - 2 - (int)index);
}

inline float scaled_colour(float value) {
    float sampled = half_round_exact(value);
    float centred = half_round_exact(sampled - 0.5f);
    float scaled = half_round_exact(centred * 0.125f);
    return scaled;
}

__attribute__((reqd_work_group_size(16, 16, 1)))
__kernel void cl_image_preprocess(
    global const uint *raw_u32,
    global const float *history_f32,
    global uint *features_u32,
    global const ushort *noise_u16,
    uint source_w, uint source_h, uint left, uint top,
    uint active_w, uint active_h, uint inner_w, uint inner_h,
    uint network_w, uint network_h, uint flags, uint ratio_y_bits,
    uint style_bits, uint tone_bits, uint structure_bits, uint ratio_x_bits,
    uint skin_bits, uint automatic_bits) {
    (void)source_h;
    local uint s_buf[16][128];
    float ratio_y = as_float(ratio_y_bits);
    float ratio_x = as_float(ratio_x_bits);
    float style = as_float(style_bits);
    float tone = as_float(tone_bits);
    float structure = as_float(structure_bits);
    float skin = as_float(skin_bits);
    float automatic = as_float(automatic_bits);

    uint lx = get_local_id(0);
    uint ly = get_local_id(1);
    uint x0 = get_group_id(0) * 16u;
    uint gx = x0 + lx;
    uint gy = get_group_id(1) * 16u + ly;
    uint row_px0 = gy * network_w + x0;
    bool full_row = (gy < network_h) && (x0 + 16u <= network_w);
    bool do_feat = ((flags & 8u) == 0u);
    bool ok_noise = do_feat && full_row && ((row_px0 & 1u) == 0u) && ((((ulong)noise_u16) & 3ul) == 0ul);
    bool ok_hist = do_feat && ((flags & 2u) != 0u) && (gy < inner_h) && (x0 + 16u <= inner_w);
    if (ok_noise) {
        global const uint *n32 = (global const uint *)(noise_u16 + (ulong)row_px0 * 3ul);
        s_buf[ly][lx] = n32[lx];
        if (lx < 8u) s_buf[ly][lx + 16u] = n32[lx + 16u];
    }
    if (ok_hist) {
        global const uint *h32 = (global const uint *)(history_f32 + (ulong)(gy * inner_w + x0) * 3ul);
        s_buf[ly][24u + lx] = h32[lx];
        s_buf[ly][40u + lx] = h32[lx + 16u];
        s_buf[ly][56u + lx] = h32[lx + 32u];
    }
    barrier(CLK_LOCAL_MEM_FENCE);

    float n0 = 0.0f, n1 = 0.0f, n2 = 0.0f;
    float o0 = 0.0f, o1 = 0.0f, o2 = 0.0f;
    bool valid = (gx < network_w) && (gy < network_h);
    uint pixel = gy * network_w + gx;
    uint y = valid ? source_index(gy, inner_h) : 0u;
    uint x = valid ? source_index(gx, inner_w) : 0u;

    if (valid && do_feat) {
        if (ok_noise) {
            uint base = (lx >> 1u) * 3u;
            if ((lx & 1u) == 0u) {
                float2 p01 = unpack_half2(s_buf[ly][base]);
                n0 = p01.x;
                n1 = p01.y;
                n2 = unpack_half2(s_buf[ly][base + 1u]).x;
            } else {
                n0 = unpack_half2(s_buf[ly][base + 1u]).y;
                float2 p12 = unpack_half2(s_buf[ly][base + 2u]);
                n1 = p12.x;
                n2 = p12.y;
            }
        } else {
            uint nb = pixel * 3u;
            n0 = convert_float(as_half(noise_u16[nb]));
            n1 = convert_float(as_half(noise_u16[nb + 1u]));
            n2 = convert_float(as_half(noise_u16[nb + 2u]));
        }
        if ((flags & 2u) != 0u) {
            if (ok_hist) {
                uint hb = 24u + lx * 3u;
                o0 = scaled_colour(as_float(s_buf[ly][hb]));
                o1 = scaled_colour(as_float(s_buf[ly][hb + 1u]));
                o2 = scaled_colour(as_float(s_buf[ly][hb + 2u]));
            } else {
                uint hb = (y * inner_w + x) * 3u;
                o0 = scaled_colour(history_f32[hb]);
                o1 = scaled_colour(history_f32[hb + 1u]);
                o2 = scaled_colour(history_f32[hb + 2u]);
            }
        }
    }

    uint4 f0 = (uint4)(0u), f1 = (uint4)(0u);
    if (valid) {
        float3 col = prep_inner_rgb(raw_u32, source_w, left, top,
                                    active_w, active_h, inner_w, inner_h,
                                    flags, ratio_y, ratio_x, y, x);
        if (!do_feat) {
            global float *out_rgb = (global float *)features_u32;
            uint base = pixel * 3u;
            out_rgb[base] = col.x;
            out_rgb[base + 1u] = col.y;
            out_rgb[base + 2u] = col.z;
        } else {
            float s0 = scaled_colour(col.x);
            float s1 = scaled_colour(col.y);
            float s2 = scaled_colour(col.z);
            if ((flags & 2u) == 0u) { o0 = s0; o1 = s1; o2 = s2; }
            f0 = (uint4)(pack_half2(n0, n1),
                         pack_half2(n2, 1.0f),
                         pack_half2(s0, s1),
                         pack_half2(s2, o0));
            f1 = (uint4)(pack_half2(o1, o2),
                         pack_half2(style, tone),
                         pack_half2(structure, skin),
                         pack_half2(automatic, 0.0f));
        }
    }

    barrier(CLK_LOCAL_MEM_FENCE);
    if (do_feat && full_row) {
        uint sb = lx * 8u;
        s_buf[ly][sb + 0u] = f0.x; s_buf[ly][sb + 1u] = f0.y;
        s_buf[ly][sb + 2u] = f0.z; s_buf[ly][sb + 3u] = f0.w;
        s_buf[ly][sb + 4u] = f1.x; s_buf[ly][sb + 5u] = f1.y;
        s_buf[ly][sb + 6u] = f1.z; s_buf[ly][sb + 7u] = f1.w;
    }
    barrier(CLK_LOCAL_MEM_FENCE);
    if (do_feat) {
        global uint4 *out4 = (global uint4 *)features_u32;
        if (full_row) {
            uint ob0 = row_px0 * 2u + lx;
            uint s4 = lx * 4u;
            out4[ob0] = (uint4)(s_buf[ly][s4], s_buf[ly][s4 + 1u], s_buf[ly][s4 + 2u], s_buf[ly][s4 + 3u]);
            out4[ob0 + 16u] = (uint4)(s_buf[ly][s4 + 64u], s_buf[ly][s4 + 65u], s_buf[ly][s4 + 66u], s_buf[ly][s4 + 67u]);
        } else if (valid) {
            uint ob = pixel * 2u;
            out4[ob] = f0;
            out4[ob + 1u] = f1;
        }
    }
}

/* ============================================================================
 * 2. cl_image_compose (image_compose.comp)
 * ========================================================================== */

inline float3 comp_colour_of(uint word, uint flags) {
    if ((flags & 8192u) != 0u) {
        return (float3)(decoded_ten(word & 1023u),
                        decoded_ten((word >> 10u) & 1023u),
                        decoded_ten((word >> 20u) & 1023u));
    }
    bool bgra = (flags & 1u) != 0u;
    return (float3)(decoded_byte((word >> (bgra ? 16u : 0u)) & 255u),
                    decoded_byte((word >> 8u) & 255u),
                    decoded_byte((word >> (bgra ? 0u : 16u)) & 255u));
}

inline uint ten_bits(float safe) {
    float scaled = safe * 1023.0f;
    float rounded = scaled + 0.5f;
    return min((uint)rounded, 1023u);
}

inline bool comp_mask_holds(global const uint *mask_buf, global const uint *h_settings,
                            uint frame_width, uint frame_height, uint fx, uint fy) {
    return mask_buf[0] <= h_settings[14] && interface_held(mask_buf, frame_width, frame_height, fx, fy);
}

inline float hue_channel(float p, float q, float t) {
    t = t < 0.0f ? t + 1.0f : t;
    t = t > 1.0f ? t - 1.0f : t;
    float rising = p + t * ((q - p) * 6.0f);
    float falling = p + (2.0f / 3.0f - t) * (q - p) * 6.0f;
    return t < (1.0f / 6.0f) ? rising : (t < 0.5f ? q : (t < (2.0f / 3.0f) ? falling : p));
}

inline float3 comp_grade(float3 c, global const float *settings) {
    float rgb[3] = { c.x, c.y, c.z };
    for (uint i = 0u; i < 3u; ++i) {
        float v = unit_f(unit_f(rgb[i]) * settings[6]);
        rgb[i] = unit_f(v + settings[7] * (v * v * (3.0f - (v + v)) - v));
    }
    float hi = fmax(fmax(rgb[0], rgb[1]), rgb[2]);
    float lo = fmin(fmin(rgb[0], rgb[1]), rgb[2]);
    float light = (hi + lo) * 0.5f;
    float delta = hi - lo;
    bool grey = !(hi > lo);
    float spread = grey ? 1.0f : delta;
    float bright = (2.0f - hi) - lo, dark = hi + lo;
    float chroma = light > 0.5f ? divide_exact(delta, grey ? 1.0f : bright)
                                : divide_exact(delta, grey ? 1.0f : dark);
    float hr = divide_exact(divide_exact(rgb[1] - rgb[2], spread) + (rgb[1] < rgb[2] ? 6.0f : 0.0f), settings[11]);
    float hg = divide_exact(divide_exact(rgb[2] - rgb[0], spread) + 2.0f, settings[11]);
    float hb = divide_exact(divide_exact(rgb[0] - rgb[1], spread) + 4.0f, settings[11]);
    float hue = grey ? 0.0f : (hi == rgb[0] ? hr : (hi == rgb[1] ? hg : hb));
    chroma = unit_f((grey ? 0.0f : chroma) * settings[8]);
    float q = light < 0.5f ? light * (chroma + 1.0f) : (light + chroma) - light * chroma;
    float p = (light + light) - q;
    if (chroma <= 0.0f) {
        float u = unit_f(light);
        return (float3)(u, u, u);
    }
    return (float3)(unit_f(hue_channel(p, q, hue + 1.0f / 3.0f)),
                    unit_f(hue_channel(p, q, hue)),
                    unit_f(hue_channel(p, q, hue - 1.0f / 3.0f)));
}

inline void comp_axis(uint dest, uint src_extent, uint dest_extent, float ratio,
                      uint *lo, uint *hi, float *weight) {
    if (src_extent == dest_extent) { *lo = dest; *hi = dest; *weight = 0.0f; return; }
    float centre = ((float)dest + 0.5f) * ratio - 0.5f;
    *lo = (uint)clamp_to(floor(centre), 0.0f, (float)(src_extent - 1u));
    *hi = min(*lo + 1u, src_extent - 1u);
    *weight = clamp_to(centre - (float)(*lo), 0.0f, 1.0f);
}

__attribute__((reqd_work_group_size(256, 1, 1)))
__kernel void cl_image_compose(
    global const uint *a_raw,
    global const float *b_head,
    global float *c_hist,
    global uint *d_prev,
    global uint *e_out,
    global float *f_neural,
    global float *g_comp,
    global const uint *h_settings,
    global const float *motion_buf,
    ulong motion_off_f32,
    global const uint *mask_buf,
    uint p0, uint p1, uint p2, uint p3, uint p4,
    uint p5, uint p6, uint p7, uint p8, uint p9,
    uint p10, uint p11, uint p12, uint p13, uint p14) {
    uint index = ((uint)get_group_id(1) * (uint)get_num_groups(0) + (uint)get_group_id(0)) * 256u
               + (uint)get_local_id(0);
    uint flags = p10;
    if ((flags & (1024u | 2048u)) != 0u) {
        uint frame_width = p0;
        uint left = p2, top = p3, width = p4, height = p5;
        if (index >= width * height) return;
        uint x = index % width, y = index / width;
        bool bgra = (flags & 1u) != 0u;
        uint taps = p13, reach = p14;
        if ((flags & 1024u) != 0u) {
            float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f;
            for (uint k = 0u; k < taps; ++k) {
                uint at = (uint)clamp((int)(x + k) - (int)reach, 0, (int)width - 1);
                uint from = 3u * (y * width + at);
                float w = f_neural[k];
                float t0 = w * g_comp[from + 0u]; s0 = s0 + t0;
                float t1 = w * g_comp[from + 1u]; s1 = s1 + t1;
                float t2 = w * g_comp[from + 2u]; s2 = s2 + t2;
            }
            c_hist[3u * index + 0u] = s0;
            c_hist[3u * index + 1u] = s1;
            c_hist[3u * index + 2u] = s2;
            return;
        }
        float l0 = 0.0f, l1 = 0.0f, l2 = 0.0f;
        for (uint k = 0u; k < taps; ++k) {
            uint at = (uint)clamp((int)(y + k) - (int)reach, 0, (int)height - 1);
            uint from = 3u * (at * width + x);
            float w = f_neural[k];
            float t0 = w * c_hist[from + 0u]; l0 = l0 + t0;
            float t1 = w * c_hist[from + 1u]; l1 = l1 + t1;
            float t2 = w * c_hist[from + 2u]; l2 = l2 + t2;
        }
        float low[3] = { l0, l1, l2 };
        uint frame_index = (top + y) * frame_width + left + x;
        uint here = a_raw[frame_index];
        float colour_strength = as_float(p11), detail_strength = as_float(p12);
        bool ten = (flags & 8192u) != 0u;
        uint packed = here & (ten ? 0xc0000000u : 0xff000000u);
        float3 sources3 = comp_colour_of(here, flags);
        float sources[3] = { sources3.x, sources3.y, sources3.z };
        for (uint c = 0u; c < 3u; ++c) {
            float moved = g_comp[3u * index + c];
            float coloured = colour_strength * low[c];
            float base = sources[c] + coloured;
            float high = moved - low[c];
            float detailed = detail_strength * high;
            float v = unit_f(base + detailed);
            g_comp[3u * index + c] = v;
            float safe = isnan(v) ? 0.0f : unit_f(v);
            if (ten) {
                packed |= ten_bits(safe) << (c * 10u);
                continue;
            }
            float scaled = safe * 255.0f;
            float rounded = scaled + 0.5f;
            packed |= (uint)rounded << ((bgra ? 2u - c : c) * 8u);
        }
        bool held = (flags & 16384u) != 0u && comp_mask_holds(mask_buf, h_settings, frame_width, p1, left + x, top + y);
        e_out[frame_index] = held ? here : packed;
        return;
    }

    uint frame_width = p0, frame_height = p1;
    if (index >= frame_width * frame_height) return;
    uint x = index % frame_width, y = index / frame_width;
    uint raw = a_raw[index];
    uint left = p2, top = p3, width = p4, height = p5;
    if (x < left || x >= left + width || y < top || y >= top + height) {
        e_out[index] = raw;
        if ((flags & 32768u) != 0u) d_prev[index] = raw;
        return;
    }
    x -= left; y -= top;
    uint pixel = y * width + x;
    global const float *settings = (global const float *)h_settings;
    bool bgra = (flags & 1u) != 0u;
    float3 rgb3 = comp_colour_of(raw, flags);
    float rgb[3] = { rgb3.x, rgb3.y, rgb3.z };
    uint xlo, xhi, ylo, yhi;
    float wx, wy;
    comp_axis(x, p6, width, settings[9], &xlo, &xhi, &wx);
    comp_axis(y, p7, height, settings[10], &ylo, &yhi, &wy);
    uint channels = p9, row = p8 * channels;
    float h[4];
    if ((channels & 3u) == 0u && ((((ulong)b_head) & 15ul) == 0ul)) {
        global const float4 *head4 = (global const float4 *)b_head;
        uint ch4 = channels >> 2u, row4 = p8 * ch4;
        if (p6 == width && p7 == height) {
            float4 hv = head4[y * row4 + x * ch4];
            h[0] = hv.x; h[1] = hv.y; h[2] = hv.z; h[3] = hv.w;
        } else {
            float4 h00 = head4[ylo * row4 + xlo * ch4];
            float4 h10 = head4[ylo * row4 + xhi * ch4];
            float ah00[4] = { h00.x, h00.y, h00.z, h00.w };
            float ah10[4] = { h10.x, h10.y, h10.z, h10.w };
            if (p7 != height) {
                float4 h01 = head4[yhi * row4 + xlo * ch4];
                float4 h11 = head4[yhi * row4 + xhi * ch4];
                float ah01[4] = { h01.x, h01.y, h01.z, h01.w };
                float ah11[4] = { h11.x, h11.y, h11.z, h11.w };
                for (uint c = 0u; c < 4u; ++c) {
                    float a = ah00[c] * (1.0f - wy) + ah01[c] * wy;
                    float b = ah10[c] * (1.0f - wy) + ah11[c] * wy;
                    h[c] = (p6 == width) ? a : (a * (1.0f - wx) + b * wx);
                }
            } else {
                for (uint c = 0u; c < 4u; ++c)
                    h[c] = (p6 == width) ? ah00[c] : (ah00[c] * (1.0f - wx) + ah10[c] * wx);
            }
        }
    } else {
        for (uint c = 0u; c < 4u; ++c) {
            float a = b_head[ylo * row + xlo * channels + c];
            float b = b_head[ylo * row + xhi * channels + c];
            if (p7 != height) {
                a = a * (1.0f - wy) + b_head[yhi * row + xlo * channels + c] * wy;
                b = b * (1.0f - wy) + b_head[yhi * row + xhi * channels + c] * wy;
            }
            h[c] = (p6 == width) ? a : (a * (1.0f - wx) + b * wx);
        }
    }
    float predicted[3];
    for (uint c = 0u; c < 3u; ++c)
        predicted[c] = unit_f(rgb[c] + half_round_exact(h[c]) * 0.25f);
    bool temporal = (flags & 2u) != 0u;
    if (temporal) {
        uint bits = (uint)as_ushort(convert_half_rte(half_round_exact(h[3])));
        float alpha = settings[272u + bits] * settings[1];
        float3 earlier = (float3)(0.0f);
        float3 held;
        if ((flags & 64u) != 0u) {
            float u, v;
            bool known = moved_to(motion_buf + motion_off_f32, frame_width, left, top, x, y, x, y,
                                  width, height, width, height, &u, &v);
            global const float *prev_f = (global const float *)d_prev;
            earlier = known ? history_sample(prev_f, height, width, u, v) : (float3)(-1.0f);
            held = known ? history_sample(c_hist, height, width, u, v) : rgb3;
            if (apart(rgb3, earlier) > as_float(p11)) held = rgb3;
        } else {
            held = (float3)(c_hist[3u * pixel], c_hist[3u * pixel + 1u], c_hist[3u * pixel + 2u]);
            if ((flags & 512u) != 0u) {
                uint before = d_prev[index];
                if ((flags & 32768u) != 0u) d_prev[index] = raw;
                earlier = comp_colour_of(before, flags);
            } else if ((flags & 4u) != 0u) {
                global const float *prev_f = (global const float *)d_prev;
                earlier = (float3)(prev_f[3u * pixel], prev_f[3u * pixel + 1u], prev_f[3u * pixel + 2u]);
            }
        }
        if ((flags & 4u) != 0u) {
            float3 step = fabs(rgb3 - earlier);
            float moved = fmax(fmax(step.x, step.y), step.z);
            if (settings[5] != 0.0f) alpha *= unit_f(moved * settings[5] + 1.0f);
            float floor_value = moved * settings[4] + settings[3];
            floor_value = fmin(fmin(fmax(floor_value, 0.0f), settings[3]), 1.0f);
            floor_value *= settings[2];
            alpha = fmax(alpha, floor_value);
        }
        predicted[0] += alpha * (held.x - predicted[0]);
        predicted[1] += alpha * (held.y - predicted[1]);
        predicted[2] += alpha * (held.z - predicted[2]);
    }
    if ((flags & (8u | 16u)) != 0u) {
        float3 kept = (float3)(trunc_half(predicted[0]), trunc_half(predicted[1]), trunc_half(predicted[2]));
        if ((flags & 8u) != 0u) {
            f_neural[3u * pixel + 0u] = kept.x;
            f_neural[3u * pixel + 1u] = kept.y;
            f_neural[3u * pixel + 2u] = kept.z;
        }
        if ((flags & 16u) != 0u) {
            float3 gr = comp_grade(kept, settings);
            predicted[0] = gr.x;
            predicted[1] = gr.y;
            predicted[2] = gr.z;
        }
    }
    float intensity = settings[0];
    float blend = (temporal || intensity > 1.0f) ? intensity : unit_f(intensity);
    bool masked_out = (flags & 16384u) != 0u && comp_mask_holds(mask_buf, h_settings, frame_width, frame_height, left + x, top + y);
    if (masked_out) blend = 0.0f;
    bool ten = (flags & 8192u) != 0u;
    uint packed = raw & (ten ? 0xc0000000u : 0xff000000u);
    for (uint c = 0u; c < 3u; ++c) {
        float v = unit_f(rgb[c] + blend * (predicted[c] - rgb[c]));
        if ((flags & 4096u) != 0u) {
            float moved = v - rgb[c];
            g_comp[3u * pixel + c] = moved;
        } else if ((flags & 32u) != 0u) {
            g_comp[3u * pixel + c] = v;
        }
        float safe = isnan(v) ? 0.0f : unit_f(v);
        if (ten) {
            packed |= ten_bits(safe) << (c * 10u);
            continue;
        }
        uint byte_value = (uint)(safe * 255.0f + 0.5f);
        packed |= byte_value << ((bgra ? 2u - c : c) * 8u);
    }
    e_out[index] = masked_out ? raw : packed;
}

/* ============================================================================
 * 3. cl_image_stats (image_stats.comp)
 * ========================================================================== */

inline float2 two_sum(float a, float b) {
    float sum = a + b;
    float from_b = sum - a;
    float err = (a - (sum - from_b)) + (b - from_b);
    return (float2)(sum, err);
}

inline float2 add_pair(float2 a, float2 b) {
    float2 hi = two_sum(a.x, b.x);
    float2 lo = two_sum(a.y, b.y);
    float carry = hi.y + lo.x;
    float2 combined = two_sum(hi.x, carry);
    float tail = combined.y + lo.y;
    return two_sum(combined.x, tail);
}

__attribute__((reqd_work_group_size(256, 1, 1)))
__kernel void cl_image_stats(
    global uint *a_buf,
    global const uint *b_buf,
    global uint *out_buf,
    uint width, uint height, uint mode, uint channels,
    uint top, uint bottom, uint left, uint right) {
    local float sums[256];
    local float2 pairs[256];
    local uint counts[256];
    uint lane = (uint)get_local_id(0);
    if (mode == 7u) {
        uint aw = right - left, ah = bottom - top, pixels = aw * ah;
        uint start = (uint)get_group_id(0) * 1024u + lane;
        bool ten = channels == 10u;
        float value = 0.0f;
        for (uint k = 0u; k < 4u; ++k) {
            uint idx = start + k * 256u;
            if (idx < pixels) {
                uint py = idx / aw, px = idx - py * aw;
                uint at = (top + py) * width + left + px;
                uint wa = a_buf[at], wb = b_buf[at];
                if (wa != wb) {
                    if (ten) {
                        value += fabs(decoded_ten(wa & 1023u) - decoded_ten(wb & 1023u));
                        value += fabs(decoded_ten((wa >> 10u) & 1023u) - decoded_ten((wb >> 10u) & 1023u));
                        value += fabs(decoded_ten((wa >> 20u) & 1023u) - decoded_ten((wb >> 20u) & 1023u));
                    } else {
                        value += fabs(decoded_byte(wa & 255u) - decoded_byte(wb & 255u));
                        value += fabs(decoded_byte((wa >> 8u) & 255u) - decoded_byte((wb >> 8u) & 255u));
                        value += fabs(decoded_byte((wa >> 16u) & 255u) - decoded_byte((wb >> 16u) & 255u));
                    }
                }
            }
        }
        sums[lane] = value;
        barrier(CLK_LOCAL_MEM_FENCE);
        for (uint step = 128u; step > 0u; step >>= 1u) {
            if (lane < step) sums[lane] += sums[lane + step];
            barrier(CLK_LOCAL_MEM_FENCE);
        }
        if (lane == 0u) out_buf[get_group_id(0)] = as_uint(sums[0]);
        return;
    }
    if (mode == 6u) {
        uint active_width = right - left, active_height = bottom - top;
        uint index = ((uint)get_group_id(1) * (uint)get_num_groups(0) + (uint)get_group_id(0)) * 256u + lane;
        counts[lane] = (index < active_width * active_height &&
                        interface_held(a_buf, width, height, left + index % active_width, top + index / active_width))
                       ? 1u : 0u;
        barrier(CLK_LOCAL_MEM_FENCE);
        for (uint step = 128u; step > 0u; step >>= 1u) {
            if (lane < step) counts[lane] += counts[lane + step];
            barrier(CLK_LOCAL_MEM_FENCE);
        }
        if (lane == 0u && counts[0] != 0u) atomic_add((volatile global uint *)&a_buf[0], counts[0]);
        return;
    }
    if (mode == 4u || mode == 5u) {
        uint elements = width * height * channels;
        uint partial_count = elements / 1024u + (elements % 1024u != 0u ? 1u : 0u);
        uint count = 0u, fl = 0u;
        float2 total = (float2)(0.0f);
        for (uint i = lane; i < partial_count; i += 256u) {
            uint bits = a_buf[i];
            float value = as_float(bits);
            if (mode == 4u) {
                count += (uint)value;
            } else if ((bits & 0x7f800000u) == 0u && (bits & 0x007fffffu) != 0u) {
                fl |= 4u;
            } else if (isnan(value)) {
                fl |= 1u;
            } else if (isinf(value)) {
                fl |= 2u;
            } else {
                total = add_pair(total, (float2)(value, 0.0f));
            }
        }
        pairs[lane] = total;
        counts[lane] = (mode == 4u) ? count : fl;
        barrier(CLK_LOCAL_MEM_FENCE);
        for (uint step = 128u; step > 0u; step >>= 1u) {
            if (lane < step) {
                if (mode == 4u) {
                    counts[lane] += counts[lane + step];
                } else {
                    pairs[lane] = add_pair(pairs[lane], pairs[lane + step]);
                    counts[lane] |= counts[lane + step];
                }
            }
            barrier(CLK_LOCAL_MEM_FENCE);
        }
        if (lane == 0u) {
            if (mode == 4u) {
                out_buf[0] = counts[0];
            } else {
                uint status = ((counts[0] & 1u) != 0u) ? 1u :
                              ((counts[0] & 2u) != 0u) ? 2u :
                              (((counts[0] & 4u) != 0u || isnan(pairs[0].x) || isinf(pairs[0].x) ||
                                isnan(pairs[0].y) || isinf(pairs[0].y)) ? 3u : 0u);
                out_buf[0] = as_uint(pairs[0].x);
                out_buf[1] = as_uint(pairs[0].y);
                out_buf[2] = status;
            }
        }
        return;
    }
    if (mode == 0u || mode == 3u) {
        uint line = (uint)get_group_id(0);
        bool row = true;
        uint coord = 0u;
        if (mode == 0u) {
            if (line >= width + height) return;
            row = line < height;
            coord = row ? line : (line - height);
        } else {
            if (line >= 8u) return;
            bool absent = (line == 0u && top == 0u) || (line == 1u && bottom == height) ||
                          (line == 2u && left == 0u) || (line == 3u && right == width);
            if (absent) { if (lane == 0u) out_buf[line] = 0xffffffffu; return; }
            row = (line == 0u || line == 1u || line == 4u || line == 5u);
            coord = line == 0u ? top - 1u : line == 1u ? bottom :
                    line == 2u ? left - 1u : line == 3u ? right :
                    line == 4u ? top : line == 5u ? bottom - 1u :
                    line == 6u ? left : right - 1u;
        }
        uint largest = 0u;
        uint cnt = row ? width : height;
        bool ten = channels == 10u;
        for (uint k = lane; k < cnt; k += 256u) {
            uint at = row ? (coord * width + k) : (k * width + coord);
            uint pixel = a_buf[at];
            largest = ten ? max(largest, max(pixel & 1023u, max((pixel >> 10u) & 1023u, (pixel >> 20u) & 1023u)))
                          : max(largest, max(pixel & 255u, max((pixel >> 8u) & 255u, (pixel >> 16u) & 255u)));
        }
        if (ten) largest = (largest <= 8u) ? (largest >> 2u) : max(largest >> 2u, 3u);
        counts[lane] = largest;
        barrier(CLK_LOCAL_MEM_FENCE);
        for (uint step = 128u; step > 0u; step >>= 1u) {
            if (lane < step) counts[lane] = max(counts[lane], counts[lane + step]);
            barrier(CLK_LOCAL_MEM_FENCE);
        }
        if (lane == 0u) out_buf[line] = counts[0];
        return;
    }
    uint count = width * height * channels;
    if (mode == 2u) {
        uint nonfin = 0u;
        if ((((ulong)a_buf) & 15ul) == 0ul) {
            uint at4 = (uint)get_group_id(0) * 256u + lane;
            uint base = at4 * 4u;
            if (base + 4u <= count) {
                uint4 w = ((global const uint4 *)a_buf)[at4];
                nonfin += (uint)((w.x & 0x7f800000u) == 0x7f800000u);
                nonfin += (uint)((w.y & 0x7f800000u) == 0x7f800000u);
                nonfin += (uint)((w.z & 0x7f800000u) == 0x7f800000u);
                nonfin += (uint)((w.w & 0x7f800000u) == 0x7f800000u);
            } else {
                for (uint k = 0u; k < 4u; ++k) {
                    uint at = base + k;
                    if (at < count) nonfin += (uint)((a_buf[at] & 0x7f800000u) == 0x7f800000u);
                }
            }
        } else {
            uint start = (uint)get_group_id(0) * 1024u + lane;
            for (uint k = 0u; k < 4u; ++k) {
                uint at = start + k * 256u;
                if (at < count) nonfin += (uint)((a_buf[at] & 0x7f800000u) == 0x7f800000u);
            }
        }
        counts[lane] = nonfin;
        barrier(CLK_LOCAL_MEM_FENCE);
        for (uint step = 128u; step > 0u; step >>= 1u) {
            if (lane < step) counts[lane] += counts[lane + step];
            barrier(CLK_LOCAL_MEM_FENCE);
        }
        if (lane == 0u) out_buf[get_group_id(0)] = as_uint((float)counts[0]);
        return;
    }
    global const float *fa = (global const float *)a_buf;
    global const float *fb = (global const float *)b_buf;
    uint start = (uint)get_group_id(0) * 1024u + lane;
    float value = 0.0f;
    for (uint k = 0u; k < 4u; ++k) {
        uint at = start + k * 256u;
        if (at < count) value += fabs(fa[at] - fb[at]);
    }
    sums[lane] = value;
    barrier(CLK_LOCAL_MEM_FENCE);
    for (uint step = 128u; step > 0u; step >>= 1u) {
        if (lane < step) sums[lane] += sums[lane + step];
        barrier(CLK_LOCAL_MEM_FENCE);
    }
    if (lane == 0u) out_buf[get_group_id(0)] = as_uint(sums[0]);
}

/* ============================================================================
 * 4. cl_image_history (image_history.comp)
 * ========================================================================== */

__attribute__((reqd_work_group_size(256, 1, 1)))
__kernel void cl_image_history(
    global const float *motion_buf,
    ulong motion_off_f32,
    global const float *b_buf,
    global const float *c_buf,
    global const float *d_buf,
    global float *e_buf,
    global float *f_buf,
    global float *g_buf,
    uint frame_w, uint left, uint top,
    uint active_w, uint active_h, uint mode,
    uint width, uint height, uint stale_bits) {
    uint index = (uint)get_global_id(0);
    if (index >= width * height) return;
    float stale = as_float(stale_bits);
    uint x = index % width, y = index / width;
    uint mx = (mode == 0u) ? x : min(((2u * x + 1u) * active_w) / (2u * width), active_w - 1u);
    uint my = (mode == 0u) ? y : min(((2u * y + 1u) * active_h) / (2u * height), active_h - 1u);
    float u, v;
    bool known = moved_to(motion_buf + motion_off_f32, frame_w, left, top, mx, my, x, y,
                          width, height, active_w, active_h, &u, &v);
    float3 now = (float3)(d_buf[3u * index], d_buf[3u * index + 1u], d_buf[3u * index + 2u]);
    float3 earlier = history_sample(c_buf, height, width, u, v);
    float3 history = known ? history_sample(b_buf, height, width, u, v) : now;
    if (mode == 0u && !known) earlier = (float3)(-1.0f);
    if (apart(now, earlier) > stale) history = now;
    if (mode == 1u && !known) earlier = now;
    e_buf[3u * index + 0u] = history.x;
    e_buf[3u * index + 1u] = history.y;
    e_buf[3u * index + 2u] = history.z;
    f_buf[3u * index + 0u] = earlier.x;
    f_buf[3u * index + 1u] = earlier.y;
    f_buf[3u * index + 2u] = earlier.z;
    g_buf[index] = known ? 1.0f : 0.0f;
}

/* ============================================================================
 * 5. cl_write_stamp (D3D12 release stamp inside OpenCL queue)
 * ========================================================================== */

__kernel void cl_write_stamp(
    global uint *dst,
    ulong word_offset,
    uint nwords,
    uint w0, uint w1, uint w2, uint w3) {
    uint i = (uint)get_global_id(0);
    if (i >= nwords) return;
    uint val = (i == 0u) ? w0 : (i == 1u) ? w1 : (i == 2u) ? w2 : w3;
    dst[word_offset + (ulong)i] = val;
}
