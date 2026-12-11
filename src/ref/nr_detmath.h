/* nr_detmath.h - log, exp, sin and cos to the same bits on every build, for the three tables
 * the host makes beside the network: the noise channels, the history gate's table and the
 * detail's Gaussian. Both daemons make them from here: the C daemon through `nr_image_c.c`,
 * the Python one through libnr_image (`nr_image.c`), and without that library through
 * `nr_detmath.py`, which does the same operations in NumPy.
 *
 * Why: the C library's float functions and NumPy's own SIMD loops each round some results to
 * the other neighbouring float, differently on glibc and MSVC's runtime, and the network
 * carries one half of noise flipped that way to a level or more of its answer. The C daemon's
 * answers differed from the Python daemon's by 0.33 levels on average for that alone
 * (`notes/HANDOFF.md`, 2026-12-11). Here each function is evaluated in double from +, -, *
 * and / alone, which IEEE 754 rounds one way only, in one fixed order, and rounded to float
 * once at the end. The double is within a few units of its last place of the true value, so
 * the float is the correctly rounded one except where the true value lies within about 1e-16
 * of halfway between two floats; `test_native_image.py` counts those against glibc's doubles.
 *
 * What a build must not do: contract a multiply and an add into one (gcc and clang:
 * -ffp-contract=off; MSVC contracts only under /fp:contract or /fp:fast), reassociate (no
 * fast maths), or carry doubles wider than double (x87; x86-64's SSE2 does not). The
 * constants are given by their bits, so no compiler's reading of a decimal is involved, and
 * the coefficients are one division each of numbers a double holds exactly.
 *
 * C and C++ alike: nr_image.c goes through MSVC's C++ front end. */
#ifndef NR_DETMATH_H
#define NR_DETMATH_H

#include <math.h>
#include <stdint.h>
#include <string.h>

/* fdlibm's: ln 2 split so that n times its top part is exact, pi/2 in three parts of which n
 * times the first two are exact, and the reciprocals that pick n. */
#define NR_DM_LN2_HI   0x3FE62E42FEE00000ull
#define NR_DM_LN2_LO   0x3DEA39EF35793C76ull
#define NR_DM_INV_LN2  0x3FF71547652B82FEull
#define NR_DM_PIO2_1   0x3FF921FB54400000ull
#define NR_DM_PIO2_2   0x3DD0B4611A600000ull
#define NR_DM_PIO2_2T  0x3BA3198A2E037073ull
#define NR_DM_INV_PIO2 0x3FE45F306DC9C883ull
#define NR_DM_SQRT2    0x3FF6A09E667F3BCDull
#define NR_DM_TAU_F    0x40C90FDBu          /* MLX-DLSS's tau, 6.2831854820251465f */
#define NR_DM_2POW_24F 0x33800000u          /* 5.960464477539063e-8f, 2^-24 */
#define NR_DM_NAN_F    0x7FC00000u          /* the gate table's entry for a NaN logit */

typedef struct nr_dm {
	double ln2_hi, ln2_lo, inv_ln2, pio2_1, pio2_2, pio2_2t, inv_pio2, sqrt2;
	double e[15];   /* 1/k!, k = 0..14: exp on |r| <= ln2/2, to below 1e-18 */
	double l[13];   /* 1/(2j+1), j = 1..12: log through atanh, |s| <= 0.1716 */
	double s[10];   /* (-1)^k/(2k+1)!, k = 1..9: sin on |r| <= pi/4 */
	double c[10];   /* (-1)^k/(2k)!, k = 1..9: cos on |r| <= pi/4 */
} nr_dm;

static inline double nr_dm_double(uint64_t bits)
{
	double d;
	memcpy(&d, &bits, sizeof d);
	return d;
}

static inline float nr_dm_float_bits(uint32_t bits)
{
	float f;
	memcpy(&f, &bits, sizeof f);
	return f;
}

static inline void nr_dm_init(nr_dm *k)
{
	k->ln2_hi = nr_dm_double(NR_DM_LN2_HI);
	k->ln2_lo = nr_dm_double(NR_DM_LN2_LO);
	k->inv_ln2 = nr_dm_double(NR_DM_INV_LN2);
	k->pio2_1 = nr_dm_double(NR_DM_PIO2_1);
	k->pio2_2 = nr_dm_double(NR_DM_PIO2_2);
	k->pio2_2t = nr_dm_double(NR_DM_PIO2_2T);
	k->inv_pio2 = nr_dm_double(NR_DM_INV_PIO2);
	k->sqrt2 = nr_dm_double(NR_DM_SQRT2);
	/* Every factorial to 22! is a double exactly, so each coefficient is one rounding. */
	double f = 1.0;
	k->e[0] = 1.0;
	for (int i = 1; i <= 14; i++) {
		f = f * (double)i;
		k->e[i] = 1.0 / f;
	}
	k->l[0] = 1.0;
	for (int j = 1; j <= 12; j++) k->l[j] = 1.0 / (double)(2 * j + 1);
	f = 1.0;
	k->s[0] = 1.0;
	k->c[0] = 1.0;
	for (int i = 1; i <= 9; i++) {
		double sign = (i & 1) ? -1.0 : 1.0;
		f = f * (double)(2 * i - 1);
		f = f * (double)(2 * i);                        /* (2i)! */
		k->c[i] = sign / f;
		k->s[i] = sign / (f * (double)(2 * i + 1));     /* (2i+1)! */
	}
}

