"""`nr_detmath.h` in NumPy, to the same bits: the noise channels, the history gate's table and
the detail's Gaussian, with log, exp, sin and cos evaluated in float64 from +, -, * and /
alone, in the header's order, and rounded to float32 once.

The header says why: NumPy's float functions and each C library round some results to the
other neighbouring float, and the network carries the difference to a level or more of its
answer. The Python daemon takes these from libnr_image (`nr_image.py`), which compiles the
header; this module is what it falls back on without that library, and what
`test_native_image.py` holds the library to. NumPy applies each operation on its own, so
nothing here is contracted into a fused multiply-add.
"""
from __future__ import annotations

import math

import numpy as np


def _double(bits):
    return float(np.array(bits, np.uint64).view(np.float64))


def _single(bits):
    return np.array(bits, np.uint32).view(np.float32)[()]


LN2_HI = _double(0x3FE62E42FEE00000)
LN2_LO = _double(0x3DEA39EF35793C76)
INV_LN2 = _double(0x3FF71547652B82FE)
PIO2_1 = _double(0x3FF921FB54400000)
PIO2_2 = _double(0x3DD0B4611A600000)
PIO2_2T = _double(0x3BA3198A2E037073)
INV_PIO2 = _double(0x3FE45F306DC9C883)
SQRT2 = _double(0x3FF6A09E667F3BCD)
TAU = _single(0x40C90FDB)                  # MLX-DLSS's tau, 6.2831854820251465
TWO_POW_M24 = _single(0x33800000)          # 5.960464477539063e-8
NAN_BITS = 0x7FC00000                      # the gate table's entry for a NaN logit

# Each a single division of numbers a double holds exactly (every factorial to 22! is one).
EXP = [1.0] + [1.0 / float(math.factorial(i)) for i in range(1, 15)]
LOG = [1.0] + [1.0 / float(2 * j + 1) for j in range(1, 13)]
SIN = [1.0] + [(-1.0 if i & 1 else 1.0) / float(math.factorial(2 * i + 1)) for i in range(1, 10)]
COS = [1.0] + [(-1.0 if i & 1 else 1.0) / float(math.factorial(2 * i)) for i in range(1, 10)]


def exp(x):
    """e^x in float64: infinite past 100 and zero below -120, as the header."""
    x = np.asarray(x, np.float64)
    out = np.empty_like(x)
    nan, high, low = np.isnan(x), x > 100.0, x < -120.0
    mid = ~(nan | high | low)
    xm = x[mid]
    n = np.floor(xm * INV_LN2 + 0.5)
    r = (xm - n * LN2_HI) - n * LN2_LO
    p = np.full_like(r, EXP[14])
    for i in range(13, -1, -1):
        p = p * r + EXP[i]
    out[mid] = p * ((n.astype(np.int64) + 1023) << 52).view(np.float64)
    out[high] = np.inf
    out[low] = 0.0
    out[nan] = x[nan]
    return out


def log(u):
    """ln u in float64, for u positive and normal."""
    u = np.asarray(u, np.float64)
    bits = u.view(np.uint64)
    e = (((bits >> 52) & 0x7FF).astype(np.int64) - 1023).astype(np.float64)
    m = ((bits & 0x000FFFFFFFFFFFFF) | 0x3FF0000000000000).view(np.float64)
    big = m > SQRT2
    m = np.where(big, m * 0.5, m)
    e = np.where(big, e + 1.0, e)
    s = (m - 1.0) / (m + 1.0)
    t, z = s + s, s * s
    p = np.full_like(z, LOG[12])
    for j in range(11, 0, -1):
        p = p * z + LOG[j]
    return e * LN2_HI + (e * LN2_LO + (t + (t * z) * p))


def sincos(a):
    """sin a and cos a in float64, for 0 <= a < 2^20."""
    a = np.asarray(a, np.float64)
    n = np.floor(a * INV_PIO2 + 0.5)
    r = ((a - n * PIO2_1) - n * PIO2_2) - n * PIO2_2T
    z = r * r
    ps, pc = np.full_like(z, SIN[9]), np.full_like(z, COS[9])
    for i in range(8, 0, -1):
        ps = ps * z + SIN[i]
        pc = pc * z + COS[i]
    sn, cs = r + (r * z) * ps, 1.0 + z * pc
    q = n.astype(np.int64) & 3
    quadrant = [q == 0, q == 1, q == 2]
    return np.select(quadrant, [sn, cs, -sn], -cs), np.select(quadrant, [cs, -sn, -cs], sn)


def expf(x):
    """e^x of float32 values, rounded to float32."""
    with np.errstate(over="ignore"):
        return exp(np.asarray(x, np.float32).astype(np.float64)).astype(np.float32)


def _mix(value):
    shift = (value >> np.uint32(28)) + np.uint32(4)
    mixed = value ^ (value >> shift)
    return (mixed * np.uint32(0x108EF2D9)).astype(np.uint32)


def _uniform24(value):
    mixed = _mix(value)
    bits = (mixed >> np.uint32(30)) ^ (mixed >> np.uint32(8))
    return (bits + np.uint32(1)).astype(np.float32) * TWO_POW_M24


def noise_bits(height, width, frame_index=0):
    """The three noise channels as half bits, (height, width, 3): MLX-DLSS's
    `deterministic_noise` (its hash, its uniforms, Box-Muller in float32), with the
    logarithm, the sine and the cosine from here."""
    yy, xx = np.indices((int(height), int(width)), dtype=np.uint32)
    seed = yy * np.uint32(0xD8163841)
    seed ^= xx * np.uint32(0x8DA6B343)
    seed ^= np.uint32((int(frame_index) * 0x9E3779B9) & 0xFFFFFFFF)
    seed ^= np.uint32(0x243F6A88)
    multiplied = _mix(seed)
    mixed = multiplied ^ (multiplied >> np.uint32(22))
    radius_a_u = _uniform24(mixed * np.uint32(0xCAA5B80D) + np.uint32(0x21DD796B))
    angle_b_u = _uniform24(mixed * np.uint32(0x83232C31) + np.uint32(0x3463E0AC))
    radius_b_u = _uniform24(mixed * np.uint32(0x2C9277B5) + np.uint32(0xAC564B05))
    angle_a_u = _uniform24(mixed * np.uint32(0xFA6DC5F9) + np.uint32(0x4712A88E))
    radius_a = np.sqrt(np.float32(-2) * log(radius_a_u).astype(np.float32))
    radius_b = np.sqrt(np.float32(-2) * log(radius_b_u).astype(np.float32))
    sin_a, cos_a = sincos(TAU * angle_a_u)
    _, cos_b = sincos(TAU * angle_b_u)
    return np.stack((radius_b * cos_a.astype(np.float32),
                     radius_b * sin_a.astype(np.float32),
                     radius_a * cos_b.astype(np.float32)), axis=-1).astype(np.float16).view(np.uint16)


def noise(height, width, frame_index=0):
    """`noise_bits` as MLX-DLSS's `deterministic_noise` returns it: float32 holding halves."""
    return noise_bits(height, width, frame_index).view(np.float16).astype(np.float32)


def gate_formula(logit, blend_scale):
    """The gate on float32 logits: clip(1 / (1 + e^-x) * half(blend_scale), 0, 1), each step in
    float32 but the exponential. A NaN logit's gate is the one NaN the header writes, whatever
    payload NumPy would carry through."""
    scale = np.asarray(blend_scale, np.float32).astype(np.float16).astype(np.float32)
    logit = np.asarray(logit, np.float32)
    with np.errstate(invalid="ignore"):
        e = expf(-logit)
        gate = np.clip((np.float32(1.0) / (np.float32(1.0) + e)) * scale, 0, 1)
    nan = np.isnan(logit)
    if nan.any():
        gate = np.where(nan, np.array(NAN_BITS, np.uint32).view(np.float32), gate)
    return gate


def gate_table(blend_scale):
    """`gate_formula` on every half value, indexed by its sixteen bits."""
    every = np.arange(1 << 16, dtype=np.uint32).astype(np.uint16).view(np.float16).astype(np.float32)
    return gate_formula(every, blend_scale).astype(np.float32)


def gaussian_kernel(sigma):
    """MLX-DLSS's `gaussian_kernel`, with the exponential from here and the sum taken in order."""
    sigma = float(sigma)
    if not 0.0 < sigma < 1e6:
        raise ValueError(f"sigma {sigma} is not a Gaussian's")
    extent = math.ceil(3.0 * sigma)
    denominator = np.float32(2.0 * sigma * sigma)
    offsets = np.arange(-extent, extent + 1, dtype=np.float32)
    weights = expf(-offsets * offsets / denominator)
    total = np.float32(0.0)
    for weight in weights:
        total = np.float32(total + weight)
    return weights / total