/* The integer at or below t, for |t| < 2^62: what NumPy's floor gives. */
static inline double nr_dm_floor(double t)
{
	double i = (double)(int64_t)t;
	return i > t ? i - 1.0 : i;
}

/* e^x. Past 100 it is infinite, below -120 zero: every caller rounds to float, which
 * overflows past 88.73 and is zero below -103.98, and in between 2^n stays a normal double. */
static inline double nr_dm_exp(const nr_dm *k, double x)
{
	if (x != x) return x;
	if (x > 100.0) return nr_dm_double(0x7FF0000000000000ull);
	if (x < -120.0) return 0.0;
	double n = nr_dm_floor(x * k->inv_ln2 + 0.5);
	double r = (x - n * k->ln2_hi) - n * k->ln2_lo;
	double p = k->e[14];
	for (int i = 13; i >= 0; i--) p = p * r + k->e[i];
	return p * nr_dm_double((uint64_t)((int64_t)n + 1023) << 52);
}

/* ln u, for u positive and normal: u = m 2^e with m in [sqrt(1/2), sqrt(2)], and
 * ln m = 2 atanh((m - 1)/(m + 1)). */
static inline double nr_dm_log(const nr_dm *k, double u)
{
	uint64_t b;
	memcpy(&b, &u, sizeof b);
	double e = (double)((int64_t)((b >> 52) & 0x7FFu) - 1023);
	double m = nr_dm_double((b & 0x000FFFFFFFFFFFFFull) | 0x3FF0000000000000ull);
	if (m > k->sqrt2) {
		m = m * 0.5;
		e = e + 1.0;
	}
	double s = (m - 1.0) / (m + 1.0);
	double t = s + s, z = s * s;
	double p = k->l[12];
	for (int j = 11; j >= 1; j--) p = p * z + k->l[j];
	return e * k->ln2_hi + (e * k->ln2_lo + (t + (t * z) * p));
}

/* sin a and cos a, for 0 <= a < 2^20: a = n pi/2 + r with |r| <= pi/4, r from the three
 * parts of pi/2 (a - n pi/2's first part is exact, and r keeps its relative precision down
 * to the 1.2e-8 by which a float comes nearest a multiple of pi/2 below 2 pi). */
static inline void nr_dm_sincos(const nr_dm *k, double a, double *sine, double *cosine)
{
	double n = nr_dm_floor(a * k->inv_pio2 + 0.5);
	double r = ((a - n * k->pio2_1) - n * k->pio2_2) - n * k->pio2_2t;
	double z = r * r;
	double ps = k->s[9], pc = k->c[9];
	for (int i = 8; i >= 1; i--) {
		ps = ps * z + k->s[i];
		pc = pc * z + k->c[i];
	}
	double sn = r + (r * z) * ps, cs = 1.0 + z * pc;
	switch ((int)((int64_t)n & 3)) {
	case 0: *sine = sn; *cosine = cs; break;
	case 1: *sine = cs; *cosine = -sn; break;
	case 2: *sine = -sn; *cosine = -cs; break;
	default: *sine = -cs; *cosine = sn; break;
	}
}

/* A float to a half's bits, ties to even, as the F16C instruction and NumPy round: normal
 * halves keep ten mantissa bits, subnormals are multiples of 2^-24, which the float adder's
 * own rounding finds at 0.5, past 65520 is infinity, a NaN keeps its sign and top payload
 * bits, quieted (`nr_image.c`'s `half_bits`, checked there on all 2^32 floats). */
static inline uint16_t nr_dm_half_bits(float x)
{
	uint32_t f;
	memcpy(&f, &x, sizeof f);
	uint32_t sign = (f >> 16) & 0x8000u, a = f & 0x7fffffffu;
	uint32_t normal = (a + 0x0fffu + ((a >> 13) & 1u)) & 0xffffe000u;
	float magnitude;
	memcpy(&magnitude, &a, sizeof a);
	float tiny = (magnitude + 0.5f) - 0.5f;
	uint32_t bits = a > 0x7f800000u ? 0x7e00u | ((a >> 13) & 0x1ffu)
		      : a >= 0x477ff000u ? 0x7c00u
		      : a >= 0x38800000u ? (normal >> 13) - 0x1c000u
		      : (uint32_t)(tiny * 16777216.0f);
	return (uint16_t)(bits | sign);
}

/* A half's bits to its float, exactly. */
static inline float nr_dm_half_value(uint16_t h)
{
	uint32_t sign = ((uint32_t)h & 0x8000u) << 16;
	uint32_t e = ((uint32_t)h >> 10) & 0x1fu, m = (uint32_t)h & 0x3ffu, bits;
	if (e == 0) {
		if (m == 0) {
			bits = sign;
		} else {
			uint32_t shift = 0;
			while (!(m & 0x400u)) {
				m <<= 1;
				shift++;
			}
			bits = sign | ((113u - shift) << 23) | ((m & 0x3ffu) << 13);
		}
	} else if (e == 0x1fu) {
		bits = sign | 0x7f800000u | (m << 13);
	} else {
		bits = sign | ((e + 112u) << 23) | (m << 13);
	}
	return nr_dm_float_bits(bits);
}

/* MLX-DLSS's hash and its 24-bit uniforms in (0, 1]. */
static inline uint32_t nr_dm_mix(uint32_t value)
{
	uint32_t shift = (value >> 28) + 4u;
	uint32_t mixed = value ^ (value >> shift);
	return mixed * 0x108EF2D9u;
}

static inline float nr_dm_uniform24(uint32_t value)
{
	uint32_t mixed = nr_dm_mix(value);
	uint32_t bits = (mixed >> 30) ^ (mixed >> 8);
	return (float)(bits + 1u) * nr_dm_float_bits(NR_DM_2POW_24F);
}

/* Row y of the three noise channels, as half bits, three to a pixel: MLX-DLSS's
 * `deterministic_noise` (its hash, its uniforms, Box-Muller in float), with the logarithm,
 * the sine and the cosine from here. */
static inline void nr_dm_noise_row(const nr_dm *k, int y, int width, int frame_index,
				   uint16_t *out)
{
	uint32_t frame = (uint32_t)((uint64_t)(int64_t)frame_index * 0x9E3779B9ull);
	uint32_t row = ((uint32_t)y * 0xD8163841u) ^ frame ^ 0x243F6A88u;
	float tau = nr_dm_float_bits(NR_DM_TAU_F);
	for (int x = 0; x < width; x++) {
		uint32_t m = nr_dm_mix(row ^ ((uint32_t)x * 0x8DA6B343u));
		uint32_t mixed = m ^ (m >> 22);
		float radius_a_u = nr_dm_uniform24(mixed * 0xCAA5B80Du + 0x21DD796Bu);
		float angle_b_u = nr_dm_uniform24(mixed * 0x83232C31u + 0x3463E0ACu);
		float radius_b_u = nr_dm_uniform24(mixed * 0x2C9277B5u + 0xAC564B05u);
		float angle_a_u = nr_dm_uniform24(mixed * 0xFA6DC5F9u + 0x4712A88Eu);
		float radius_a = sqrtf(-2.0f * (float)nr_dm_log(k, (double)radius_a_u));
		float radius_b = sqrtf(-2.0f * (float)nr_dm_log(k, (double)radius_b_u));
		float angle_a = tau * angle_a_u, angle_b = tau * angle_b_u;
		double sin_a, cos_a, sin_b, cos_b;
		nr_dm_sincos(k, (double)angle_a, &sin_a, &cos_a);
		nr_dm_sincos(k, (double)angle_b, &sin_b, &cos_b);
		out[3 * x + 0] = nr_dm_half_bits(radius_b * (float)cos_a);
		out[3 * x + 1] = nr_dm_half_bits(radius_b * (float)sin_a);
		out[3 * x + 2] = nr_dm_half_bits(radius_a * (float)cos_b);
	}
}

/* The history gate on every half logit, indexed by its sixteen bits:
 * clip(1 / (1 + e^-x) * half(blend_scale), 0, 1), each step in float but the exponential. */
static inline void nr_dm_gate_table(const nr_dm *k, float blend_scale, float *table)
{
	float scale = nr_dm_half_value(nr_dm_half_bits(blend_scale));
	for (uint32_t i = 0; i < 65536u; i++) {
		float x = nr_dm_half_value((uint16_t)i);
		if (x != x) {
			table[i] = nr_dm_float_bits(NR_DM_NAN_F);
			continue;
		}
		float e = (float)nr_dm_exp(k, -(double)x);
		float g = (1.0f / (1.0f + e)) * scale;
		table[i] = g < 0.0f ? 0.0f : g > 1.0f ? 1.0f : g;
	}
}

/* MLX-DLSS's `gaussian_kernel`: taps from -ceil(3 sigma) to +ceil(3 sigma),
 * e^(-o o / float(2 sigma sigma)), divided by their sum taken in order. Returns the number of
 * taps, or -1 for a sigma that is not positive or taps past max_taps. */
static inline int nr_dm_gaussian_kernel(const nr_dm *k, double sigma, float *weights,
					int max_taps)
{
	if (!(sigma > 0.0) || !(sigma < 1e6)) return -1;
	double reach = 3.0 * sigma;
	double extent_d = nr_dm_floor(reach);
	if (extent_d < reach) extent_d = extent_d + 1.0;
	int extent = (int)extent_d, taps = 2 * extent + 1;
	if (taps > max_taps) return -1;
	float denominator = (float)(2.0 * sigma * sigma);
	float sum = 0.0f;
	for (int i = 0; i < taps; i++) {
		float offset = (float)(i - extent);
		float w = (float)nr_dm_exp(k, (double)(-offset * offset / denominator));
		weights[i] = w;
		sum = sum + w;
	}
	for (int i = 0; i < taps; i++) weights[i] = weights[i] / sum;
	return taps;
}

#endif
