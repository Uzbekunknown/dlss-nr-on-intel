#define _CRT_SECURE_NO_WARNINGS
#define _POSIX_C_SOURCE 200809L

#include "nr_image_c.h"
#include "../ref/nr_detmath.h"

#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

static void set_err(char *err, size_t cap, const char *fmt, ...)
{
	if (!err || cap == 0) return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, cap, fmt, ap);
	va_end(ap);
}

static double now_ms(void)
{
#ifdef _WIN32
	static LARGE_INTEGER freq;
	LARGE_INTEGER ctr;
	if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&ctr);
	return (double)ctr.QuadPart * 1000.0 / (double)freq.QuadPart;
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
#endif
}

static uint32_t f32_bits(float v)
{
	union { float f; uint32_t u; } u;
	u.f = v;
	return u.u;
}

static float u32_as_f32(uint32_t u)
{
	union { float f; uint32_t u; } v;
	v.u = u;
	return v.f;
}

static float clamp01f(float v)
{
	if (v < 0.0f) return 0.0f;
	if (v > 1.0f) return 1.0f;
	return v;
}

static int env_flag_img(const char *name, int defval)
{
	const char *v = getenv(name);
	if (!v || !*v) return defval;
	return strcmp(v, "0") != 0;
}

static int round_py_ties_to_even(double x)
{
	/* Python round(positive_float) rounds half-integers to even */
	double f = floor(x);
	double frac = x - f;
	if (frac > 0.5) return (int)(f + 1.0);
	if (frac < 0.5) return (int)f;
	long long fi = (long long)f;
	return (fi & 1LL) ? (int)(fi + 1LL) : (int)fi;
}

/* ============================================================================
 * Profiles & live settings
 * ========================================================================== */

static const struct nr_profile_desc g_profiles[] = {
	{ "standard",  0.0f,        1.0f, 1.0f,  0, 0.0f,  0.0f },
	{ "natural",   0.0078125f,  1.0f, 1.0f,  0, 0.0f,  0.0f },
	{ "cinematic", 0.015625f,   1.0f, 1.0f,  0, 0.0f,  0.0f },
	{ "neutral",   0.0f,        0.0f, 0.0f,  0, 0.0f,  0.0f },
	{ "hogwarts",  0.0f,        0.5f, 0.84f, 1, 0.27f, -1.0f },
};

void nr_live_settings_default(struct nr_live_settings *live)
{
	if (!live) return;
	memset(live, 0, sizeof(*live));
	/* The Python daemon's own, `nr_knobs.KNOBS` and nr_daemon.py's arguments: a knob the settings
	 * file leaves out must run as there (test_daemon_c.py holds them to nr_knobs). */
	snprintf(live->profile, sizeof(live->profile), "standard");
	live->intensity = 1.0f;
	live->detail_strength = 1.0f;
	live->colour_strength = 1.0f;
	live->render_scale = 1.0f;
	live->temporal = 1.0f;
	live->cut_limit = 0.15f;
	live->hold = 1.0f;
	live->release = 24.0f;
	live->min_extent = 320;
}

const struct nr_profile_desc *nr_profile_find(const char *name)
{
	if (!name || !*name) return NULL;
	for (size_t i = 0; i < sizeof(g_profiles) / sizeof(g_profiles[0]); ++i) {
		if (strcmp(g_profiles[i].name, name) == 0) return &g_profiles[i];
	}
	return NULL;
}

int nr_format_supported(int vk_format)
{
	return vk_format == NR_VK_FORMAT_R8G8B8A8_UNORM ||
	       vk_format == NR_VK_FORMAT_R8G8B8A8_SRGB ||
	       vk_format == NR_VK_FORMAT_B8G8R8A8_UNORM ||
	       vk_format == NR_VK_FORMAT_B8G8R8A8_SRGB ||
	       vk_format == NR_VK_FORMAT_A2B10G10R10_UNORM_PACK32;
}

/* A2B10G10R10's ten-bit channels: TEN in the preprocessing and composition shaders, and `channels`
 * 10 in image_stats.comp's scans for bars. */
static int format_is_ten(int vk_format)
{
	return vk_format == NR_VK_FORMAT_A2B10G10R10_UNORM_PACK32;
}

static int scan_channels(int vk_format)
{
	return format_is_ten(vk_format) ? 10 : 3;
}

uint32_t nr_interface_limit(uint64_t area)
{
	if (area == 0) return 0;
	uint64_t count = (uint64_t)((double)area * NR_MASK_COVERAGE_LIMIT);
	if (count > area) count = area;
	while (count < area && (double)(count + 1) / (double)area <= NR_MASK_COVERAGE_LIMIT) count++;
	while (count > 0 && (double)count / (double)area > NR_MASK_COVERAGE_LIMIT) count--;
	return count > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)count;
}

int nr_format_is_bgra(int vk_format)
{
	return vk_format == NR_VK_FORMAT_B8G8R8A8_UNORM ||
	       vk_format == NR_VK_FORMAT_B8G8R8A8_SRGB;
}

/* ============================================================================
 * Pure Host Math & Geometry Helpers
 * ========================================================================== */

uint16_t nr_float_to_half_bits(float f)
{
	return nr_float_to_half(f);
}

float nr_half_quantize_f32(float f)
{
	return nr_half_to_float(nr_float_to_half(f));
}

void nr_feature_lanes(float normalized_style, float local_tone_strength,
		      float local_structure_strength, int has_automatic_mask,
		      float skin_structure_strength,
		      float automatic_mask_structure_strength,
		      float out_lanes[5])
{
	float style = nr_half_quantize_f32(normalized_style);
	float tone = nr_half_quantize_f32(local_tone_strength);
	out_lanes[0] = style;
	out_lanes[1] = tone;
	if (has_automatic_mask &&
	    fmaxf(skin_structure_strength, automatic_mask_structure_strength) >= 0.0f) {
		float s0 = skin_structure_strength >= 0.0f
			   ? skin_structure_strength : local_structure_strength;
		float s1 = automatic_mask_structure_strength >= 0.0f
			   ? automatic_mask_structure_strength : local_structure_strength;
		out_lanes[2] = 1.0f;
		out_lanes[3] = nr_half_quantize_f32(s0);
		out_lanes[4] = nr_half_quantize_f32(s1);
	} else {
		out_lanes[2] = nr_half_quantize_f32(local_structure_strength);
		out_lanes[3] = -1.0f;
		out_lanes[4] = -1.0f;
	}
}

int nr_grade_for(float normalized_style, float local_tone_strength, float out_grade[3])
{
	static const struct { int idx; float e, c, s; } k_grades[] = {
		{ 1, -0.1f, -0.25f, -0.1f },
		{ 2,  0.0f,  0.0f,  -0.15f }
	};
	int style_idx = (int)llround((double)normalized_style * 128.0);
	int found = -1;
	for (size_t i = 0; i < sizeof(k_grades) / sizeof(k_grades[0]); ++i) {
		if (k_grades[i].idx == style_idx) { found = (int)i; break; }
	}
	float tone = clamp01f(local_tone_strength);
	if (found < 0 || tone == 0.0f) return 0;
	float exposure = k_grades[found].e * tone;
	float contrast = k_grades[found].c * tone;
	float saturation = k_grades[found].s * tone;
	out_grade[0] = (float)pow(2.0, (double)exposure);
	out_grade[1] = contrast;
	out_grade[2] = saturation + 1.0f;
	return 1;
}

float nr_release_slope(float levels)
{
	return levels > 0.0f ? (-255.0f / levels) : 0.0f;
}

/* The three tables made beside the network - the history gate's table, the detail's Gaussian
 * and the noise channels - come from nr_detmath.h, which libnr_image compiles for the Python
 * daemon too: the same bits in both daemons, on any compiler. */
void nr_gate_table(float blend_scale, float out_table[65536])
{
	nr_dm k;
	nr_dm_init(&k);
	nr_dm_gate_table(&k, blend_scale, out_table);
}

int nr_gaussian_kernel(float sigma, float *out_weights, int max_taps)
{
	if (!out_weights) return -1;
	nr_dm k;
	nr_dm_init(&k);
	return nr_dm_gaussian_kernel(&k, (double)sigma, out_weights, max_taps);
}

int nr_deterministic_noise_f16(int height, int width, int frame_index, uint16_t *out_f16)
{
	if (height <= 0 || width <= 0 || !out_f16) return -1;
	nr_dm k;
	nr_dm_init(&k);
	for (int y = 0; y < height; ++y)
		nr_dm_noise_row(&k, y, width, frame_index, out_f16 + (size_t)y * (size_t)width * 3u);
	return 0;
}

void nr_render_extent(int width, int height, double scale, int minimum,
		      int *out_w, int *out_h)
{
	if (scale >= 1.0) {
		*out_w = width;
		*out_h = height;
		return;
	}
	int bw = round_py_ties_to_even((double)width * scale);
	int bh = round_py_ties_to_even((double)height * scale);
	if (bw < 64) bw = 64;
	if (bh < 64) bh = 64;
	int nw = 0, nh = 0;
	nr_network_geometry(bw, bh, minimum, &nw, &nh);
	long long cheapest = (long long)nw * (long long)nh;
	for (int w = bw + 1; w <= width; ++w) {
		int ch = round_py_ties_to_even((double)height * (double)w / (double)width);
		if (ch < 64) ch = 64;
		nr_network_geometry(w, ch, minimum, &nw, &nh);
		long long price = (long long)nw * (long long)nh;
		if (price <= cheapest) {
			bw = w;
			bh = ch;
			cheapest = price;
		}
	}
	*out_w = bw;
	*out_h = bh;
}

void nr_linear_grid(uint32_t workgroups, uint32_t *out_gx, uint32_t *out_gy)
{
	const uint32_t limit = 65535u;
	if (workgroups <= limit) {
		*out_gx = workgroups;
		*out_gy = 1u;
	} else {
		*out_gx = limit;
		*out_gy = (workgroups + limit - 1u) / limit;
	}
}

int nr_image_spv_path(const struct nr_rt *rt, const char *env_name, const char *filename,
		      char *out, size_t cap)
{
	if (env_name && *env_name) {
		const char *ov = getenv(env_name);
		if (ov && *ov) return snprintf(out, cap, "%s", ov) < (int)cap ? 0 : -1;
	}
	const char *chosen = filename;
	if (xmx_image_divide_f64()) {
		if (strcmp(filename, "image_preprocess.spv") == 0)
			chosen = "image_preprocess_f64.spv";
		else if (strcmp(filename, "image_compose.spv") == 0)
			chosen = "image_compose_f64.spv";
		else if (strcmp(filename, "image_history.spv") == 0)
			chosen = "image_history_f64.spv";
	}
	return nr_rt_spv_path(rt, NULL, chosen, out, cap);
}

/* ============================================================================
 * Pure Stats Evaluators
 * ========================================================================== */

int nr_stats_bounds_hold(const uint32_t checks[8])
{
	for (int i = 0; i < 8; ++i) {
		uint32_t v = checks[i];
		if (v == 0xFFFFFFFFu) continue;
		int dark = (v <= 2u) ? 1 : 0;
		if (dark != (i < 4 ? 1 : 0)) return 0;
	}
	return 1;
}

static void scan_axis_bounds(const uint32_t *values, int extent, int *out_lo, int *out_hi)
{
	int cap = (int)((double)extent * 0.45);
	int lead = 0, tail = 0;
	while (lead < cap && values[lead] <= 2u) lead++;
	while (tail < cap && values[extent - 1 - tail] <= 2u) tail++;
	if (lead > 0 && tail > 0 && abs(lead - tail) <= 1) {
		*out_lo = lead;
		*out_hi = extent - tail;
	} else {
		*out_lo = 0;
		*out_hi = extent;
	}
}

void nr_stats_scan_letterbox(const uint32_t *maxima, int width, int height,
			     struct nr_crop *out_crop)
{
	int top = 0, bottom = height, left = 0, right = width;
	scan_axis_bounds(maxima, height, &top, &bottom);
	scan_axis_bounds(maxima + height, width, &left, &right);
	if ((long long)(bottom - top) * (long long)(right - left) <
	    ((long long)width * (long long)height) / 2LL) {
		top = 0; bottom = height; left = 0; right = width;
	}
	out_crop->top = top;
	out_crop->bottom = bottom;
	out_crop->left = left;
	out_crop->right = right;
}

static int stats_delta_eval_counted(const uint32_t words[3], uint64_t elements, uint64_t count,
				    int has_threshold, double threshold,
				    double *out_value, double *out_error_bound, int *out_needs_exact)
{
	if (!elements || !count || !words) return -1;
	uint32_t status = words[2];
	*out_needs_exact = 0;
	if (status == 1u) {
		*out_error_bound = 0.0;
		*out_value = (double)NAN;
		return 0;
	}
	if (status == 2u) {
		*out_error_bound = 0.0;
		*out_value = (double)INFINITY;
		return 0;
	}
	float hi = u32_as_f32(words[0]);
	float lo = u32_as_f32(words[1]);
	double value = ((double)hi + (double)lo) / (double)elements;
	double u32 = (double)FLT_EPSILON * 0.5;
	double u64 = (double)DBL_EPSILON * 0.5;
	double relative = 16.0 * (double)count * u32 * u32 + 4.0 * (double)count * u64;
	double tiny = 16.0 * (double)count * (double)FLT_MIN / (double)elements;
	double bound = (relative < 1.0) ? ((relative / (1.0 - relative)) * fabs(value) + tiny)
					: (double)INFINITY;
	*out_error_bound = bound;
	*out_value = value;
	int uncertain = has_threshold && (fabs(value - threshold) <= bound);
	if (status == 3u || uncertain) *out_needs_exact = 1;
	return 0;
}

int nr_stats_delta_eval(const uint32_t words[3], int width, int height, int channels,
			int has_threshold, double threshold,
			double *out_value, double *out_error_bound, int *out_needs_exact)
{
	if (width < 1 || height < 1 || channels < 1 || !words) return -1;
	uint64_t elements = (uint64_t)width * (uint64_t)height * (uint64_t)channels;
	uint64_t count = (elements + 1023ull) / 1024ull;
	return stats_delta_eval_counted(words, elements, count, has_threshold, threshold,
					out_value, out_error_bound, out_needs_exact);
}

/* ============================================================================
 * Buffer validation helpers
 * ========================================================================== */

static int check_buf_ok(int buf_id, uint64_t min_bytes, const char *name,
			char *err, size_t err_cap)
{
	if (buf_id < 0 || xmx_buf_address(buf_id) == 0ULL ||
	    xmx_buf_bytes(buf_id) < min_bytes) {
		set_err(err, err_cap, "%s must be a live buffer of at least %llu bytes",
			name, (unsigned long long)min_bytes);
		return -1;
	}
	return 0;
}

static void destroy_buf(int *buf_id)
{
	if (*buf_id >= 0) {
		xmx_buf_destroy(*buf_id);
		*buf_id = -1;
	}
}

/* ============================================================================
 * GPU Image Resampler & Preprocessor
 * ========================================================================== */

struct image_preprocess_push {
	uint64_t raw;
	uint64_t history;
	uint64_t features;
	uint64_t noise;
	uint32_t source_w;
	uint32_t source_h;
	uint32_t left;
	uint32_t top;
	uint32_t active_w;
	uint32_t active_h;
	uint32_t inner_w;
	uint32_t inner_h;
	uint32_t network_w;
	uint32_t network_h;
	uint32_t flags;
	float ratio_y;
	float style;
	float tone;
	float structure;
	float ratio_x;
	float skin;
	float automatic;
};

static int prep_init(struct nr_img_prep *p, const struct nr_rt *rt,
		     int width, int height, int vk_format,
		     int inner_w, int inner_h, int network_w, int network_h,
		     const struct nr_crop *crop, int with_noise, int frame_index,
		     const uint16_t *noise_given, char *err, size_t err_cap)
{
	if (!p || !rt || width <= 0 || height <= 0 || inner_w <= 0 || inner_h <= 0 ||
	    network_w <= 0 || network_h <= 0) {
		set_err(err, err_cap, "invalid preprocessor extent");
		return -1;
	}
	memset(p, 0, sizeof(*p));
	p->pipeline_id = -1;
	p->noise_buf = -1;
	if (vk_format >= 0 && !nr_format_supported(vk_format)) {
		set_err(err, err_cap, "unsupported GPU preprocess VkFormat %d", vk_format);
		return -1;
	}
	uint64_t pixels = (uint64_t)width * (uint64_t)height;
	uint64_t chan = (vk_format >= 0) ? 4ull : 3ull;
	if (pixels > 0xFFFFFFFFull / chan) {
		set_err(err, err_cap, "source image addressing exceeds uint32");
		return -1;
	}
	struct nr_crop sel = crop ? *crop : (struct nr_crop){ 0, height, 0, width };
	if (sel.top < 0 || sel.left < 0 || sel.top >= sel.bottom || sel.bottom > height ||
	    sel.left >= sel.right || sel.right > width) {
		set_err(err, err_cap, "invalid preprocessor crop");
		return -1;
	}
	int aw = sel.right - sel.left;
	int ah = sel.bottom - sel.top;
	if (with_noise && (inner_w > aw || inner_h > ah)) {
		set_err(err, err_cap, "GPU preparation only downsamples the active image");
		return -1;
	}
	if (with_noise && (network_h < inner_h || network_w < inner_w)) {
		set_err(err, err_cap, "network field must cover inner image");
		return -1;
	}
	if ((uint64_t)inner_h * (uint64_t)inner_w > 0xFFFFFFFFull / 3ull ||
	    (with_noise && (uint64_t)network_h * (uint64_t)network_w > 0xFFFFFFFFull / 16ull)) {
		set_err(err, err_cap, "target image addressing exceeds uint32");
		return -1;
	}
	p->width = width;
	p->height = height;
	p->vk_format = vk_format;
	p->crop = sel;
	p->active_w = aw;
	p->active_h = ah;
	p->inner_w = inner_w;
	p->inner_h = inner_h;
	p->network_w = with_noise ? network_w : inner_w;
	p->network_h = with_noise ? network_h : inner_h;
	p->ratio_y = (float)((double)ah / (double)inner_h);
	p->ratio_x = (float)((double)aw / (double)inner_w);
	p->source_nbytes = pixels * (vk_format >= 0 ? 4ull : 12ull);
	p->output_nbytes = (uint64_t)inner_h * (uint64_t)inner_w * 12ull;
	p->feature_nbytes = (uint64_t)p->network_h * (uint64_t)p->network_w * 32ull;
	p->history_nbytes = (uint64_t)inner_h * (uint64_t)inner_w * 12ull;
	p->has_noise = with_noise ? 1 : 0;
	p->frame_index = frame_index;

	char spv[1024];
	if (nr_image_spv_path(rt, "NR_IMAGE_PREPROCESS_SPV", "image_preprocess.spv",
			      spv, sizeof(spv)) != 0) {
		set_err(err, err_cap, "image_preprocess.spv path too long");
		return -1;
	}
	p->pipeline_id = xmx_image_pipeline_init(spv);
	if (p->pipeline_id < 0) {
		set_err(err, err_cap, "xmx_image_pipeline_init(preprocess): %s", xmx_error());
		return -1;
	}
	if (with_noise) {
		size_t count = (size_t)p->network_h * (size_t)p->network_w * 3u;
		uint16_t *made = NULL;
		const uint16_t *noise_f16 = noise_given;
		if (!noise_f16) {
			made = (uint16_t *)malloc(count * sizeof(uint16_t));
			if (!made) {
				set_err(err, err_cap, "out of host memory for noise");
				return -1;
			}
			nr_deterministic_noise_f16(p->network_h, p->network_w, frame_index, made);
			noise_f16 = made;
		}
		p->noise_buf = xmx_buf_create_kind((uint64_t)count * 2ull, XMX_BUF_DEVICE);
		if (p->noise_buf < 0) {
			free(made);
			set_err(err, err_cap, "xmx_buf_create(noise): %s", xmx_error());
			return -1;
		}
		if (xmx_buf_upload(p->noise_buf, noise_f16, 0, (uint64_t)count * 2ull) != 0) {
			free(made);
			nr_img_prep_free(p);
			set_err(err, err_cap, "xmx_buf_upload(noise): %s", xmx_error());
			return -1;
		}
		free(made);
	}
	return 0;
}

int nr_img_prep_init(struct nr_img_prep *p, const struct nr_rt *rt,
		     int width, int height, int vk_format,
		     int inner_w, int inner_h, int network_w, int network_h,
		     const struct nr_crop *crop, int with_noise, int frame_index,
		     char *err, size_t err_cap)
{
	return prep_init(p, rt, width, height, vk_format, inner_w, inner_h, network_w, network_h,
			 crop, with_noise, frame_index, NULL, err, err_cap);
}

int nr_img_prep_init_noise(struct nr_img_prep *p, const struct nr_rt *rt,
			   int width, int height, int vk_format,
			   int inner_w, int inner_h, int network_w, int network_h,
			   const struct nr_crop *crop, int frame_index, const uint16_t *noise_f16,
			   char *err, size_t err_cap)
{
	return prep_init(p, rt, width, height, vk_format, inner_w, inner_h, network_w, network_h,
			 crop, 1, frame_index, noise_f16, err, err_cap);
}

static int dispatch_prep(const struct nr_img_prep *p, const struct image_preprocess_push *push,
			 char *err, size_t err_cap)
{
	uint32_t gx = ((uint32_t)p->network_w + 15u) / 16u;
	uint32_t gy = ((uint32_t)p->network_h + 15u) / 16u;
	if (xmx_rec_image_pipeline(p->pipeline_id, push, sizeof(*push), gx, gy, 1u) != 0) {
		set_err(err, err_cap, "xmx_rec_image_pipeline(preprocess): %s", xmx_error());
		return -1;
	}
	return 0;
}

int nr_img_prep_record_resample(const struct nr_img_prep *p, int source_buf, int target_buf,
				char *err, size_t err_cap)
{
	if (!p || p->pipeline_id < 0) {
		set_err(err, err_cap, "GPUImageResampler is closed");
		return -1;
	}
	if (check_buf_ok(source_buf, p->source_nbytes, "source", err, err_cap) != 0 ||
	    check_buf_ok(target_buf, p->output_nbytes, "target", err, err_cap) != 0)
		return -1;
	if (source_buf == target_buf) {
		set_err(err, err_cap, "resampling source and target must not alias");
		return -1;
	}
	uint32_t flags = NR_IMG_PREP_OUTPUT_RGB32 |
			 (p->vk_format < 0 ? NR_IMG_PREP_SOURCE_RGB32 : 0u) |
			 (nr_format_is_bgra(p->vk_format) ? NR_IMG_PREP_BGRA : 0u) |
			 (format_is_ten(p->vk_format) ? NR_IMG_PREP_TEN : 0u);
	struct image_preprocess_push push = {
		xmx_buf_address(source_buf), 0ULL, xmx_buf_address(target_buf), 0ULL,
		(uint32_t)p->width, (uint32_t)p->height,
		(uint32_t)p->crop.left, (uint32_t)p->crop.top,
		(uint32_t)p->active_w, (uint32_t)p->active_h,
		(uint32_t)p->inner_w, (uint32_t)p->inner_h,
		(uint32_t)p->network_w, (uint32_t)p->network_h,
		flags, p->ratio_y, 0.0f, 0.0f, 0.0f, p->ratio_x, -1.0f, -1.0f
	};
	return dispatch_prep(p, &push, err, err_cap);
}

int nr_img_prep_record(const struct nr_img_prep *p, int raw_buf, int target_buf,
		       int history_buf, float normalized_style,
		       float local_tone_strength, float local_structure_strength,
		       int has_automatic_mask, float skin_structure_strength,
		       float automatic_mask_structure_strength,
		       char *err, size_t err_cap)
{
	if (!p || p->pipeline_id < 0 || p->noise_buf < 0) {
		set_err(err, err_cap, "GPUImagePreprocessor is closed");
		return -1;
	}
	if (p->vk_format < 0 ||
	    check_buf_ok(raw_buf, (uint64_t)p->width * (uint64_t)p->height * 4ull, "raw", err, err_cap) != 0 ||
	    check_buf_ok(target_buf, p->feature_nbytes, "target", err, err_cap) != 0)
		return -1;
	if (history_buf >= 0 &&
	    check_buf_ok(history_buf, p->history_nbytes, "history", err, err_cap) != 0)
		return -1;
	if (target_buf == raw_buf || target_buf == p->noise_buf ||
	    (history_buf >= 0 && target_buf == history_buf)) {
		set_err(err, err_cap, "features must not alias raw pixels, history or noise");
		return -1;
	}
	float scalars[5] = { normalized_style, local_tone_strength, local_structure_strength,
			     skin_structure_strength, automatic_mask_structure_strength };
	int n_check = has_automatic_mask ? 5 : 3;
	for (int i = 0; i < n_check; ++i) {
		if (!isfinite(scalars[i]) || fabsf(scalars[i]) > 65504.0f) {
			set_err(err, err_cap, "feature controls must be finite FP16 values");
			return -1;
		}
	}
	float lanes[5];
	nr_feature_lanes(normalized_style, local_tone_strength, local_structure_strength,
			 has_automatic_mask, skin_structure_strength,
			 automatic_mask_structure_strength, lanes);
	uint32_t flags = (nr_format_is_bgra(p->vk_format) ? NR_IMG_PREP_BGRA : 0u) |
			 (format_is_ten(p->vk_format) ? NR_IMG_PREP_TEN : 0u) |
			 (history_buf >= 0 ? NR_IMG_PREP_HISTORY : 0u);
	struct image_preprocess_push push = {
		xmx_buf_address(raw_buf),
		history_buf >= 0 ? xmx_buf_address(history_buf) : 0ULL,
		xmx_buf_address(target_buf),
		xmx_buf_address(p->noise_buf),
		(uint32_t)p->width, (uint32_t)p->height,
		(uint32_t)p->crop.left, (uint32_t)p->crop.top,
		(uint32_t)p->active_w, (uint32_t)p->active_h,
		(uint32_t)p->inner_w, (uint32_t)p->inner_h,
		(uint32_t)p->network_w, (uint32_t)p->network_h,
		flags, p->ratio_y, lanes[0], lanes[1], lanes[2], p->ratio_x, lanes[3], lanes[4]
	};
	return dispatch_prep(p, &push, err, err_cap);
}

void nr_img_prep_free(struct nr_img_prep *p)
{
	if (!p) return;
	destroy_buf(&p->noise_buf);
	p->pipeline_id = -1;
}

/* ============================================================================
 * GPU Image Composer
 * ========================================================================== */

struct image_compose_push {
	uint64_t buffers[8];
	uint32_t params[16];
};

int nr_img_compose_fallback_reason(int vk_format, float detail_strength,
				   float colour_strength, int has_interface,
				   char *reason, size_t reason_cap)
{
	(void)has_interface;   /* the interface mask is composed here since 2026-12-11 (MASK) */
	if (!nr_format_supported(vk_format)) {
		set_err(reason, reason_cap, "GPU composition supports RGBA8, BGRA8 and A2B10G10R10 only");
		return 1;
	}
	if (!isfinite(detail_strength) || !isfinite(colour_strength)) {
		set_err(reason, reason_cap, "detail and colour strengths must be finite");
		return 1;
	}
	return 0;
}

int nr_img_compose_init(struct nr_img_compose *c, const struct nr_rt *rt,
			int frame_w, int frame_h, int head_w, int head_h,
			int vk_format, const struct nr_crop *crop,
			int head_row_width, int head_channels,
			char *err, size_t err_cap)
{
	if (!c || !rt || frame_w <= 0 || frame_h <= 0 || head_w <= 0 || head_h <= 0) {
		set_err(err, err_cap, "invalid composer extent");
		return -1;
	}
	char reason[128] = "";
	if (nr_img_compose_fallback_reason(vk_format, 1.0f, 1.0f, 0, reason, sizeof(reason))) {
		set_err(err, err_cap, "%s", reason);
		return -1;
	}
	struct nr_crop sel = crop ? *crop : (struct nr_crop){ 0, frame_h, 0, frame_w };
	if (sel.top < 0 || sel.left < 0 || sel.top >= sel.bottom || sel.bottom > frame_h ||
	    sel.left >= sel.right || sel.right > frame_w) {
		set_err(err, err_cap, "invalid composer crop");
		return -1;
	}
	int ah = sel.bottom - sel.top;
	int aw = sel.right - sel.left;
	if (head_h > ah || head_w > aw) {
		set_err(err, err_cap, "GPU composition upscales a head to the active frame");
		return -1;
	}
	int row_w = head_row_width > 0 ? head_row_width : head_w;
	if (row_w < head_w || (head_channels != 4 && head_channels != 16)) {
		set_err(err, err_cap, "head must be compact four or padded sixteen channels");
		return -1;
	}

	memset(c, 0, sizeof(*c));
	c->pipeline_id = -1;
	c->encoded_buf = -1;
	c->neural_buf = -1;
	c->composed_buf = -1;
	c->rows_buf = -1;
	c->weights_buf = -1;
	c->settings_buf = -1;
	c->frame_h = frame_h;
	c->frame_w = frame_w;
	c->head_h = head_h;
	c->head_w = head_w;
	c->head_row_width = row_w;
	c->head_channels = head_channels;
	c->crop = sel;
	c->height = ah;
	c->width = aw;
	c->bgra = nr_format_is_bgra(vk_format);
	c->ten = format_is_ten(vk_format);
	c->masked = 0;
	memset(c->mask_words, 0, sizeof(c->mask_words));
	c->detail_strength = 1.0f;
	c->colour_strength = 1.0f;

	char spv[1024];
	if (nr_image_spv_path(rt, "NR_IMAGE_COMPOSE_SPV", "image_compose.spv",
			      spv, sizeof(spv)) != 0) {
		set_err(err, err_cap, "image_compose.spv path too long");
		return -1;
	}
	c->pipeline_id = xmx_image_pipeline_init(spv);
	if (c->pipeline_id < 0) {
		set_err(err, err_cap, "xmx_image_pipeline_init(compose): %s", xmx_error());
		return -1;
	}
	c->encoded_buf = xmx_buf_create_kind((uint64_t)frame_w * (uint64_t)frame_h * 4ull, XMX_BUF_DEVICE);
	c->neural_buf = xmx_buf_create_kind((uint64_t)aw * (uint64_t)ah * 12ull, XMX_BUF_DEVICE);
	c->settings_buf = xmx_buf_create_kind((uint64_t)(16 + 256 + 65536) * 4ull, XMX_BUF_DEVICE);
	if (c->encoded_buf < 0 || c->neural_buf < 0 || c->settings_buf < 0) {
		set_err(err, err_cap, "xmx_buf_create(compose): %s", xmx_error());
		nr_img_compose_free(c);
		return -1;
	}

	float neutral[3] = { 1.0f, 0.0f, 1.0f };
	(void)neutral;
	if (nr_img_compose_configure(c, 1.0f, 1.0f, 0.0f, 0.0f, NR_IMG_BLEND_SCALE,
				     NULL, 1, 1.0f, 1.0f, NR_IMG_DETAIL_RADIUS, err, err_cap) != 0) {
		nr_img_compose_free(c);
		return -1;
	}
	return 0;
}

int nr_img_compose_configure(struct nr_img_compose *c, float intensity,
			     float history_confidence, float history_hold,
			     float history_release, float blend_scale,
			     const float *grade3, int keep_neural,
			     float detail_strength, float colour_strength,
			     float detail_radius, char *err, size_t err_cap)
{
	if (!c || c->pipeline_id < 0) {
		set_err(err, err_cap, "GPUImageComposer is closed");
		return -1;
	}
	if (!isfinite(intensity) || !isfinite(history_confidence) || !isfinite(history_hold) ||
	    !isfinite(history_release) || !isfinite(blend_scale) ||
	    !isfinite(detail_strength) || !isfinite(colour_strength) || !isfinite(detail_radius)) {
		set_err(err, err_cap, "GPU composition settings must be finite");
		return -1;
	}
	if (!(detail_radius > 0.0f) ||
	    history_hold < 0.0f || history_hold > 1.0f ||
	    history_release < 0.0f || history_release > 255.0f ||
	    blend_scale < 0.0f || blend_scale > 1.0f) {
		set_err(err, err_cap, "invalid GPU composition parameter range");
		return -1;
	}
	if (grade3 && (!isfinite(grade3[0]) || !isfinite(grade3[1]) || !isfinite(grade3[2]))) {
		set_err(err, err_cap, "grade must be three finite float32 factors");
		return -1;
	}

	memset(c->settings, 0, sizeof(c->settings));
	c->settings[0] = intensity;
	c->settings[1] = clamp01f(history_confidence);
	c->settings[2] = blend_scale;
	c->settings[3] = history_hold;
	c->settings[4] = (float)((-255.0 * (double)history_hold) / (double)NR_IMG_HOLD_RAMP);
	c->settings[5] = nr_release_slope(history_release);
	if (grade3) {
		c->settings[6] = grade3[0];
		c->settings[7] = grade3[1];
		c->settings[8] = grade3[2];
	} else {
		c->settings[6] = 1.0f;
		c->settings[7] = 0.0f;
		c->settings[8] = 1.0f;
	}
	c->settings[9] = (float)((double)c->head_w / (double)c->width);
	c->settings[10] = (float)((double)c->head_h / (double)c->height);
	c->settings[11] = 6.0f;
	memcpy(&c->settings[12], c->mask_words, sizeof(c->mask_words));

	if (!c->has_uploaded_blend_scale || c->uploaded_blend_scale != blend_scale) {
		size_t total = 16 + 256 + 65536;
		float *tbl = (float *)malloc(total * sizeof(float));
		if (!tbl) {
			set_err(err, err_cap, "out of host memory for gate table");
			return -1;
		}
		memcpy(tbl, c->settings, sizeof(c->settings));
		for (int i = 0; i < 256; ++i) tbl[16 + i] = (float)i / 255.0f;
		nr_gate_table(blend_scale, tbl + 272);
		int rc = xmx_buf_upload(c->settings_buf, tbl, 0, (uint64_t)total * 4ull);
		free(tbl);
		if (rc != 0) {
			set_err(err, err_cap, "xmx_buf_upload(compose settings/lut): %s", xmx_error());
			return -1;
		}
		c->uploaded_blend_scale = blend_scale;
		c->has_uploaded_blend_scale = 1;
		memcpy(c->uploaded_settings, c->settings, sizeof(c->settings));
		c->has_uploaded_settings = 1;
	} else if (!c->has_uploaded_settings ||
		   memcmp(c->settings, c->uploaded_settings, sizeof(c->settings)) != 0) {
		if (xmx_buf_upload(c->settings_buf, c->settings, 0, sizeof(c->settings)) != 0) {
			set_err(err, err_cap, "xmx_buf_upload(compose settings): %s", xmx_error());
			return -1;
		}
		memcpy(c->uploaded_settings, c->settings, sizeof(c->settings));
		c->has_uploaded_settings = 1;
	}

	c->keep_neural = keep_neural ? 1 : 0;
	c->has_grade = grade3 != NULL;

	int detailed = (detail_strength != 1.0f || colour_strength != 1.0f);
	if (detailed && (!c->has_radius || c->radius != detail_radius)) {
		float kernel[NR_IMG_DETAIL_TAPS];
		int taps = nr_gaussian_kernel(detail_radius, kernel, NR_IMG_DETAIL_TAPS);
		if (taps <= 0) {
			set_err(err, err_cap, "detail radius exceeds %d taps", NR_IMG_DETAIL_TAPS);
			return -1;
		}
		if (c->weights_buf < 0) {
			c->weights_buf = xmx_buf_create_kind(NR_IMG_DETAIL_TAPS * 4ull, XMX_BUF_DEVICE);
			if (c->weights_buf < 0) {
				set_err(err, err_cap, "xmx_buf_create(detail weights): %s", xmx_error());
				return -1;
			}
		}
		if (xmx_buf_upload(c->weights_buf, kernel, 0, (uint64_t)taps * 4ull) != 0) {
			set_err(err, err_cap, "xmx_buf_upload(detail weights): %s", xmx_error());
			return -1;
		}
		c->radius = detail_radius;
		c->has_radius = 1;
		c->taps = taps;
	}
	c->detail_strength = detail_strength;
	c->colour_strength = colour_strength;
	return 0;
}

static int compose_dispatch(const struct nr_img_compose *c, const struct image_compose_push *push,
			    uint32_t pixels, char *err, size_t err_cap)
{
	uint32_t gx = 1u, gy = 1u;
	nr_linear_grid((pixels + 255u) / 256u, &gx, &gy);
	if (xmx_rec_image_pipeline(c->pipeline_id, push, sizeof(*push), gx, gy, 1u) != 0) {
		set_err(err, err_cap, "xmx_rec_image_pipeline(compose): %s", xmx_error());
		return -1;
	}
	return 0;
}

int nr_img_compose_record(struct nr_img_compose *c, int raw_buf, int head_buf,
			  int history_buf, int previous_buf, int target_buf,
			  int composed, uint64_t motion_addr, float stale,
			  int previous_raw, int *out_encoded_buf,
			  char *err, size_t err_cap)
{
	if (!c || c->pipeline_id < 0) {
		set_err(err, err_cap, "GPUImageComposer is closed");
		return -1;
	}
	uint64_t raw_bytes = (uint64_t)c->frame_w * (uint64_t)c->frame_h * 4ull;
	uint64_t head_bytes = (uint64_t)c->head_h * (uint64_t)c->head_row_width *
			      (uint64_t)c->head_channels * 4ull;
	uint64_t active_rgb_bytes = (uint64_t)c->width * (uint64_t)c->height * 12ull;
	if (check_buf_ok(raw_buf, raw_bytes, "raw", err, err_cap) != 0 ||
	    check_buf_ok(head_buf, head_bytes, "head", err, err_cap) != 0)
		return -1;
	if (previous_raw && (previous_buf < 0 || motion_addr != 0ULL)) {
		set_err(err, err_cap, "previous_raw requires previous and forbids moved motion");
		return -1;
	}
	if (history_buf >= 0 &&
	    check_buf_ok(history_buf, active_rgb_bytes, "history", err, err_cap) != 0)
		return -1;
	if (previous_buf >= 0) {
		if (history_buf < 0) {
			set_err(err, err_cap, "previous game pixels require temporal history");
			return -1;
		}
		if (check_buf_ok(previous_buf, previous_raw ? raw_bytes : active_rgb_bytes,
				 "previous", err, err_cap) != 0)
			return -1;
	}
	if (motion_addr != 0ULL) {
		if (history_buf < 0 || previous_buf < 0 || (motion_addr & 3ULL) || !isfinite(stale)) {
			set_err(err, err_cap, "invalid motion parameters for moved compose");
			return -1;
		}
	}
	if (history_buf >= 0 && history_buf == c->neural_buf) {
		set_err(err, err_cap, "history and next neural output must be distinct buffers");
		return -1;
	}
	if (target_buf >= 0) {
		if (check_buf_ok(target_buf, raw_bytes, "target", err, err_cap) != 0) return -1;
		if (target_buf == raw_buf || target_buf == head_buf ||
		    target_buf == history_buf || target_buf == previous_buf ||
		    target_buf == c->neural_buf || target_buf == c->composed_buf) {
			set_err(err, err_cap, "encoded target must not alias an operand");
			return -1;
		}
	}

	int encoded = target_buf >= 0 ? target_buf : c->encoded_buf;
	int detailed = (c->detail_strength != 1.0f || c->colour_strength != 1.0f);
	if ((composed || detailed) && c->composed_buf < 0) {
		c->composed_buf = xmx_buf_create_kind(active_rgb_bytes, XMX_BUF_DEVICE);
		if (c->composed_buf < 0) {
			set_err(err, err_cap, "xmx_buf_create(composed): %s", xmx_error());
			return -1;
		}
	}
	if (detailed && c->rows_buf < 0) {
		c->rows_buf = xmx_buf_create_kind(active_rgb_bytes, XMX_BUF_DEVICE);
		if (c->rows_buf < 0) {
			set_err(err, err_cap, "xmx_buf_create(detail rows): %s", xmx_error());
			return -1;
		}
	}

	if (c->masked && !c->mask_words[0] && !c->mask_words[1]) {
		set_err(err, err_cap, "a masked composition needs nr_img_compose_set_mask first");
		return -1;
	}
	uint32_t flags = (c->bgra ? NR_IMG_COMP_BGRA : 0u) |
			 (c->ten ? NR_IMG_COMP_TEN : 0u) |
			 (c->masked ? NR_IMG_COMP_MASK : 0u) |
			 (history_buf >= 0 ? NR_IMG_COMP_HISTORY : 0u) |
			 (previous_buf >= 0 ? NR_IMG_COMP_PREVIOUS : 0u) |
			 (c->keep_neural ? NR_IMG_COMP_KEEP : 0u) |
			 (c->has_grade ? NR_IMG_COMP_GRADE : 0u) |
			 (detailed ? NR_IMG_COMP_DETAIL_CHANGE : (composed ? NR_IMG_COMP_COMPOSED : 0u)) |
			 (motion_addr != 0ULL ? NR_IMG_COMP_MOVED : 0u) |
			 (previous_raw ? NR_IMG_COMP_PREVIOUS_RAW : 0u) |
			 (previous_raw == 2 ? NR_IMG_COMP_SAVE_PREV_RAW : 0u);

	struct image_compose_push push;
	memset(&push, 0, sizeof(push));
	push.buffers[0] = xmx_buf_address(raw_buf);
	push.buffers[1] = xmx_buf_address(head_buf);
	push.buffers[2] = history_buf >= 0 ? xmx_buf_address(history_buf) : 0ULL;
	push.buffers[3] = previous_buf >= 0 ? xmx_buf_address(previous_buf) : 0ULL;
	push.buffers[4] = xmx_buf_address(encoded);
	push.buffers[5] = xmx_buf_address(c->neural_buf);
	push.buffers[6] = (composed || detailed) ? xmx_buf_address(c->composed_buf) : 0ULL;
	push.buffers[7] = xmx_buf_address(c->settings_buf);

	push.params[0] = (uint32_t)c->frame_w;
	push.params[1] = (uint32_t)c->frame_h;
	push.params[2] = (uint32_t)c->crop.left;
	push.params[3] = (uint32_t)c->crop.top;
	push.params[4] = (uint32_t)c->width;
	push.params[5] = (uint32_t)c->height;
	push.params[6] = (uint32_t)c->head_w;
	push.params[7] = (uint32_t)c->head_h;
	push.params[8] = (uint32_t)c->head_row_width;
	push.params[9] = (uint32_t)c->head_channels;
	push.params[10] = flags;
	if (motion_addr != 0ULL) {
		push.params[11] = f32_bits(stale);
		push.params[12] = (uint32_t)(motion_addr & 0xFFFFFFFFULL);
		push.params[13] = (uint32_t)(motion_addr >> 32);
	}
	if (compose_dispatch(c, &push, (uint32_t)c->frame_w * (uint32_t)c->frame_h, err, err_cap) != 0)
		return -1;

	if (detailed) {
		static const uint32_t modes[2] = { NR_IMG_COMP_DETAIL_ROWS, NR_IMG_COMP_DETAIL_COLUMNS };
		for (int m = 0; m < 2; ++m) {
			struct image_compose_push dp;
			memset(&dp, 0, sizeof(dp));
			dp.buffers[0] = xmx_buf_address(raw_buf);
			dp.buffers[2] = xmx_buf_address(c->rows_buf);
			dp.buffers[4] = xmx_buf_address(encoded);
			dp.buffers[5] = xmx_buf_address(c->weights_buf);
			dp.buffers[6] = xmx_buf_address(c->composed_buf);
			dp.buffers[7] = xmx_buf_address(c->settings_buf);
			dp.params[0] = (uint32_t)c->frame_w;
			dp.params[1] = (uint32_t)c->frame_h;
			dp.params[2] = (uint32_t)c->crop.left;
			dp.params[3] = (uint32_t)c->crop.top;
			dp.params[4] = (uint32_t)c->width;
			dp.params[5] = (uint32_t)c->height;
			dp.params[10] = modes[m] | (c->bgra ? NR_IMG_COMP_BGRA : 0u) |
					(c->ten ? NR_IMG_COMP_TEN : 0u) | (c->masked ? NR_IMG_COMP_MASK : 0u);
			dp.params[11] = f32_bits(c->colour_strength);
			dp.params[12] = f32_bits(c->detail_strength);
			dp.params[13] = (uint32_t)c->taps;
			dp.params[14] = (uint32_t)((c->taps - 1) / 2);
			if (compose_dispatch(c, &dp, (uint32_t)c->width * (uint32_t)c->height,
					     err, err_cap) != 0)
				return -1;
		}
	}
	if (out_encoded_buf) *out_encoded_buf = encoded;
	return 0;
}

int nr_img_compose_set_mask(struct nr_img_compose *c, int mask_buf, uint32_t limit,
			    char *err, size_t err_cap)
{
	if (!c || c->settings_buf < 0) {
		set_err(err, err_cap, "GPUImageComposer is closed");
		return -1;
	}
	if (mask_buf < 0) {
		set_err(err, err_cap, "the interface mask needs a live buffer");
		return -1;
	}
	uint64_t address = xmx_buf_address(mask_buf);
	uint32_t words[3] = { (uint32_t)(address & 0xFFFFFFFFull), (uint32_t)(address >> 32), limit };
	if (memcmp(words, c->mask_words, sizeof(words)) == 0) return 0;
	memcpy(c->mask_words, words, sizeof(words));
	memcpy(&c->settings[12], words, sizeof(words));
	if (xmx_buf_upload(c->settings_buf, c->settings, 0, sizeof(c->settings)) != 0) {
		set_err(err, err_cap, "settings upload (mask): %s", xmx_error());
		return -1;
	}
	memcpy(c->uploaded_settings, c->settings, sizeof(c->settings));
	c->has_uploaded_settings = 1;
	return 0;
}

void nr_img_compose_free(struct nr_img_compose *c)
{
	if (!c) return;
	destroy_buf(&c->encoded_buf);
	destroy_buf(&c->neural_buf);
	destroy_buf(&c->composed_buf);
	destroy_buf(&c->rows_buf);
	destroy_buf(&c->weights_buf);
	destroy_buf(&c->settings_buf);
	c->pipeline_id = -1;
}

/* ============================================================================
 * GPU Image Stats (`image_stats.spv`)
 * ========================================================================== */

struct image_stats_push {
	uint64_t a;
	uint64_t b;
	uint64_t out;
	uint32_t width;
	uint32_t height;
	uint32_t mode;
	uint32_t channels;
	uint32_t bounds[4];
};

static struct nr_stats_slot *find_slot(struct nr_img_stats *s, const char *name)
{
	if (!name || !*name) return NULL;
	for (int i = 0; i < s->slot_count; ++i) {
		if (strcmp(s->slots[i].name, name) == 0) return &s->slots[i];
	}
	return NULL;
}

int nr_img_stats_init(struct nr_img_stats *s, const struct nr_rt *rt,
		      char *err, size_t err_cap)
{
	if (!s || !rt) {
		set_err(err, err_cap, "invalid stats arguments");
		return -1;
	}
	memset(s, 0, sizeof(*s));
	s->pipeline_id = -1;
	s->output_buf = -1;
	s->partials_buf = -1;
	s->scalars_buf = -1;
	for (int i = 0; i < NR_STATS_MAX_SLOTS; ++i) {
		s->slots[i].partials_buf = -1;
		s->slots[i].scalars_buf = -1;
	}
	char spv[1024];
	if (nr_image_spv_path(rt, "NR_IMAGE_STATS_SPV", "image_stats.spv",
			      spv, sizeof(spv)) != 0) {
		set_err(err, err_cap, "image_stats.spv path too long");
		return -1;
	}
	s->pipeline_id = xmx_image_pipeline_init(spv);
	if (s->pipeline_id < 0) {
		set_err(err, err_cap, "xmx_image_pipeline_init(stats): %s", xmx_error());
		return -1;
	}
	return 0;
}

int nr_img_stats_ensure_output(struct nr_img_stats *s, uint32_t count,
			       char *err, size_t err_cap)
{
	uint64_t need = (uint64_t)count * 4ull;
	if (s->output_buf < 0 || s->output_bytes < need) {
		destroy_buf(&s->output_buf);
		s->output_buf = xmx_buf_create_kind(need, XMX_BUF_HOST_READ);
		if (s->output_buf < 0) {
			set_err(err, err_cap, "xmx_buf_create(stats out): %s", xmx_error());
			return -1;
		}
		s->output_bytes = need;
	}
	return 0;
}

struct nr_stats_slot *nr_img_stats_ensure_slot(struct nr_img_stats *s, const char *slot_name,
					       uint32_t count, char *err, size_t err_cap)
{
	uint64_t need = (uint64_t)count * 4ull;
	if (!slot_name || !*slot_name) {
		if (s->partials_buf < 0 || s->partials_bytes < need) {
			destroy_buf(&s->partials_buf);
			s->partials_buf = xmx_buf_create_kind(need, XMX_BUF_DEVICE);
			if (s->partials_buf < 0) {
				set_err(err, err_cap, "xmx_buf_create(stats partials): %s", xmx_error());
				return NULL;
			}
			s->partials_bytes = need;
		}
		if (s->scalars_buf < 0) {
			s->scalars_buf = xmx_buf_create_kind(12ull, XMX_BUF_HOST_READ);
			if (s->scalars_buf < 0) {
				set_err(err, err_cap, "xmx_buf_create(stats scalars): %s", xmx_error());
				return NULL;
			}
		}
		return NULL; /* callers check slot_name == NULL to use default partials/scalars */
	}
	struct nr_stats_slot *sl = find_slot(s, slot_name);
	if (!sl) {
		if (s->slot_count >= NR_STATS_MAX_SLOTS) {
			set_err(err, err_cap, "stats slot limit reached");
			return NULL;
		}
		sl = &s->slots[s->slot_count++];
		snprintf(sl->name, sizeof(sl->name), "%s", slot_name);
		sl->partials_buf = -1;
		sl->scalars_buf = -1;
		sl->partials_bytes = 0;
	}
	if (sl->partials_buf < 0 || sl->partials_bytes < need) {
		destroy_buf(&sl->partials_buf);
		sl->partials_buf = xmx_buf_create_kind(need, XMX_BUF_DEVICE);
		if (sl->partials_buf < 0) {
			set_err(err, err_cap, "xmx_buf_create(slot partials): %s", xmx_error());
			return NULL;
		}
		sl->partials_bytes = need;
	}
	if (sl->scalars_buf < 0) {
		sl->scalars_buf = xmx_buf_create_kind(12ull, XMX_BUF_HOST_READ);
		if (sl->scalars_buf < 0) {
			set_err(err, err_cap, "xmx_buf_create(slot scalars): %s", xmx_error());
			return NULL;
		}
	}
	return sl;
}

static int stats_plan_and_emit(struct nr_img_stats *s, int a_buf, int b_buf,
			       int width, int height, int mode, int channels,
			       const struct nr_crop *bounds, const char *slot_name,
			       int *out_read_buf, uint32_t *out_read_words,
			       int *out_partials_buf,
			       char *err, size_t err_cap)
{
	if (!s || s->pipeline_id < 0) {
		set_err(err, err_cap, "GPUImageStats is closed");
		return -1;
	}
	if (width < 1 || height < 1 || channels < 1 || (mode < 0 || (mode > 3 && mode != 7))) {
		set_err(err, err_cap, "invalid stats extent or mode");
		return -1;
	}
	uint64_t elements = (uint64_t)width * (uint64_t)height * (uint64_t)channels;
	if (elements > 0xFFFFFFFFull || (uint64_t)width + (uint64_t)height > 0xFFFFFFFFull) {
		set_err(err, err_cap, "stats extent exceeds uint32");
		return -1;
	}
	struct nr_crop bnd = bounds ? *bounds : (struct nr_crop){ 0, 0, 0, 0 };
	if (mode == 3 || mode == 7) {
		if (!bounds || bnd.top < 0 || bnd.top >= bnd.bottom || bnd.bottom > height ||
		    bnd.left < 0 || bnd.left >= bnd.right || bnd.right > width) {
			set_err(err, err_cap, "cached metadata bounds outside image");
			return -1;
		}
	}
	uint64_t req = (mode == 0 || mode == 3 || mode == 7) ? ((uint64_t)width * (uint64_t)height * 4ull)
							     : (elements * 4ull);
	if (check_buf_ok(a_buf, req, "source", err, err_cap) != 0) return -1;
	if (mode == 1 || mode == 7) {
		if (check_buf_ok(b_buf, req, "previous", err, err_cap) != 0) return -1;
	} else if (b_buf >= 0) {
		if (check_buf_ok(b_buf, req, "previous", err, err_cap) != 0) return -1;
	}
	uint32_t aw = (mode == 7) ? (uint32_t)(bnd.right - bnd.left) : 0u;
	uint32_t ah = (mode == 7) ? (uint32_t)(bnd.bottom - bnd.top) : 0u;
	uint32_t count = (mode == 0) ? (uint32_t)(width + height)
			 : (mode == 3) ? 8u
			 : (mode == 7) ? (uint32_t)(((uint64_t)aw * (uint64_t)ah + 1023ull) / 1024ull)
			 : (uint32_t)((elements + 1023ull) / 1024ull);

	int out_buf = -1, scalars_buf = -1;
	if (mode == 0 || mode == 3) {
		if (nr_img_stats_ensure_output(s, count, err, err_cap) != 0) return -1;
		out_buf = s->output_buf;
	} else if (slot_name && *slot_name) {
		struct nr_stats_slot *sl = nr_img_stats_ensure_slot(s, slot_name, count, err, err_cap);
		if (!sl) return -1;
		out_buf = sl->partials_buf;
		scalars_buf = sl->scalars_buf;
	} else {
		nr_img_stats_ensure_slot(s, NULL, count, err, err_cap);
		if (s->partials_buf < 0 || s->scalars_buf < 0) return -1;
		out_buf = s->partials_buf;
		scalars_buf = s->scalars_buf;
	}
	if (out_buf == a_buf || (b_buf >= 0 && out_buf == b_buf)) {
		set_err(err, err_cap, "metadata output must not alias inputs");
		return -1;
	}

	struct image_stats_push push = {
		xmx_buf_address(a_buf),
		b_buf >= 0 ? xmx_buf_address(b_buf) : 0ULL,
		xmx_buf_address(out_buf),
		(uint32_t)width, (uint32_t)height, (uint32_t)mode, (uint32_t)channels,
		{ (uint32_t)bnd.top, (uint32_t)bnd.bottom, (uint32_t)bnd.left, (uint32_t)bnd.right }
	};
	if (xmx_rec_image_pipeline(s->pipeline_id, &push, sizeof(push), count, 1u, 1u) != 0) {
		set_err(err, err_cap, "xmx_rec_image_pipeline(stats): %s", xmx_error());
		return -1;
	}
	if (mode == 1 || mode == 2 || mode == 7) {
		struct image_stats_push fin = {
			xmx_buf_address(out_buf), 0ULL, xmx_buf_address(scalars_buf),
			(mode == 7) ? aw : (uint32_t)width,
			(mode == 7) ? ah : (uint32_t)height,
			(mode == 1 || mode == 7) ? 5u : 4u,
			(mode == 7) ? 1u : (uint32_t)channels,
			{ 0u, 0u, 0u, 0u }
		};
		if (xmx_rec_image_pipeline(s->pipeline_id, &fin, sizeof(fin), 1u, 1u, 1u) != 0) {
			set_err(err, err_cap, "xmx_rec_image_pipeline(stats final): %s", xmx_error());
			return -1;
		}
		if (out_read_buf) *out_read_buf = scalars_buf;
		if (out_read_words) *out_read_words = (mode == 1 || mode == 7) ? 3u : 1u;
		if (out_partials_buf) *out_partials_buf = out_buf;
	} else {
		if (out_read_buf) *out_read_buf = out_buf;
		if (out_read_words) *out_read_words = count;
		if (out_partials_buf) *out_partials_buf = -1;
	}
	return 0;
}

static int stats_run_sync(struct nr_img_stats *s, int a_buf, int b_buf,
			  int width, int height, int mode, int channels,
			  const struct nr_crop *bounds, uint32_t *out_words, uint32_t word_cap,
			  char *err, size_t err_cap)
{
	int read_buf = -1;
	uint32_t nwords = 0;
	if (xmx_begin() != 0) {
		set_err(err, err_cap, "xmx_begin(stats): %s", xmx_error());
		return -1;
	}
	if (stats_plan_and_emit(s, a_buf, b_buf, width, height, mode, channels,
				bounds, NULL, &read_buf, &nwords, NULL, err, err_cap) != 0) {
		xmx_abort();
		return -1;
	}
	if (xmx_submit() < 0) {
		xmx_abort();
		set_err(err, err_cap, "xmx_submit(stats): %s", xmx_error());
		return -1;
	}
	if (nwords > word_cap) {
		set_err(err, err_cap, "stats output exceeds caller buffer");
		return -1;
	}
	if (xmx_buf_download(read_buf, out_words, 0, (uint64_t)nwords * 4ull) != 0) {
		set_err(err, err_cap, "xmx_buf_download(stats): %s", xmx_error());
		return -1;
	}
	return 0;
}

int nr_img_stats_cached_region(const struct nr_img_stats *s, int width, int height,
			       int vk_format, struct nr_crop *out_crop)
{
	if (!s || !nr_format_supported(vk_format)) return 0;
	if (s->key_valid && s->key_width == width && s->key_height == height &&
	    s->key_vk_format == vk_format) {
		if (out_crop) *out_crop = s->bounds;
		return 1;
	}
	return 0;
}

int nr_img_stats_find_region(struct nr_img_stats *s, int raw_buf, int width, int height,
			     int vk_format, struct nr_crop *out_crop,
			     char *err, size_t err_cap)
{
	if (!nr_format_supported(vk_format)) {
		set_err(err, err_cap, "GPU letterbox metadata supports RGBA8, BGRA8 and A2B10G10R10 only");
		return -1;
	}
	uint32_t n = (uint32_t)(width + height);
	uint32_t *maxima = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
	if (!maxima) {
		set_err(err, err_cap, "out of host memory for letterbox maxima");
		return -1;
	}
	int rc = stats_run_sync(s, raw_buf, -1, width, height, 0, scan_channels(vk_format), NULL,
				maxima, n, err, err_cap);
	if (rc == 0) {
		nr_stats_scan_letterbox(maxima, width, height, &s->bounds);
		s->key_valid = 1;
		s->key_width = width;
		s->key_height = height;
		s->key_vk_format = vk_format;
		if (out_crop) *out_crop = s->bounds;
	}
	free(maxima);
	return rc;
}

int nr_img_stats_region(struct nr_img_stats *s, int raw_buf, int width, int height,
			int vk_format, struct nr_crop *out_crop,
			char *err, size_t err_cap)
{
	if (nr_img_stats_cached_region(s, width, height, vk_format, out_crop)) {
		uint32_t checks[8];
		if (stats_run_sync(s, raw_buf, -1, width, height, 3, scan_channels(vk_format), &s->bounds,
				   checks, 8u, err, err_cap) != 0)
			return -1;
		if (nr_stats_bounds_hold(checks)) {
			if (out_crop) *out_crop = s->bounds;
			return 0;
		}
	}
	return nr_img_stats_find_region(s, raw_buf, width, height, vk_format, out_crop, err, err_cap);
}

int nr_img_stats_record_region_check(struct nr_img_stats *s, int raw_buf, int width, int height,
				     char *err, size_t err_cap)
{
	return stats_plan_and_emit(s, raw_buf, -1, width, height, 3,
				   scan_channels(s->key_vk_format),
				   &s->bounds, NULL, NULL, NULL, NULL, err, err_cap);
}

int nr_img_stats_record_interface(struct nr_img_stats *s, int mask_buf, int width, int height,
				  const struct nr_crop *bounds, char *err, size_t err_cap)
{
	if (!s || s->pipeline_id < 0) {
		set_err(err, err_cap, "GPUImageStats is closed");
		return -1;
	}
	if (!bounds || width < 1 || height < 1 || bounds->top < 0 || bounds->top >= bounds->bottom ||
	    bounds->bottom > height || bounds->left < 0 || bounds->left >= bounds->right ||
	    bounds->right > width) {
		set_err(err, err_cap, "the mask's bounds must lie inside the frame");
		return -1;
	}
	if (check_buf_ok(mask_buf, 16ull + (uint64_t)width * (uint64_t)height, "mask",
			 err, err_cap) != 0)
		return -1;
	struct image_stats_push push = {
		xmx_buf_address(mask_buf), 0ULL, xmx_buf_address(mask_buf),
		(uint32_t)width, (uint32_t)height, 6u, 1u,
		{ (uint32_t)bounds->top, (uint32_t)bounds->bottom,
		  (uint32_t)bounds->left, (uint32_t)bounds->right }
	};
	uint64_t pixels = (uint64_t)(bounds->bottom - bounds->top) *
			  (uint64_t)(bounds->right - bounds->left);
	uint32_t gx = 0, gy = 0;
	nr_linear_grid((uint32_t)((pixels + 255ull) / 256ull), &gx, &gy);
	if (xmx_rec_image_pipeline(s->pipeline_id, &push, sizeof(push), gx, gy, 1u) != 0) {
		set_err(err, err_cap, "xmx_rec_image_pipeline(interface): %s", xmx_error());
		return -1;
	}
	return 0;
}

int nr_img_stats_eval_region_check(const struct nr_img_stats *s, int *out_holds,
				   char *err, size_t err_cap)
{
	uint32_t checks[8];
	if (xmx_buf_download(s->output_buf, checks, 0, sizeof(checks)) != 0) {
		set_err(err, err_cap, "xmx_buf_download(region check): %s", xmx_error());
		return -1;
	}
	*out_holds = nr_stats_bounds_hold(checks);
	return 0;
}

int nr_img_stats_exact_delta(struct nr_img_stats *s, uint64_t elements, uint32_t count,
			     int partials_buf, double *out_val,
			     char *err, size_t err_cap)
{
	if (nr_img_stats_ensure_output(s, count, err, err_cap) != 0) return -1;
	if (xmx_begin() != 0) {
		set_err(err, err_cap, "xmx_begin(exact delta): %s", xmx_error());
		return -1;
	}
	if (xmx_rec_copy(partials_buf, s->output_buf, (uint64_t)count * 4ull, 0ULL, 0ULL) != 0) {
		xmx_abort();
		set_err(err, err_cap, "xmx_rec_copy(exact delta): %s", xmx_error());
		return -1;
	}
	if (xmx_submit() < 0) {
		xmx_abort();
		set_err(err, err_cap, "xmx_submit(exact delta): %s", xmx_error());
		return -1;
	}
	float *vals = (float *)malloc((size_t)count * sizeof(float));
	if (!vals) {
		set_err(err, err_cap, "out of memory for exact delta partials");
		return -1;
	}
	if (xmx_buf_download(s->output_buf, vals, 0, (uint64_t)count * 4ull) != 0) {
		free(vals);
		set_err(err, err_cap, "xmx_buf_download(exact delta): %s", xmx_error());
		return -1;
	}
	double sum = 0.0;
	for (uint32_t i = 0; i < count; ++i) sum += (double)vals[i];
	free(vals);
	*out_val = sum / (double)elements;
	return 0;
}

int nr_img_stats_record_delta(struct nr_img_stats *s, int a_buf, int b_buf,
			      int width, int height, int channels, const char *slot_name,
			      char *err, size_t err_cap)
{
	return stats_plan_and_emit(s, a_buf, b_buf, width, height, 1, channels,
				   NULL, slot_name, NULL, NULL, NULL, err, err_cap);
}

int nr_img_stats_record_raw_delta(struct nr_img_stats *s, int a_buf, int b_buf,
				  int width, int height, const struct nr_crop *bounds,
				  int vk_format, const char *slot_name,
				  char *err, size_t err_cap)
{
	return stats_plan_and_emit(s, a_buf, b_buf, width, height, 7, scan_channels(vk_format),
				   bounds, slot_name, NULL, NULL, NULL, err, err_cap);
}

static int finish_delta_words_counted(struct nr_img_stats *s, const uint32_t words[3],
				      int partials_buf, uint64_t elements, uint32_t count,
				      int has_threshold, double threshold, double *out_val,
				      char *err, size_t err_cap)
{
	double val = 0.0, bound = 0.0;
	int needs_exact = 0;
	if (stats_delta_eval_counted(words, elements, (uint64_t)count, has_threshold, threshold,
				     &val, &bound, &needs_exact) != 0) {
		set_err(err, err_cap, "invalid delta dimensions");
		return -1;
	}
	s->last_delta_fallback = 0;
	s->last_delta_error_bound = bound;
	if (needs_exact) {
		if (nr_img_stats_exact_delta(s, elements, count, partials_buf, &val, err, err_cap) != 0)
			return -1;
		s->last_delta_error_bound = 0.0;
		s->last_delta_fallback = 1;
	}
	*out_val = val;
	return 0;
}

static int finish_delta_words(struct nr_img_stats *s, const uint32_t words[3],
			      int partials_buf, int width, int height, int channels,
			      int has_threshold, double threshold, double *out_val,
			      char *err, size_t err_cap)
{
	if (width < 1 || height < 1 || channels < 1) {
		set_err(err, err_cap, "invalid delta dimensions");
		return -1;
	}
	uint64_t elements = (uint64_t)width * (uint64_t)height * (uint64_t)channels;
	uint32_t count = (uint32_t)((elements + 1023ull) / 1024ull);
	return finish_delta_words_counted(s, words, partials_buf, elements, count,
					  has_threshold, threshold, out_val, err, err_cap);
}

int nr_img_stats_eval_delta(struct nr_img_stats *s, int width, int height, int channels,
			    const char *slot_name, int has_threshold, double threshold,
			    double *out_val, char *err, size_t err_cap)
{
	if (has_threshold && !isfinite(threshold)) {
		set_err(err, err_cap, "delta decision threshold must be finite");
		return -1;
	}
	struct nr_stats_slot *sl = slot_name ? find_slot(s, slot_name) : NULL;
	int scalars = sl ? sl->scalars_buf : s->scalars_buf;
	int partials = sl ? sl->partials_buf : s->partials_buf;
	if (scalars < 0 || partials < 0) {
		set_err(err, err_cap, "missing stats reduction slot");
		return -1;
	}
	uint32_t words[3];
	if (xmx_buf_download(scalars, words, 0, sizeof(words)) != 0) {
		set_err(err, err_cap, "xmx_buf_download(delta): %s", xmx_error());
		return -1;
	}
	return finish_delta_words(s, words, partials, width, height, channels,
				  has_threshold, threshold, out_val, err, err_cap);
}

int nr_img_stats_eval_raw_delta(struct nr_img_stats *s, int active_w, int active_h,
				const char *slot_name, int has_threshold, double threshold,
				double *out_val, char *err, size_t err_cap)
{
	if (active_w < 1 || active_h < 1) {
		set_err(err, err_cap, "invalid delta dimensions");
		return -1;
	}
	if (has_threshold && !isfinite(threshold)) {
		set_err(err, err_cap, "delta decision threshold must be finite");
		return -1;
	}
	struct nr_stats_slot *sl = slot_name ? find_slot(s, slot_name) : NULL;
	int scalars = sl ? sl->scalars_buf : s->scalars_buf;
	int partials = sl ? sl->partials_buf : s->partials_buf;
	if (scalars < 0 || partials < 0) {
		set_err(err, err_cap, "missing stats reduction slot");
		return -1;
	}
	uint32_t words[3];
	if (xmx_buf_download(scalars, words, 0, sizeof(words)) != 0) {
		set_err(err, err_cap, "xmx_buf_download(raw delta): %s", xmx_error());
		return -1;
	}
	uint64_t pixels = (uint64_t)active_w * (uint64_t)active_h;
	uint32_t count = (uint32_t)((pixels + 1023ull) / 1024ull);
	return finish_delta_words_counted(s, words, partials, pixels * 3ull, count,
					  has_threshold, threshold, out_val, err, err_cap);
}

int nr_img_stats_delta(struct nr_img_stats *s, int a_buf, int b_buf,
		       int width, int height, int channels,
		       int has_threshold, double threshold, double *out_val,
		       char *err, size_t err_cap)
{
	if (has_threshold && !isfinite(threshold)) {
		set_err(err, err_cap, "delta decision threshold must be finite");
		return -1;
	}
	uint32_t words[3];
	if (stats_run_sync(s, a_buf, b_buf, width, height, 1, channels,
			   NULL, words, 3u, err, err_cap) != 0)
		return -1;
	return finish_delta_words(s, words, s->partials_buf, width, height, channels,
				  has_threshold, threshold, out_val, err, err_cap);
}

int nr_img_stats_record_nonfinite(struct nr_img_stats *s, int a_buf, int width, int height,
				  int channels, const char *slot_name,
				  char *err, size_t err_cap)
{
	return stats_plan_and_emit(s, a_buf, -1, width, height, 2, channels,
				   NULL, slot_name, NULL, NULL, NULL, err, err_cap);
}

int nr_img_stats_eval_nonfinite(const struct nr_img_stats *s, const char *slot_name,
				uint32_t *out_bad, char *err, size_t err_cap)
{
	const struct nr_stats_slot *sl = NULL;
	if (slot_name) {
		for (int i = 0; i < s->slot_count; ++i) {
			if (strcmp(s->slots[i].name, slot_name) == 0) { sl = &s->slots[i]; break; }
		}
	}
	int scalars = sl ? sl->scalars_buf : s->scalars_buf;
	if (scalars < 0) {
		set_err(err, err_cap, "missing nonfinite slot");
		return -1;
	}
	uint32_t word = 0;
	if (xmx_buf_download(scalars, &word, 0, sizeof(word)) != 0) {
		set_err(err, err_cap, "xmx_buf_download(nonfinite): %s", xmx_error());
		return -1;
	}
	*out_bad = word;
	return 0;
}

int nr_img_stats_nonfinite(struct nr_img_stats *s, int a_buf, int width, int height,
			   int channels, uint32_t *out_bad, char *err, size_t err_cap)
{
	uint32_t word = 0;
	if (stats_run_sync(s, a_buf, -1, width, height, 2, channels,
			   NULL, &word, 1u, err, err_cap) != 0)
		return -1;
	*out_bad = word;
	return 0;
}

void nr_img_stats_free(struct nr_img_stats *s)
{
	if (!s) return;
	destroy_buf(&s->output_buf);
	destroy_buf(&s->partials_buf);
	destroy_buf(&s->scalars_buf);
	for (int i = 0; i < s->slot_count; ++i) {
		destroy_buf(&s->slots[i].partials_buf);
		destroy_buf(&s->slots[i].scalars_buf);
	}
	s->slot_count = 0;
	s->pipeline_id = -1;
}

/* ============================================================================
 * GPU Image Follower (`image_history.spv`)
 * ========================================================================== */

struct image_history_push {
	uint64_t buffers[8];
	uint32_t params[16];
};

int nr_img_follow_init(struct nr_img_follow *fl, const struct nr_rt *rt,
		       int frame_w, int frame_h, const struct nr_crop *crop,
		       int inner_w, int inner_h, char *err, size_t err_cap)
{
	if (!fl || !rt || frame_w <= 0 || frame_h <= 0 || inner_w <= 0 || inner_h <= 0) {
		set_err(err, err_cap, "invalid follower extent");
		return -1;
	}
	struct nr_crop sel = crop ? *crop : (struct nr_crop){ 0, frame_h, 0, frame_w };
	if (sel.top < 0 || sel.left < 0 || sel.top >= sel.bottom || sel.bottom > frame_h ||
	    sel.left >= sel.right || sel.right > frame_w) {
		set_err(err, err_cap, "invalid follower crop");
		return -1;
	}
	int ah = sel.bottom - sel.top;
	int aw = sel.right - sel.left;
	memset(fl, 0, sizeof(*fl));
	fl->pipeline_id = -1;
	fl->full_buf = fl->pixels_buf = fl->known_buf = -1;
	fl->resampled_buf = fl->inner_buf = fl->moved_buf = -1;
	fl->known_inner_buf = fl->zeros_buf = -1;
	fl->pending_neural = fl->pending_previous = fl->pending_active = -1;
	fl->frame_h = frame_h;
	fl->frame_w = frame_w;
	fl->crop = sel;
	fl->height = ah;
	fl->width = aw;
	fl->inner_h = inner_h;
	fl->inner_w = inner_w;

	char spv[1024];
	if (nr_image_spv_path(rt, "NR_IMAGE_HISTORY_SPV", "image_history.spv",
			      spv, sizeof(spv)) != 0) {
		set_err(err, err_cap, "image_history.spv path too long");
		return -1;
	}
	fl->pipeline_id = xmx_image_pipeline_init(spv);
	if (fl->pipeline_id < 0) {
		set_err(err, err_cap, "xmx_image_pipeline_init(history): %s", xmx_error());
		return -1;
	}
	uint64_t active3 = (uint64_t)aw * (uint64_t)ah * 12ull;
	uint64_t active1 = (uint64_t)aw * (uint64_t)ah * 4ull;
	uint64_t inner3 = (uint64_t)inner_w * (uint64_t)inner_h * 12ull;
	uint64_t inner1 = (uint64_t)inner_w * (uint64_t)inner_h * 4ull;
	fl->full_buf = xmx_buf_create_kind(active3, XMX_BUF_DEVICE);
	fl->pixels_buf = xmx_buf_create_kind(active3, XMX_BUF_DEVICE);
	fl->known_buf = xmx_buf_create_kind(active1, XMX_BUF_DEVICE);
	fl->resampled_buf = xmx_buf_create_kind(inner3, XMX_BUF_DEVICE);
	fl->inner_buf = xmx_buf_create_kind(inner3, XMX_BUF_DEVICE);
	fl->moved_buf = xmx_buf_create_kind(inner3, XMX_BUF_DEVICE);
	fl->known_inner_buf = xmx_buf_create_kind(inner1, XMX_BUF_DEVICE);
	/* What `known` is held against too, at the active extent (nr_img_follow_eval_cut). */
	fl->zeros_buf = xmx_buf_create_kind(active1 > inner1 ? active1 : inner1, XMX_BUF_DEVICE);
	if (fl->full_buf < 0 || fl->pixels_buf < 0 || fl->known_buf < 0 ||
	    fl->resampled_buf < 0 || fl->inner_buf < 0 || fl->moved_buf < 0 ||
	    fl->known_inner_buf < 0 || fl->zeros_buf < 0) {
		set_err(err, err_cap, "xmx_buf_create(follower): %s", xmx_error());
		nr_img_follow_free(fl);
		return -1;
	}
	if (xmx_buf_zero(fl->zeros_buf) != 0) {
		set_err(err, err_cap, "xmx_buf_zero(follower): %s", xmx_error());
		nr_img_follow_free(fl);
		return -1;
	}
	return 0;
}

static int follow_push(const struct nr_img_follow *fl, uint32_t mode, uint64_t motion_addr,
		       int output_buf, int game_buf, int now_buf,
		       int history_buf, int moved_buf, int known_buf,
		       char *err, size_t err_cap)
{
	int w = (mode == NR_IMG_HIST_ACTIVE) ? fl->width : fl->inner_w;
	int h = (mode == NR_IMG_HIST_ACTIVE) ? fl->height : fl->inner_h;
	struct image_history_push push;
	memset(&push, 0, sizeof(push));
	push.buffers[0] = motion_addr;
	push.buffers[1] = xmx_buf_address(output_buf);
	push.buffers[2] = xmx_buf_address(game_buf);
	push.buffers[3] = xmx_buf_address(now_buf);
	push.buffers[4] = xmx_buf_address(history_buf);
	push.buffers[5] = xmx_buf_address(moved_buf);
	push.buffers[6] = xmx_buf_address(known_buf);
	push.params[0] = (uint32_t)fl->frame_w;
	push.params[1] = (uint32_t)fl->crop.left;
	push.params[2] = (uint32_t)fl->crop.top;
	push.params[3] = (uint32_t)fl->width;
	push.params[4] = (uint32_t)fl->height;
	push.params[5] = mode;
	push.params[6] = (uint32_t)w;
	push.params[7] = (uint32_t)h;
	push.params[8] = f32_bits(NR_IMG_STALE);
	uint32_t gx = ((uint32_t)w * (uint32_t)h + 255u) / 256u;
	if (xmx_rec_image_pipeline(fl->pipeline_id, &push, sizeof(push), gx, 1u, 1u) != 0) {
		set_err(err, err_cap, "xmx_rec_image_pipeline(history): %s", xmx_error());
		return -1;
	}
	return 0;
}

int nr_img_follow_record_direct(struct nr_img_follow *fl, uint64_t motion_addr,
				int neural_buf, int previous_buf, int active_buf,
				int history_inner_buf, int previous_inner_buf, int inner_buf,
				int active_pass, char *err, size_t err_cap)
{
	if (!fl || fl->pipeline_id < 0) {
		set_err(err, err_cap, "GPUImageFollower is closed");
		return -1;
	}
	if (motion_addr == 0ULL || (motion_addr & 3ULL)) {
		set_err(err, err_cap, "motion must be a float-aligned device address");
		return -1;
	}
	fl->pending_motion = motion_addr;
	fl->pending_neural = neural_buf;
	fl->pending_previous = previous_buf;
	fl->pending_active = active_buf;
	fl->active_done = active_pass ? 1 : 0;
	if (active_pass) {
		if (follow_push(fl, NR_IMG_HIST_ACTIVE, motion_addr,
				neural_buf, previous_buf, active_buf,
				fl->full_buf, fl->pixels_buf, fl->known_buf, err, err_cap) != 0)
			return -1;
	}
	return follow_push(fl, NR_IMG_HIST_INNER, motion_addr,
			   history_inner_buf >= 0 ? history_inner_buf : fl->resampled_buf,
			   previous_inner_buf, inner_buf,
			   fl->inner_buf, fl->moved_buf, fl->known_inner_buf, err, err_cap);
}

int nr_img_follow_record(struct nr_img_follow *fl, uint64_t motion_addr,
			 int neural_buf, int previous_buf, int active_buf,
			 int previous_inner_buf, int inner_buf, int active_pass,
			 char *err, size_t err_cap)
{
	return nr_img_follow_record_direct(fl, motion_addr, neural_buf, previous_buf, active_buf,
					   -1, previous_inner_buf, inner_buf, active_pass, err, err_cap);
}

static int follow_ensure_active_known(struct nr_img_follow *fl, char *err, size_t err_cap)
{
	if (fl->active_done) return 0;
	if (xmx_begin() != 0) {
		set_err(err, err_cap, "xmx_begin(follow active known): %s", xmx_error());
		return -1;
	}
	if (follow_push(fl, NR_IMG_HIST_ACTIVE, fl->pending_motion,
			fl->pending_neural, fl->pending_previous, fl->pending_active,
			fl->full_buf, fl->pixels_buf, fl->known_buf, err, err_cap) != 0) {
		xmx_abort();
		return -1;
	}
	if (xmx_submit() < 0) {
		xmx_abort();
		set_err(err, err_cap, "xmx_submit(follow active known): %s", xmx_error());
		return -1;
	}
	fl->active_done = 1;
	return 0;
}

int nr_img_follow_record_cut(const struct nr_img_follow *fl, struct nr_img_stats *stats,
			     int inner_buf, char *err, size_t err_cap)
{
	if (nr_img_stats_record_delta(stats, fl->known_inner_buf, fl->zeros_buf,
				      fl->inner_w, fl->inner_h, 1, "follow_share", err, err_cap) != 0)
		return -1;
	return nr_img_stats_record_delta(stats, inner_buf, fl->moved_buf,
					 fl->inner_w, fl->inner_h, 3, "follow_apart", err, err_cap);
}

int nr_img_follow_eval_cut(struct nr_img_follow *fl, struct nr_img_stats *stats,
			   double limit, int *out_has_cut, double *out_cut,
			   char *err, size_t err_cap)
{
	double share = 0.0;
	if (nr_img_stats_eval_delta(stats, fl->inner_w, fl->inner_h, 1,
				    "follow_share", 0, 0.0, &share, err, err_cap) != 0)
		return -1;
	if (!(share > 0.0)) {
		if (follow_ensure_active_known(fl, err, err_cap) != 0) return -1;
		double known = 0.0;
		if (nr_img_stats_delta(stats, fl->known_buf, fl->zeros_buf,
				       fl->width, fl->height, 1, 0, 0.0, &known, err, err_cap) != 0)
			return -1;
		if (known > 0.0) {
			*out_has_cut = 1;
			*out_cut = 0.0;
		} else {
			*out_has_cut = 0;
			*out_cut = 0.0;
		}
		return 0;
	}
	double apart = 0.0;
	if (nr_img_stats_eval_delta(stats, fl->inner_w, fl->inner_h, 3,
				    "follow_apart", 1, limit * share, &apart, err, err_cap) != 0)
		return -1;
	*out_has_cut = 1;
	*out_cut = apart / share;
	return 0;
}

int nr_img_follow_cut(struct nr_img_follow *fl, struct nr_img_stats *stats,
		      int inner_buf, double limit, int *out_has_cut, double *out_cut,
		      char *err, size_t err_cap)
{
	double share = 0.0;
	if (nr_img_stats_delta(stats, fl->known_inner_buf, fl->zeros_buf,
			       fl->inner_w, fl->inner_h, 1, 0, 0.0, &share, err, err_cap) != 0)
		return -1;
	if (!(share > 0.0)) {
		if (follow_ensure_active_known(fl, err, err_cap) != 0) return -1;
		double known = 0.0;
		if (nr_img_stats_delta(stats, fl->known_buf, fl->zeros_buf,
				       fl->width, fl->height, 1, 0, 0.0, &known, err, err_cap) != 0)
			return -1;
		if (known > 0.0) {
			*out_has_cut = 1;
			*out_cut = 0.0;
		} else {
			*out_has_cut = 0;
			*out_cut = 0.0;
		}
		return 0;
	}
	double apart = 0.0;
	if (nr_img_stats_delta(stats, inner_buf, fl->moved_buf,
			       fl->inner_w, fl->inner_h, 3, 1, limit * share, &apart,
			       err, err_cap) != 0)
		return -1;
	*out_has_cut = 1;
	*out_cut = apart / share;
	return 0;
}

void nr_img_follow_free(struct nr_img_follow *fl)
{
	if (!fl) return;
	destroy_buf(&fl->full_buf);
	destroy_buf(&fl->pixels_buf);
	destroy_buf(&fl->known_buf);
	destroy_buf(&fl->resampled_buf);
	destroy_buf(&fl->inner_buf);
	destroy_buf(&fl->moved_buf);
	destroy_buf(&fl->known_inner_buf);
	destroy_buf(&fl->zeros_buf);
	fl->pipeline_id = -1;
}

/* ============================================================================
 * High-Level GPU Image Pipeline
 * ========================================================================== */

static void fg_destroy_all(struct nr_img_pipe *p)
{
	for (int i = 0; i < NR_FG_MAX_GRAPHS; ++i) {
		if (p->fg_entries[i].valid && p->fg_entries[i].graph_id >= 0) {
			xmx_graph_destroy(p->fg_entries[i].graph_id);
		}
		p->fg_entries[i].valid = 0;
		p->fg_entries[i].graph_id = -1;
	}
	p->fg_valid = 0;
}

/* Everything the pipeline made for a frame's size, format and crop, but the network's frame,
 * which depends on its field alone (pipe_configure). */
static void pipe_clear_image(struct nr_img_pipe *p)
{
	p->c_last_valid = 0;
	fg_destroy_all(p);
	if (p->prep_live) { nr_img_prep_free(&p->prep); p->prep_live = 0; }
	if (p->decode_live) { nr_img_prep_free(&p->decode); p->decode_live = 0; }
	if (p->inner_decode_live) { nr_img_prep_free(&p->inner_decode); p->inner_decode_live = 0; }
	if (p->history_resize_live) { nr_img_prep_free(&p->history_resize); p->history_resize_live = 0; }
	if (p->compose_live) { nr_img_compose_free(&p->compose); p->compose_live = 0; }
	if (p->follower_live) { nr_img_follow_free(&p->follower); p->follower_live = 0; }
	destroy_buf(&p->active_buf);
	destroy_buf(&p->inner_buf);
	destroy_buf(&p->previous_inner_buf);
	destroy_buf(&p->previous_active_buf);
	destroy_buf(&p->previous_neural_buf);
	destroy_buf(&p->previous_raw_buf);
	destroy_buf(&p->history_inner_buf);
	p->configured = 0;
	p->has_hkey = 0;
	p->history_frames = 0;
	p->parity = 0;
	p->has_follower = 0;
}

static void pipe_clear(struct nr_img_pipe *p)
{
	pipe_clear_image(p);
	if (p->frame_live) { nr_resident_frame_free(&p->frame); p->frame_live = 0; }
}

static void pipe_trade(struct nr_img_pipe *p)
{
	int tmp = p->compose.neural_buf;
	p->compose.neural_buf = p->previous_neural_buf;
	p->previous_neural_buf = tmp;

	tmp = p->inner_buf;
	p->inner_buf = p->previous_inner_buf;
	p->previous_inner_buf = tmp;

	tmp = p->active_buf;
	p->active_buf = p->previous_active_buf;
	p->previous_active_buf = tmp;

	p->parity ^= 1;
}

static int ensure_follower(struct nr_img_pipe *p, int width, int height,
			   const struct nr_crop *crop, int ih, int iw,
			   char *err, size_t err_cap)
{
	if (!p->follower_live) {
		if (nr_img_follow_init(&p->follower, p->rt, width, height, crop,
				       iw, ih, err, err_cap) != 0)
			return -1;
		p->follower_live = 1;
	}
	return 0;
}

int nr_img_pipe_supported(const struct nr_img_pipe *p, int width, int height, int vk_format,
			  const struct nr_live_settings *live, int has_interface,
			  int diagnostic, char *reason, size_t reason_cap)
{
	if (!p || !p->rt || !live) {
		set_err(reason, reason_cap, "GPU image pipeline is closed");
		return 0;
	}
	if (nr_img_compose_fallback_reason(vk_format, live->detail_strength,
					   live->colour_strength, has_interface,
					   reason, reason_cap))
		return 0;
	if (!p->rt->input_fp16) {
		set_err(reason, reason_cap, "GPU image preparation requires NR_INPUT_FP16=1");
		return 0;
	}
	if (diagnostic) {
		set_err(reason, reason_cap, "dump/meter diagnostics use the CPU image path");
		return 0;
	}
	if (width < 1 || height < 1 || (uint64_t)width * (uint64_t)height > 0xFFFFFFFFull / 16ull) {
		set_err(reason, reason_cap, "invalid or oversized frame extent");
		return 0;
	}
	if (!nr_profile_find(live->profile)) {
		set_err(reason, reason_cap, "unknown image profile '%s'", live->profile);
		return 0;
	}
	if (!isfinite(live->intensity) || !isfinite(live->temporal) ||
	    !isfinite(live->hold) || !isfinite(live->release) ||
	    !isfinite(live->cut_limit) || !isfinite(live->render_scale) ||
	    live->render_scale < 0.05f || live->render_scale > 1.0f ||
	    live->min_extent < 128 || live->min_extent > 4096) {
		set_err(reason, reason_cap, "invalid live image settings");
		return 0;
	}
	int iw = 0, ih = 0;
	nr_render_extent(width, height, (double)live->render_scale, live->min_extent, &iw, &ih);
	if (iw > width || ih > height) {
		set_err(reason, reason_cap, "GPU image preparation cannot enlarge the active image");
		return 0;
	}
	return 1;
}

int nr_img_pipe_init(struct nr_img_pipe *p, struct nr_rt *rt,
		     const struct nr_safetensors *st, char *err, size_t err_cap)
{
	if (!p || !rt || !st) {
		set_err(err, err_cap, "invalid pipeline arguments");
		return -1;
	}
	memset(p, 0, sizeof(*p));
	p->rt = rt;
	p->st = st;
	p->active_buf = p->inner_buf = -1;
	p->previous_inner_buf = p->previous_active_buf = -1;
	p->previous_neural_buf = p->previous_raw_buf = -1;
	p->history_inner_buf = -1;
	p->mask_buf = -1;
	for (int i = 0; i < NR_FG_MAX_GRAPHS; ++i) p->fg_entries[i].graph_id = -1;

	p->history_swap = env_flag_img("NR_HISTORY_SWAP", 1);
	p->change_metric = env_flag_img("NR_CHANGE_METRIC", 0);
	p->follow_in_compose = env_flag_img("NR_FOLLOW_IN_COMPOSE", 1);
	p->raw_previous = env_flag_img("NR_RAW_PREVIOUS", 1);
	p->join_submits = env_flag_img("NR_ONE_SUBMIT", 1);
	p->frame_in_c = env_flag_img("NR_FRAME_C", 1);

	if (nr_img_stats_init(&p->stats, rt, err, err_cap) != 0) return -1;
	return 0;
}

void nr_img_pipe_reset_history(struct nr_img_pipe *p)
{
	if (!p) return;
	p->history_frames = 0;
	p->c_last_valid = 0;
	fg_destroy_all(p);
}

/* The noise's halves at this field, made once for it (`noise`); NULL where there is no memory
 * for them, and the preparation makes its own. */
static const uint16_t *pipe_noise(struct nr_img_pipe *p, int nh, int nw, int frame_index)
{
	struct nr_noise_kept *slot = &p->noise[0];
	for (int i = 0; i < NR_NOISE_KEPT; ++i) {
		struct nr_noise_kept *k = &p->noise[i];
		if (k->halves && k->h == nh && k->w == nw && k->index == frame_index) {
			k->used = ++p->noise_clock;
			return k->halves;
		}
		if (!k->halves ? slot->halves != NULL : (slot->halves && k->used < slot->used))
			slot = k;
	}
	uint16_t *grown = (uint16_t *)realloc(slot->halves,
					      (size_t)nh * (size_t)nw * 3u * sizeof(uint16_t));
	if (!grown) return NULL;
	slot->halves = grown;
	if (nr_deterministic_noise_f16(nh, nw, frame_index, grown) != 0) {
		free(grown);
		slot->halves = NULL;
		return NULL;
	}
	slot->h = nh;
	slot->w = nw;
	slot->index = frame_index;
	slot->used = ++p->noise_clock;
	return grown;
}

static int pipe_configure(struct nr_img_pipe *p, int width, int height, int vk_format,
			  const struct nr_crop *crop, const struct nr_live_settings *live,
			  char *err, size_t err_cap)
{
	int ah = crop->bottom - crop->top;
	int aw = crop->right - crop->left;
	int iw = 0, ih = 0;
	nr_render_extent(aw, ah, (double)live->render_scale, live->min_extent, &iw, &ih);
	int nw = 0, nh = 0;
	nr_network_geometry(iw, ih, live->min_extent, &nw, &nh);
	if (iw > aw || ih > ah) {
		set_err(err, err_cap, "inner extent larger than active image");
		return -1;
	}

	int same_cfg = p->configured && p->frame_live &&
		       p->cfg_width == width && p->cfg_height == height &&
		       p->cfg_fmt == vk_format &&
		       p->cfg_crop.top == crop->top && p->cfg_crop.bottom == crop->bottom &&
		       p->cfg_crop.left == crop->left && p->cfg_crop.right == crop->right &&
		       p->ih == ih && p->iw == iw && p->net_h == nh && p->net_w == nw;
	if (!same_cfg) {
		/* The network's frame depends on its field alone. A crop, frame size or format that
		 * leaves the field as it was keeps it, its captured commands too, as the Python
		 * daemon keeps its backend's frame (ResidentBackend.frame); another field makes it
		 * again with its weights kept. Before, every change made the frame anew, its
		 * weights uploaded and its commands captured again: 63-78 ms of each frame whose
		 * letterbox came or went, at a field of 448x320 (2026-12-12). */
		int keep = p->frame_live && p->frame.height == nh && p->frame.width == nw;
		pipe_clear_image(p);
		if (!keep) {
			int made = p->frame_live
				? nr_resident_frame_resize(&p->frame, p->rt, p->st, nh, nw, 1, err, err_cap)
				: nr_resident_frame_init(&p->frame, p->rt, p->st, nh, nw, 1, err, err_cap);
			p->frame_live = made == 0;
			if (made != 0) return -1;
			p->frames_made++;
			if (p->frame.weights_uploaded) p->weights_made++;
		}
		if (nr_resident_frame_capture(&p->frame, err, err_cap) < 0) {
			pipe_clear(p);
			return -1;
		}
		if (nr_img_prep_init_noise(&p->prep, p->rt, width, height, vk_format, iw, ih, nw, nh,
					   crop, 0, pipe_noise(p, nh, nw, 0), err, err_cap) != 0) {
			pipe_clear(p);
			return -1;
		}
		p->prep_live = 1;

		uint64_t a3 = (uint64_t)ah * (uint64_t)aw * 12ull;
		uint64_t i3 = (uint64_t)ih * (uint64_t)iw * 12ull;
		uint64_t r4 = (uint64_t)width * (uint64_t)height * 4ull;
		p->active_buf = xmx_buf_create_kind(a3, XMX_BUF_DEVICE);
		p->inner_buf = xmx_buf_create_kind(i3, XMX_BUF_DEVICE);
		p->previous_inner_buf = xmx_buf_create_kind(i3, XMX_BUF_DEVICE);
		p->previous_active_buf = xmx_buf_create_kind(a3, XMX_BUF_DEVICE);
		p->previous_neural_buf = xmx_buf_create_kind(a3, XMX_BUF_DEVICE);
		p->previous_raw_buf = xmx_buf_create_kind(r4, XMX_BUF_DEVICE);
		p->history_inner_buf = xmx_buf_create_kind(i3, XMX_BUF_DEVICE);
		if (p->active_buf < 0 || p->inner_buf < 0 || p->previous_inner_buf < 0 ||
		    p->previous_active_buf < 0 || p->previous_neural_buf < 0 ||
		    p->previous_raw_buf < 0 || p->history_inner_buf < 0) {
			set_err(err, err_cap, "xmx_buf_create(pipeline): %s", xmx_error());
			pipe_clear(p);
			return -1;
		}

		if (nr_img_prep_init(&p->decode, p->rt, width, height, vk_format,
				     aw, ah, aw, ah, crop, 0, 0, err, err_cap) != 0 ||
		    nr_img_prep_init(&p->inner_decode, p->rt, width, height, vk_format,
				     iw, ih, iw, ih, crop, 0, 0, err, err_cap) != 0 ||
		    nr_img_prep_init(&p->history_resize, p->rt, aw, ah, -1,
				     iw, ih, iw, ih, NULL, 0, 0, err, err_cap) != 0) {
			pipe_clear(p);
			return -1;
		}
		p->decode_live = p->inner_decode_live = p->history_resize_live = 1;

		int hch = p->rt->compact_head ? 4 : 16;
		if (nr_img_compose_init(&p->compose, p->rt, width, height, iw, ih, vk_format,
					crop, nw, hch, err, err_cap) != 0) {
			pipe_clear(p);
			return -1;
		}
		p->compose_live = 1;

		p->configured = 1;
		p->cfg_width = width;
		p->cfg_height = height;
		p->cfg_fmt = vk_format;
		p->cfg_crop = *crop;
		p->ih = ih;
		p->iw = iw;
		p->ah = ah;
		p->aw = aw;
		p->net_h = nh;
		p->net_w = nw;
	}

	int same_hkey = p->has_hkey &&
			p->hkey_width == width && p->hkey_height == height &&
			p->hkey_fmt == vk_format &&
			p->hkey_crop.top == crop->top && p->hkey_crop.bottom == crop->bottom &&
			p->hkey_crop.left == crop->left && p->hkey_crop.right == crop->right &&
			strcmp(p->hkey_profile, live->profile) == 0 &&
			p->hkey_ih == ih && p->hkey_iw == iw &&
			p->hkey_raw_mode == p->raw_mode;
	if (!same_hkey) {
		p->history_frames = 0;
		p->has_hkey = 1;
		p->hkey_width = width;
		p->hkey_height = height;
		p->hkey_fmt = vk_format;
		p->hkey_crop = *crop;
		snprintf(p->hkey_profile, sizeof(p->hkey_profile), "%s", live->profile);
		p->hkey_ih = ih;
		p->hkey_iw = iw;
		p->hkey_raw_mode = p->raw_mode;
	}

	const struct nr_profile_desc *prof = nr_profile_find(live->profile);
	float grade[3];
	int has_grade = nr_grade_for(prof->normalized_style, prof->local_tone_strength, grade);
	return nr_img_compose_configure(&p->compose, live->intensity, live->temporal,
					live->hold, live->release,
					p->frame.weights.blend_scale,
					has_grade ? grade : NULL,
					live->temporal > 0.0f ? 1 : 0,
					live->detail_strength, live->colour_strength,
					NR_IMG_DETAIL_RADIUS, err, err_cap);
}

/* ============================================================================
 * Ownership & Frame Graph Helpers
 * ========================================================================== */

static int own_acquire_now(struct nr_gpu_ownership *own, char *err, size_t err_cap)
{
	if (!own || own->acquired || own->taken_only) return 0;
	if (own->external_a >= 0) {
		int failed = own->wait_value
			? xmx_external_acquire_at(own->external_a, own->external_b,
						  own->wait_sem, own->wait_value)
			: xmx_external_acquire(own->external_a, own->external_b, own->wait_sem);
		if (failed) {
			set_err(err, err_cap, "GPU input ownership acquire: %s", xmx_error());
			return -1;
		}
	}
	own->acquired = 1;
	return 0;
}

static int own_record_acquire(struct nr_gpu_ownership *own, char *err, size_t err_cap)
{
	if (!own || own->external_a < 0) return 0;
	if (xmx_rec_external(own->external_a, own->external_b, 0, 0ULL, NULL, 0u) != 0) {
		set_err(err, err_cap, "xmx_rec_external(acquire): %s", xmx_error());
		return -1;
	}
	return 0;
}

static int own_submit_first(struct nr_gpu_ownership *own, char *err, size_t err_cap)
{
	if (!own) return 0;
	int wait = own->external_a >= 0 ? own->wait_sem : -1;
	uint64_t wval = own->external_a >= 0 ? own->wait_value : 0ULL;
	if (xmx_batch_submit(wait, wval, -1, 0ULL) < 0) {
		set_err(err, err_cap, "xmx_batch_submit(first): %s", xmx_error());
		return -1;
	}
	own->acquired = 1;
	return 0;
}

static int own_record_release(struct nr_gpu_ownership *own, char *err, size_t err_cap)
{
	if (!own || own->external_a < 0) return 0;
	const void *stamp = own->stamp_bytes ? own->stamp : NULL;
	if (xmx_rec_external(own->external_a, own->external_b, 1,
			     own->stamp_offset, stamp, own->stamp_bytes) != 0) {
		set_err(err, err_cap, "xmx_rec_external(release): %s", xmx_error());
		return -1;
	}
	return 0;
}

static int own_submit_last(struct nr_gpu_ownership *own, char *err, size_t err_cap)
{
	if (!own) return 0;
	int sig = own->external_a >= 0 ? own->signal_sem : -1;
	uint64_t sval = own->external_a >= 0 ? own->signal_value : 0ULL;
	if (xmx_batch_submit(-1, 0ULL, sig, sval) < 0) {
		set_err(err, err_cap, "xmx_batch_submit(last): %s", xmx_error());
		return -1;
	}
	own->released = 1;
	return 0;
}

static int ensure_fg_ready(struct nr_img_pipe *p, int raw_buf, int out_buf,
			   int width, int height, const struct nr_live_settings *live,
			   int has_follower, char *err, size_t err_cap)
{
	uint32_t iw = (uint32_t)p->iw, ih = (uint32_t)p->ih;
	uint32_t aw = (uint32_t)p->aw, ah = (uint32_t)p->ah;
	uint32_t nw = (uint32_t)p->net_w, nh = (uint32_t)p->net_h;
	uint32_t ch = p->rt->compact_head ? 4u : 16u;

	int raw_cut = (p->raw_mode && p->aw == p->iw && p->ah == p->ih && !has_follower) ? 1 : 0;
	uint32_t cut_cnt = raw_cut ? ((iw * ih + 1023u) / 1024u) : ((iw * ih * 3u + 1023u) / 1024u);
	uint32_t chg_cnt = (aw * ah * 3u + 1023u) / 1024u;
	uint32_t head_cnt = (nw * nh * ch + 1023u) / 1024u;
	uint32_t fsh_cnt = (iw * ih + 1023u) / 1024u;
	uint32_t fap_cnt = (iw * ih * 3u + 1023u) / 1024u;

	struct nr_stats_slot *sc = nr_img_stats_ensure_slot(&p->stats, "cut", cut_cnt, err, err_cap);
	struct nr_stats_slot *sg = nr_img_stats_ensure_slot(&p->stats, "change", chg_cnt, err, err_cap);
	struct nr_stats_slot *sh = nr_img_stats_ensure_slot(&p->stats, "head", head_cnt, err, err_cap);
	if (!sc || !sg || !sh) return -1;

	int slot_bufs[NR_STATS_MAX_SLOTS * 2];
	int scount = 0;
	slot_bufs[scount++] = sc->partials_buf; slot_bufs[scount++] = sc->scalars_buf;
	slot_bufs[scount++] = sg->partials_buf; slot_bufs[scount++] = sg->scalars_buf;
	slot_bufs[scount++] = sh->partials_buf; slot_bufs[scount++] = sh->scalars_buf;

	if (has_follower) {
		struct nr_stats_slot *sf1 = nr_img_stats_ensure_slot(&p->stats, "follow_share", fsh_cnt, err, err_cap);
		struct nr_stats_slot *sf2 = nr_img_stats_ensure_slot(&p->stats, "follow_apart", fap_cnt, err, err_cap);
		if (!sf1 || !sf2) return -1;
		slot_bufs[scount++] = sf1->partials_buf; slot_bufs[scount++] = sf1->scalars_buf;
		slot_bufs[scount++] = sf2->partials_buf; slot_bufs[scount++] = sf2->scalars_buf;
	}

	uint32_t max_out = 8u;
	if ((uint32_t)(width + height) > max_out) max_out = (uint32_t)(width + height);
	if (cut_cnt > max_out) max_out = cut_cnt;
	if (chg_cnt > max_out) max_out = chg_cnt;
	if (nr_img_stats_ensure_output(&p->stats, max_out, err, err_cap) != 0) return -1;

	p->c_last_cut_count = cut_cnt;
	p->c_last_change_count = chg_cnt;
	p->c_last_follow_share_count = fsh_cnt;
	p->c_last_follow_apart_count = fap_cnt;

	uint64_t raw_gen = xmx_buf_generation(raw_buf);
	uint64_t out_gen = out_buf >= 0 ? xmx_buf_generation(out_buf) : 0ULL;
	uint64_t stats_out_gen = xmx_buf_generation(p->stats.output_buf);
	uint64_t slot_gens[NR_STATS_MAX_SLOTS * 2];
	int gens_live = raw_gen != 0ULL && (out_buf < 0 || out_gen != 0ULL) && stats_out_gen != 0ULL;
	for (int i = 0; i < scount; ++i) {
		slot_gens[i] = xmx_buf_generation(slot_bufs[i]);
		if (slot_gens[i] == 0ULL) gens_live = 0;
	}

	int temporal = live->temporal > 0.0f ? 1 : 0;
	int detailed = (p->compose.detail_strength != 1.0f || p->compose.colour_strength != 1.0f);
	int valid = p->fg_valid && gens_live &&
		    p->fg_raw_buf == raw_buf && p->fg_raw_gen == raw_gen &&
		    p->fg_out_buf == out_buf && p->fg_out_gen == out_gen &&
		    p->fg_width == p->cfg_width && p->fg_height == p->cfg_height &&
		    p->fg_fmt == p->cfg_fmt &&
		    p->fg_crop.top == p->cfg_crop.top && p->fg_crop.bottom == p->cfg_crop.bottom &&
		    p->fg_crop.left == p->cfg_crop.left && p->fg_crop.right == p->cfg_crop.right &&
		    p->fg_ih == p->ih && p->fg_iw == p->iw &&
		    p->fg_net_h == p->net_h && p->fg_net_w == p->net_w &&
		    strcmp(p->fg_profile, live->profile) == 0 &&
		    p->fg_raw_mode == p->raw_mode && p->fg_change_metric == p->change_metric &&
		    p->fg_temporal == temporal && p->fg_keep_neural == p->compose.keep_neural &&
		    p->fg_has_grade == p->compose.has_grade && p->fg_detailed == detailed &&
		    p->fg_has_stats_key == p->stats.key_valid &&
		    memcmp(&p->fg_stats_bounds, &p->stats.bounds, sizeof(p->stats.bounds)) == 0 &&
		    p->fg_has_follower == (has_follower ? 1 : 0) &&
		    p->fg_stats_out_buf == p->stats.output_buf &&
		    p->fg_stats_out_gen == stats_out_gen &&
		    p->fg_slot_count == scount &&
		    memcmp(p->fg_slot_bufs, slot_bufs, (size_t)scount * sizeof(int)) == 0 &&
		    memcmp(p->fg_slot_gens, slot_gens, (size_t)scount * sizeof(uint64_t)) == 0;

	if (!valid) {
		fg_destroy_all(p);
		p->fg_valid = 1;
		p->fg_raw_buf = raw_buf;
		p->fg_raw_gen = raw_gen;
		p->fg_out_buf = out_buf;
		p->fg_out_gen = out_gen;
		p->fg_width = p->cfg_width;
		p->fg_height = p->cfg_height;
		p->fg_fmt = p->cfg_fmt;
		p->fg_crop = p->cfg_crop;
		p->fg_ih = p->ih;
		p->fg_iw = p->iw;
		p->fg_net_h = p->net_h;
		p->fg_net_w = p->net_w;
		snprintf(p->fg_profile, sizeof(p->fg_profile), "%s", live->profile);
		p->fg_raw_mode = p->raw_mode;
		p->fg_change_metric = p->change_metric;
		p->fg_temporal = temporal;
		p->fg_keep_neural = p->compose.keep_neural;
		p->fg_has_grade = p->compose.has_grade;
		p->fg_detailed = detailed;
		p->fg_has_stats_key = p->stats.key_valid;
		p->fg_stats_bounds = p->stats.bounds;
		p->fg_has_follower = has_follower ? 1 : 0;
		p->fg_stats_out_buf = p->stats.output_buf;
		p->fg_stats_out_gen = stats_out_gen;
		p->fg_slot_count = scount;
		memcpy(p->fg_slot_bufs, slot_bufs, (size_t)scount * sizeof(int));
		memcpy(p->fg_slot_gens, slot_gens, (size_t)scount * sizeof(uint64_t));
	}
	return 0;
}

static int record_first_pass(struct nr_img_pipe *p, int raw_buf, int width, int height,
			     int cut, uint64_t motion_addr, char *err, size_t err_cap)
{
	if (nr_img_stats_record_region_check(&p->stats, raw_buf, width, height, err, err_cap) != 0)
		return -1;
	if (!p->raw_mode || p->change_metric) {
		if (nr_img_prep_record_resample(&p->decode, raw_buf, p->active_buf, err, err_cap) != 0)
			return -1;
	}
	int same_inner = (p->aw == p->iw && p->ah == p->ih);
	int raw_cut = (p->raw_mode && same_inner && motion_addr == 0ULL) ? 1 : 0;
	int reuse_active = (same_inner && (!p->raw_mode || p->change_metric)) ? 1 : 0;
	if (!raw_cut && !reuse_active) {
		if (nr_img_prep_record_resample(&p->inner_decode, raw_buf, p->inner_buf, err, err_cap) != 0)
			return -1;
	}
	if (motion_addr != 0ULL) {
		int hist_in = reuse_active ? p->previous_neural_buf : -1;
		int prev_in = reuse_active ? p->previous_active_buf : p->previous_inner_buf;
		int cur_in = reuse_active ? p->active_buf : p->inner_buf;
		if (!reuse_active) {
			if (nr_img_prep_record_resample(&p->history_resize, p->previous_neural_buf,
							p->follower.resampled_buf, err, err_cap) != 0)
				return -1;
		}
		if (nr_img_follow_record_direct(&p->follower, motion_addr, p->previous_neural_buf,
						p->previous_active_buf, p->active_buf,
						hist_in, prev_in, cur_in, 0, err, err_cap) != 0)
			return -1;
		return nr_img_follow_record_cut(&p->follower, &p->stats, cur_in, err, err_cap);
	}
	if (cut) {
		if (raw_cut) {
			return nr_img_stats_record_raw_delta(&p->stats, raw_buf, p->previous_raw_buf,
							     width, height, &p->cfg_crop, p->cfg_fmt,
							     "cut", err, err_cap);
		}
		int cur_in = reuse_active ? p->active_buf : p->inner_buf;
		int prev_in = reuse_active ? p->previous_active_buf : p->previous_inner_buf;
		return nr_img_stats_record_delta(&p->stats, cur_in, prev_in,
						 p->iw, p->ih, 3, "cut", err, err_cap);
	}
	return 0;
}

static int record_pre_pass(struct nr_img_pipe *p, int raw_buf,
			   const struct nr_live_settings *live,
			   int history, int follow, char *err, size_t err_cap)
{
	if (xmx_rec_timestamp(0) != 0) {
		set_err(err, err_cap, "xmx_rec_timestamp(0): %s", xmx_error());
		return -1;
	}
	int same_hist = (p->aw == p->iw && p->ah == p->ih);
	if (history && !follow && !same_hist) {
		if (nr_img_prep_record_resample(&p->history_resize, p->previous_neural_buf,
						p->history_inner_buf, err, err_cap) != 0)
			return -1;
	}
	int hist_arg = history ? (follow ? p->follower.inner_buf
					 : (same_hist ? p->previous_neural_buf : p->history_inner_buf)) : -1;
	const struct nr_profile_desc *prof = nr_profile_find(live->profile);
	if (nr_img_prep_record(&p->prep, raw_buf, nr_resident_frame_input_buf(&p->frame),
			       hist_arg, prof->normalized_style,
			       prof->local_tone_strength, prof->local_structure_strength,
			       prof->has_automatic_mask, prof->skin_structure_strength,
			       prof->automatic_mask_structure_strength, err, err_cap) != 0)
		return -1;
	if (xmx_rec_timestamp(1) != 0) {
		set_err(err, err_cap, "xmx_rec_timestamp(1): %s", xmx_error());
		return -1;
	}
	return 0;
}

static int record_post_pass(struct nr_img_pipe *p, int raw_buf, int out_buf,
			    int width, int height, const struct nr_live_settings *live,
			    int history, uint64_t motion_addr, char *err, size_t err_cap)
{
	if (xmx_rec_timestamp(2) != 0) {
		set_err(err, err_cap, "xmx_rec_timestamp(2): %s", xmx_error());
		return -1;
	}
	int head_buf = nr_resident_frame_head_buf(&p->frame);
	int hch = p->rt->compact_head ? 4 : 16;
	if (nr_img_stats_record_nonfinite(&p->stats, head_buf, p->net_w, p->net_h,
					  hch, "head", err, err_cap) != 0)
		return -1;
	if (history && motion_addr != 0ULL) {
		if (nr_img_compose_record(&p->compose, raw_buf, head_buf,
					  p->previous_neural_buf, p->previous_active_buf,
					  out_buf, p->change_metric, motion_addr, NR_IMG_STALE,
					  0, NULL, err, err_cap) != 0)
			return -1;
	} else {
		int hbuf = history ? p->previous_neural_buf : -1;
		int pbuf = history ? (p->raw_mode ? p->previous_raw_buf : p->previous_active_buf) : -1;
		int praw = (p->raw_mode && history) ? ((live->temporal > 0.0f) ? 2 : 1) : 0;
		if (nr_img_compose_record(&p->compose, raw_buf, head_buf, hbuf, pbuf,
					  out_buf, p->change_metric, 0ULL, 0.0f,
					  praw, NULL, err, err_cap) != 0)
			return -1;
	}
	if (p->raw_mode && live->temporal > 0.0f && !(history && motion_addr == 0ULL)) {
		if (xmx_rec_copy(raw_buf, p->previous_raw_buf,
				 (uint64_t)width * (uint64_t)height * 4ull, 0ULL, 0ULL) != 0) {
			set_err(err, err_cap, "xmx_rec_copy(previous_raw): %s", xmx_error());
			return -1;
		}
	}
	if (p->change_metric) {
		if (nr_img_stats_record_delta(&p->stats, p->compose.composed_buf, p->active_buf,
					      p->aw, p->ah, 3, "change", err, err_cap) != 0)
			return -1;
	}
	if (xmx_rec_timestamp(3) != 0) {
		set_err(err, err_cap, "xmx_rec_timestamp(3): %s", xmx_error());
		return -1;
	}
	return 0;
}

static int fg_get_or_capture(struct nr_img_pipe *p, int kind, int parity, int flag,
			     uint64_t motion_val, int raw_buf, int out_buf,
			     int width, int height, const struct nr_live_settings *live,
			     char *err, size_t err_cap)
{
	for (int i = 0; i < NR_FG_MAX_GRAPHS; ++i) {
		struct nr_fg_entry *e = &p->fg_entries[i];
		if (e->valid && e->kind == kind && e->parity == parity &&
		    e->flag == flag && e->motion == motion_val)
			return e->graph_id;
	}
	int slot = -1;
	for (int i = 0; i < NR_FG_MAX_GRAPHS; ++i) {
		if (!p->fg_entries[i].valid) { slot = i; break; }
	}
	if (slot < 0) {
		/* Reset cache on rare dynamic motion address turnover */
		fg_destroy_all(p);
		p->fg_valid = 1;
		slot = 0;
	}
	if (xmx_begin() != 0) {
		set_err(err, err_cap, "xmx_begin(capture): %s", xmx_error());
		return -1;
	}
	int rc = 0;
	if (kind == NR_FG_FIRST) {
		rc = record_first_pass(p, raw_buf, width, height, flag, motion_val, err, err_cap);
	} else if (kind == NR_FG_PRE) {
		rc = record_pre_pass(p, raw_buf, live, flag, motion_val != 0ULL, err, err_cap);
	} else {
		rc = record_post_pass(p, raw_buf, out_buf, width, height, live, flag, motion_val, err, err_cap);
	}
	if (rc != 0) {
		xmx_abort();
		return -1;
	}
	int gid = xmx_graph_capture();
	if (gid < 0) {
		xmx_abort();
		set_err(err, err_cap, "xmx_graph_capture: %s", xmx_error());
		return -1;
	}
	struct nr_fg_entry *dst = &p->fg_entries[slot];
	dst->valid = 1;
	dst->kind = kind;
	dst->parity = parity;
	dst->flag = flag;
	dst->motion = motion_val;
	dst->graph_id = gid;
	return gid;
}

static void record_c_figures(struct nr_img_pipe *p, const struct xmx_frame_result *res,
			     double host_ms, int has_change, double change,
			     const struct nr_crop *crop, double metadata_ms,
			     int follow, int cut_over)
{
	double pre_ms = (res->stamps[1] - res->stamps[0]) / 1e6;
	double net_ms = (res->stamps[2] - res->stamps[1]) / 1e6;
	double post_ms = (res->stamps[3] - res->stamps[2]) / 1e6;
	p->last.preprocess_ms = host_ms + pre_ms;
	p->last.network_ms = net_ms;
	p->last.compose_ms = post_ms;
	p->last.metadata_history_ms = metadata_ms;
	p->last.network_w = p->net_w;
	p->last.network_h = p->net_h;
	p->last.has_change = has_change;
	p->last.change = change;
	p->last.cut = res->cut;
	p->last.history = res->history ? 1 : 0;
	p->last.motion = follow ? 1 : 0;
	p->last.crop = *crop;
	p->last.cut_over = cut_over ? 1 : 0;
	p->last.joined = 1;
	p->last.in_c = 1;
}

static int pipe_c_exact(struct nr_img_pipe *p, struct xmx_frame_args *a,
			struct xmx_frame_result *res, const struct nr_live_settings *live,
			uint64_t motion_addr, char *err, size_t err_cap)
{
	int game_reset = a->game_reset;
	int kept = 0;
	double exact = 0.0;
	if (a->follow) {
		p->follower.pending_motion = motion_addr;
		p->follower.pending_neural = p->previous_neural_buf;
		p->follower.pending_previous = p->previous_active_buf;
		p->follower.pending_active = p->active_buf;
		p->follower.active_done = 0;
		int has_cut = 0;
		double cut = 0.0;
		if (nr_img_follow_eval_cut(&p->follower, &p->stats, (double)live->cut_limit,
					   &has_cut, &cut, err, err_cap) != 0)
			return -1;
		kept = (game_reset != 1 && has_cut &&
			(cut <= (double)live->cut_limit || game_reset == 0));
		exact = has_cut ? cut : 0.0;
	} else {
		struct nr_stats_slot *sc = find_slot(&p->stats, "cut");
		if (!sc) {
			set_err(err, err_cap, "missing cut slot for exact fallback");
			return -1;
		}
		if (nr_img_stats_exact_delta(&p->stats, a->cut_elements, a->cut_count,
					     sc->partials_buf, &exact, err, err_cap) != 0)
			return -1;
		kept = (live->temporal > 0.0f && p->history_frames > 0 &&
			exact <= (double)live->cut_limit && game_reset != 1);
	}
	if (xmx_frame_second(a, kept, res) != 0) {
		set_err(err, err_cap, "xmx_frame_second: %s", xmx_error());
		return -1;
	}
	res->cut = exact;
	return 0;
}

static int pipe_c_done(struct nr_img_pipe *p, int raw_buf, int width, int height, int vk_format,
		       const struct nr_live_settings *live, int out_buf, int game_reset,
		       struct nr_gpu_ownership *own, const struct xmx_frame_args *a,
		       const struct xmx_frame_result *res, const struct nr_crop *crop,
		       double started_ms, double called_ms, uint64_t motion_addr,
		       int *out_result_buf, char *err, size_t err_cap)
{
	p->c_last_valid = 0;
	if (res->status == 1) {
		p->stats.key_valid = 0;
		struct nr_gpu_ownership taken;
		memset(&taken, 0, sizeof(taken));
		taken.taken_only = 1;
		taken.acquired = 1;
		int rc = nr_img_pipe_process(p, raw_buf, width, height, vk_format, live,
					     motion_addr, out_buf, game_reset,
					     motion_addr != 0ULL, &taken,
					     out_result_buf, err, err_cap);
		if (own && taken.released) own->released = 1;
		return rc;
	}
	int history = res->history ? 1 : 0;
	if (!history) p->history_frames = 0;
	if (res->status == 2) {
		p->history_frames = 0;
		set_err(err, err_cap, "GPU network head contains nonfinite values; original frame retained");
		return -1;
	}
	double change = 0.0;
	int has_change = 0;
	if (p->change_metric) {
		has_change = 1;
		if (res->change_exact) {
			struct nr_stats_slot *sg = find_slot(&p->stats, "change");
			if (!sg || nr_img_stats_exact_delta(&p->stats, a->change_elements,
							    a->change_count, sg->partials_buf,
							    &change, err, err_cap) != 0)
				return -1;
		} else {
			change = res->change;
		}
	}
	double done_ms = now_ms();
	if (live->temporal > 0.0f) pipe_trade(p);
	p->history_frames = live->temporal > 0.0f ? (p->history_frames + 1) : 0;
	int follow = a->follow ? 1 : 0;
	int cut_over = (history && res->cut > (double)live->cut_limit) ? 1 : 0;
	double post_ms = now_ms() - done_ms;
	record_c_figures(p, res, (called_ms - started_ms) + res->first_ms,
			 has_change, change, crop, post_ms, follow, cut_over);

	/* Snapshot steady C-frame metadata for nr_img_pipe_serve_table */
	p->c_last_valid = 1;
	p->c_last_args = *a;
	p->c_last_raw_buf = raw_buf;
	p->c_last_out_buf = out_buf;
	p->c_last_width = width;
	p->c_last_height = height;
	p->c_last_fmt = vk_format;
	p->c_last_crop = *crop;
	p->c_last_ih = p->ih;
	p->c_last_iw = p->iw;
	p->c_last_ah = p->ah;
	p->c_last_aw = p->aw;
	p->c_last_motion = motion_addr;

	if (out_result_buf) *out_result_buf = (out_buf >= 0) ? out_buf : p->compose.encoded_buf;
	return 0;
}

static int run_frame_in_c(struct nr_img_pipe *p, int raw_buf, int width, int height,
			  int vk_format, const struct nr_live_settings *live,
			  int out_buf, int game_reset, struct nr_gpu_ownership *own,
			  int net_graph, const struct nr_crop *crop,
			  double started_ms, uint64_t motion_addr,
			  int *out_result_buf, char *err, size_t err_cap)
{
	if (motion_addr != 0ULL) {
		if (ensure_follower(p, width, height, crop, p->ih, p->iw, err, err_cap) != 0)
			return -1;
	}
	if (ensure_fg_ready(p, raw_buf, out_buf, width, height, live,
			    motion_addr != 0ULL, err, err_cap) != 0)
		return -1;
	int parity = p->parity;
	int cut = p->history_frames > 0 ? 1 : 0;
	int follow = (motion_addr != 0ULL && live->temporal > 0.0f && cut) ? 1 : 0;
	uint64_t fmot = follow ? motion_addr : 0ULL;

	int first_gid = fg_get_or_capture(p, NR_FG_FIRST, parity, cut, fmot,
					  raw_buf, out_buf, width, height, live, err, err_cap);
	if (first_gid < 0) return -1;

	int pre_gids[2] = { -1, -1 }, post_gids[2] = { -1, -1 };
	for (int h = 0; h < 2; ++h) {
		pre_gids[h] = fg_get_or_capture(p, NR_FG_PRE, parity, h,
						(follow && h) ? 1ULL : 0ULL,
						raw_buf, out_buf, width, height, live, err, err_cap);
		post_gids[h] = fg_get_or_capture(p, NR_FG_POST, parity, h,
						 h ? fmot : 0ULL,
						 raw_buf, out_buf, width, height, live, err, err_cap);
		if (pre_gids[h] < 0 || post_gids[h] < 0) return -1;
	}

	struct xmx_frame_args a;
	memset(&a, 0, sizeof(a));
	a.first = first_gid;
	a.net = net_graph;
	a.pre[0] = pre_gids[0]; a.pre[1] = pre_gids[1];
	a.post[0] = post_gids[0]; a.post[1] = post_gids[1];
	a.a = (own && own->external_a >= 0) ? own->external_a : -1;
	a.b = (own && own->external_b >= 0) ? own->external_b : -1;
	a.wait = (own && own->external_a >= 0) ? own->wait_sem : -1;
	a.signal = (own && own->external_a >= 0) ? own->signal_sem : -1;
	a.wait_value = own ? own->wait_value : 0ULL;
	a.signal_value = own ? own->signal_value : 0ULL;
	if (own && own->stamp_bytes > 0u) {
		uint32_t nb = own->stamp_bytes <= sizeof(a.stamp) ? own->stamp_bytes : (uint32_t)sizeof(a.stamp);
		a.stamp_offset = own->stamp_offset;
		a.stamp_bytes = nb;
		memcpy(a.stamp, own->stamp, nb);
	}
	a.region = p->stats.output_buf;
	struct nr_stats_slot *scut = find_slot(&p->stats, "cut");
	struct nr_stats_slot *shd = find_slot(&p->stats, "head");
	struct nr_stats_slot *sch = find_slot(&p->stats, "change");
	a.cut = cut && scut ? scut->scalars_buf : -1;
	a.cut_count = p->c_last_cut_count;
	a.cut_elements = (uint64_t)p->iw * (uint64_t)p->ih * 3ull;
	a.cut_limit = (double)live->cut_limit;
	a.nonfinite = shd ? shd->scalars_buf : -1;
	a.change = (p->change_metric && sch) ? sch->scalars_buf : -1;
	a.change_count = p->c_last_change_count;
	a.change_elements = (uint64_t)p->aw * (uint64_t)p->ah * 3ull;
	a.temporal = live->temporal > 0.0f ? 1 : 0;
	a.history_frames = p->history_frames;
	a.game_reset = game_reset;
	a.share = -1;
	if (follow) {
		struct nr_stats_slot *sf1 = find_slot(&p->stats, "follow_share");
		struct nr_stats_slot *sf2 = find_slot(&p->stats, "follow_apart");
		a.follow = 1;
		a.cut = sf2 ? sf2->scalars_buf : -1;
		a.share = sf1 ? sf1->scalars_buf : -1;
		a.cut_count = p->c_last_follow_apart_count;
		a.cut_elements = (uint64_t)p->iw * (uint64_t)p->ih * 3ull;
		a.share_count = p->c_last_follow_share_count;
		a.share_elements = (uint64_t)p->iw * (uint64_t)p->ih;
	}

	struct xmx_frame_result res;
	memset(&res, 0, sizeof(res));
	double called_ms = now_ms();
	int run_rc = xmx_frame_run(&a, &res);
	if (own) {
		if (res.stage >= 1) own->acquired = 1;
		if (res.stage >= 2) own->released = 1;
	}
	if (run_rc != 0) {
		set_err(err, err_cap, "xmx_frame_run: %s", xmx_error());
		return -1;
	}
	if (res.status == 3) {
		if (pipe_c_exact(p, &a, &res, live, motion_addr, err, err_cap) != 0)
			return -1;
	}
	return pipe_c_done(p, raw_buf, width, height, vk_format, live, out_buf,
			   game_reset, own, &a, &res, crop, started_ms, called_ms,
			   motion_addr, out_result_buf, err, err_cap);
}

static int frame_layout_ok(void)
{
	int expected = (int)(sizeof(struct xmx_frame_args) * 1000u + sizeof(struct xmx_frame_result));
	return xmx_frame_sizes() == expected;
}

static int pipe_interface(struct nr_img_pipe *p, const uint8_t *ui_mask, int width, int height,
			  char *err, size_t err_cap);

int nr_img_pipe_process(struct nr_img_pipe *p, int raw_buf, int width, int height,
			int vk_format, const struct nr_live_settings *live,
			uint64_t motion_addr, int out_buf, int game_reset,
			int motion_session, struct nr_gpu_ownership *own,
			int *out_result_buf, char *err, size_t err_cap)
{
	if (!p || !live) {
		set_err(err, err_cap, "GPU image pipeline is closed");
		return -1;
	}
	/* The interface mask is this call's alone, and a host frame's: a shared one has none. */
	const uint8_t *ui_mask = p->ui_mask;
	p->ui_mask = NULL;
	p->interface_count = 0;
	p->interface_area = 0;
	uint64_t area = 0;
	if (ui_mask && own && (own->enabled || own->taken_only)) {
		set_err(err, err_cap, "an interface mask comes with a host frame, not a shared one");
		return -1;
	}
	if (!nr_img_pipe_supported(p, width, height, vk_format, live, ui_mask != NULL, 0,
				   err, err_cap))
		return -1;

	p->c_last_valid = 0;
	p->raw_mode = (p->raw_previous && !motion_session && motion_addr == 0ULL) ? 1 : 0;

	double started_ms = now_ms();
	struct nr_crop crop;
	int check = nr_img_stats_cached_region(&p->stats, width, height, vk_format, &crop);
	int configured = 0;
	int net_graph = -1;

	if (own && (own->enabled || own->taken_only)) {
		if (own->enabled && p->join_submits && check) {
			if (pipe_configure(p, width, height, vk_format, &crop, live, err, err_cap) != 0)
				goto fail;
			configured = 1;
			net_graph = p->frame.captured_graph;
		}
		if (own->enabled && net_graph >= 0 && p->frame_in_c &&
		    (motion_addr == 0ULL || p->follow_in_compose) &&
		    p->history_swap && frame_layout_ok()) {
			int rc = run_frame_in_c(p, raw_buf, width, height, vk_format, live,
						out_buf, game_reset, own, net_graph, &crop,
						started_ms, motion_addr, out_result_buf, err, err_cap);
			if (rc != 0) goto fail;
			return 0;
		}
		if (net_graph < 0) {
			if (own_acquire_now(own, err, err_cap) != 0) goto fail;
		}
	}

	if (!check) {
		if (nr_img_stats_find_region(&p->stats, raw_buf, width, height, vk_format,
					     &crop, err, err_cap) != 0)
			goto fail;
	}

	int first_iter = 1;
	int follow = 0;
	for (;;) {
		if (!configured) {
			if (pipe_configure(p, width, height, vk_format, &crop, live, err, err_cap) != 0)
				goto fail;
		}
		configured = 0;
		follow = (motion_addr != 0ULL && live->temporal > 0.0f && p->history_frames > 0) ? 1 : 0;
		if (follow) {
			if (ensure_follower(p, width, height, &crop, p->ih, p->iw, err, err_cap) != 0)
				goto fail;
		}
		if (xmx_begin() != 0) {
			set_err(err, err_cap, "xmx_begin(decode): %s", xmx_error());
			goto fail;
		}
		int joined_first = (net_graph >= 0 && first_iter) ? 1 : 0;
		if (joined_first && own_record_acquire(own, err, err_cap) != 0) {
			xmx_abort(); goto fail;
		}
		if (check && nr_img_stats_record_region_check(&p->stats, raw_buf, width, height, err, err_cap) != 0) {
			xmx_abort(); goto fail;
		}
		if (!p->raw_mode || p->change_metric) {
			if (nr_img_prep_record_resample(&p->decode, raw_buf, p->active_buf, err, err_cap) != 0) {
				xmx_abort(); goto fail;
			}
		}
		int same_inner = (p->aw == p->iw && p->ah == p->ih);
		int raw_cut = (p->raw_mode && same_inner && !follow) ? 1 : 0;
		int reuse_active = (same_inner && (!p->raw_mode || p->change_metric)) ? 1 : 0;
		if (!raw_cut && !reuse_active) {
			if (nr_img_prep_record_resample(&p->inner_decode, raw_buf, p->inner_buf, err, err_cap) != 0) {
				xmx_abort(); goto fail;
			}
		}
		if (follow) {
			int hist_in = reuse_active ? p->previous_neural_buf : -1;
			int prev_in = reuse_active ? p->previous_active_buf : p->previous_inner_buf;
			int cur_in = reuse_active ? p->active_buf : p->inner_buf;
			if (!reuse_active &&
			    nr_img_prep_record_resample(&p->history_resize, p->previous_neural_buf,
							p->follower.resampled_buf, err, err_cap) != 0) {
				xmx_abort(); goto fail;
			}
			if (nr_img_follow_record_direct(&p->follower, motion_addr,
							p->previous_neural_buf, p->previous_active_buf,
							p->active_buf, hist_in, prev_in,
							cur_in, !p->follow_in_compose, err, err_cap) != 0 ||
			    nr_img_follow_record_cut(&p->follower, &p->stats, cur_in, err, err_cap) != 0) {
				xmx_abort(); goto fail;
			}
		} else if (p->history_frames > 0) {
			int cur_in = reuse_active ? p->active_buf : p->inner_buf;
			int prev_in = reuse_active ? p->previous_active_buf : p->previous_inner_buf;
			int drc = raw_cut
				? nr_img_stats_record_raw_delta(&p->stats, raw_buf, p->previous_raw_buf,
								width, height, &crop, vk_format,
								"cut", err, err_cap)
				: nr_img_stats_record_delta(&p->stats, cur_in, prev_in,
							    p->iw, p->ih, 3, "cut", err, err_cap);
			if (drc != 0) {
				xmx_abort(); goto fail;
			}
		}
		int sub_rc = joined_first ? own_submit_first(own, err, err_cap)
					  : (xmx_submit() < 0 ? (set_err(err, err_cap, "xmx_submit(decode): %s", xmx_error()), -1) : 0);
		if (sub_rc != 0) { xmx_abort(); goto fail; }
		first_iter = 0;

		if (!check) break;
		int holds = 0;
		if (nr_img_stats_eval_region_check(&p->stats, &holds, err, err_cap) != 0) goto fail;
		if (holds) break;
		if (nr_img_stats_find_region(&p->stats, raw_buf, width, height, vk_format,
					     &crop, err, err_cap) != 0)
			goto fail;
		check = 0;
	}

	if (net_graph >= 0) net_graph = p->frame.captured_graph;

	double cut = 0.0;
	int history = 0;
	if (follow) {
		int has_cut = 0;
		if (nr_img_follow_eval_cut(&p->follower, &p->stats, (double)live->cut_limit,
					   &has_cut, &cut, err, err_cap) != 0)
			goto fail;
		history = (game_reset != 1 && has_cut &&
			   (cut <= (double)live->cut_limit || game_reset == 0)) ? 1 : 0;
		if (!has_cut) cut = 0.0;
	} else {
		if (p->history_frames > 0) {
			int raw_cut = (p->raw_mode && p->aw == p->iw && p->ah == p->ih) ? 1 : 0;
			int erc = raw_cut
				? nr_img_stats_eval_raw_delta(&p->stats, p->aw, p->ah, "cut", 1,
							      (double)live->cut_limit, &cut, err, err_cap)
				: nr_img_stats_eval_delta(&p->stats, p->iw, p->ih, 3, "cut", 1,
							  (double)live->cut_limit, &cut, err, err_cap);
			if (erc != 0)
				goto fail;
		}
		history = (live->temporal > 0.0f && p->history_frames > 0 &&
			   cut <= (double)live->cut_limit && game_reset != 1) ? 1 : 0;
	}
	int cut_over = (history && cut > (double)live->cut_limit) ? 1 : 0;
	if (!history) p->history_frames = 0;

	/* The interface mask, set before the recording: the composer's settings take its address
	 * and the count past which it is dropped, for this frame's active region. */
	if (ui_mask) {
		if (pipe_interface(p, ui_mask, width, height, err, err_cap) != 0) goto fail;
		area = (uint64_t)(crop.bottom - crop.top) * (uint64_t)(crop.right - crop.left);
		if (nr_img_compose_set_mask(&p->compose, p->mask_buf, nr_interface_limit(area),
					    err, err_cap) != 0)
			goto fail;
	}

	if (xmx_begin() != 0) {
		set_err(err, err_cap, "xmx_begin(prep): %s", xmx_error());
		goto fail;
	}
	if (net_graph >= 0 && xmx_rec_timestamp(0) != 0) {
		xmx_abort(); set_err(err, err_cap, "xmx_rec_timestamp(0): %s", xmx_error()); goto fail;
	}
	int same_hist = (p->aw == p->iw && p->ah == p->ih);
	if (history && !follow && !same_hist) {
		if (nr_img_prep_record_resample(&p->history_resize, p->previous_neural_buf,
						p->history_inner_buf, err, err_cap) != 0) {
			xmx_abort(); goto fail;
		}
	}
	int hist_arg = history ? (follow ? p->follower.inner_buf
					 : (same_hist ? p->previous_neural_buf : p->history_inner_buf)) : -1;
	const struct nr_profile_desc *prof = nr_profile_find(live->profile);
	if (nr_img_prep_record(&p->prep, raw_buf, nr_resident_frame_input_buf(&p->frame),
			       hist_arg, prof->normalized_style,
			       prof->local_tone_strength, prof->local_structure_strength,
			       prof->has_automatic_mask, prof->skin_structure_strength,
			       prof->automatic_mask_structure_strength, err, err_cap) != 0) {
		xmx_abort(); goto fail;
	}

	double prepared_ms = 0.0, ran_ms = 0.0;
	int head_buf = nr_resident_frame_head_buf(&p->frame);
	if (net_graph >= 0) {
		if (xmx_rec_timestamp(1) != 0 || xmx_batch_cut() != 0 ||
		    xmx_batch_graph(net_graph) != 0 || xmx_begin() != 0 ||
		    xmx_rec_timestamp(2) != 0) {
			xmx_abort();
			set_err(err, err_cap, "batch graph join: %s", xmx_error());
			goto fail;
		}
	} else {
		if (xmx_submit() < 0) {
			xmx_abort();
			set_err(err, err_cap, "xmx_submit(prep): %s", xmx_error());
			goto fail;
		}
		prepared_ms = now_ms();
		if (nr_resident_frame_run(&p->frame, NULL, NULL, NULL, err, err_cap) != 0)
			goto fail;
		ran_ms = now_ms();
		if (xmx_begin() != 0) {
			set_err(err, err_cap, "xmx_begin(compose): %s", xmx_error());
			goto fail;
		}
	}

	int hch = p->rt->compact_head ? 4 : 16;
	if (nr_img_stats_record_nonfinite(&p->stats, head_buf, p->net_w, p->net_h,
					  hch, "head", err, err_cap) != 0) {
		xmx_abort(); goto fail;
	}
	if (ui_mask && nr_img_stats_record_interface(&p->stats, p->mask_buf, width, height, &crop,
						       err, err_cap) != 0) {
		xmx_abort(); goto fail;
	}

	int encoded_buf = -1;
	int rec_rc = 0;
	p->compose.masked = ui_mask ? 1 : 0;
	if (history && follow && p->follow_in_compose) {
		rec_rc = nr_img_compose_record(&p->compose, raw_buf, head_buf,
					       p->previous_neural_buf, p->previous_active_buf,
					       out_buf, p->change_metric, motion_addr,
					       NR_IMG_STALE, 0, &encoded_buf, err, err_cap);
	} else if (history && follow) {
		rec_rc = nr_img_compose_record(&p->compose, raw_buf, head_buf,
					       p->follower.full_buf, p->follower.pixels_buf,
					       out_buf, p->change_metric, 0ULL, 0.0f, 0,
					       &encoded_buf, err, err_cap);
	} else {
		int hbuf = history ? p->previous_neural_buf : -1;
		int pbuf = history ? (p->raw_mode ? p->previous_raw_buf : p->previous_active_buf) : -1;
		int praw = (p->raw_mode && history) ? ((live->temporal > 0.0f) ? 2 : 1) : 0;
		rec_rc = nr_img_compose_record(&p->compose, raw_buf, head_buf, hbuf, pbuf,
					       out_buf, p->change_metric, 0ULL, 0.0f, praw,
					       &encoded_buf, err, err_cap);
	}
	p->compose.masked = 0;
	if (rec_rc != 0) { xmx_abort(); goto fail; }

	if (p->raw_mode && live->temporal > 0.0f && !(history && !follow)) {
		if (xmx_rec_copy(raw_buf, p->previous_raw_buf,
				 (uint64_t)width * (uint64_t)height * 4ull, 0ULL, 0ULL) != 0) {
			xmx_abort();
			set_err(err, err_cap, "xmx_rec_copy(previous_raw): %s", xmx_error());
			goto fail;
		}
	}
	if (p->change_metric) {
		if (nr_img_stats_record_delta(&p->stats, p->compose.composed_buf, p->active_buf,
					      p->aw, p->ah, 3, "change", err, err_cap) != 0) {
			xmx_abort(); goto fail;
		}
	}

	double stamps[4] = { 0.0, 0.0, 0.0, 0.0 };
	double handed_ms = 0.0;
	if (net_graph >= 0) {
		if (xmx_rec_timestamp(3) != 0 || own_record_release(own, err, err_cap) != 0) {
			xmx_abort(); goto fail;
		}
		handed_ms = now_ms();
		if (own_submit_last(own, err, err_cap) != 0) {
			xmx_abort(); goto fail;
		}
		if (xmx_timestamps(stamps, 4) != 0) {
			set_err(err, err_cap, "xmx_timestamps: %s", xmx_error());
			goto fail;
		}
	} else {
		if (xmx_submit() < 0) {
			xmx_abort();
			set_err(err, err_cap, "xmx_submit(compose): %s", xmx_error());
			goto fail;
		}
	}

	uint32_t bad = 0;
	if (nr_img_stats_eval_nonfinite(&p->stats, "head", &bad, err, err_cap) != 0) goto fail;
	if (bad) {
		p->history_frames = 0;
		set_err(err, err_cap, "GPU network head contains nonfinite values; original frame retained");
		goto fail;
	}
	if (ui_mask) {
		uint32_t held = 0;
		if (xmx_buf_download(p->mask_buf, &held, 0, sizeof(held)) != 0) {
			set_err(err, err_cap, "the interface mask's count: %s", xmx_error());
			goto fail;
		}
		p->interface_count = held;
		p->interface_area = area;
	}

	double composed_ms = now_ms();
	double change = 0.0;
	int has_change = p->change_metric;
	if (has_change) {
		if (nr_img_stats_eval_delta(&p->stats, p->aw, p->ah, 3, "change",
					    0, 0.0, &change, err, err_cap) != 0)
			goto fail;
	}

	if (live->temporal > 0.0f && !p->history_swap) {
		if (xmx_begin() != 0) {
			set_err(err, err_cap, "xmx_begin(history copy): %s", xmx_error());
			goto fail;
		}
		if (xmx_rec_copy(p->compose.neural_buf, p->previous_neural_buf,
				 (uint64_t)p->aw * (uint64_t)p->ah * 12ull, 0ULL, 0ULL) != 0 ||
		    xmx_rec_copy(p->inner_buf, p->previous_inner_buf,
				 (uint64_t)p->iw * (uint64_t)p->ih * 12ull, 0ULL, 0ULL) != 0 ||
		    xmx_rec_copy(p->active_buf, p->previous_active_buf,
				 (uint64_t)p->aw * (uint64_t)p->ah * 12ull, 0ULL, 0ULL) != 0 ||
		    xmx_submit() < 0) {
			xmx_abort();
			set_err(err, err_cap, "history copy: %s", xmx_error());
			goto fail;
		}
	} else if (live->temporal > 0.0f) {
		pipe_trade(p);
	}
	p->history_frames = live->temporal > 0.0f ? (p->history_frames + 1) : 0;

	if (net_graph >= 0) {
		p->last.preprocess_ms = (handed_ms - started_ms) + (stamps[1] - stamps[0]) / 1e6;
		p->last.network_ms = (stamps[2] - stamps[1]) / 1e6;
		p->last.compose_ms = (stamps[3] - stamps[2]) / 1e6;
	} else {
		p->last.preprocess_ms = prepared_ms - started_ms;
		p->last.network_ms = ran_ms - prepared_ms;
		p->last.compose_ms = composed_ms - ran_ms;
	}
	p->last.metadata_history_ms = now_ms() - composed_ms;
	p->last.network_w = p->net_w;
	p->last.network_h = p->net_h;
	p->last.has_change = has_change;
	p->last.change = change;
	p->last.cut = cut;
	p->last.history = history;
	p->last.motion = follow;
	p->last.crop = crop;
	p->last.cut_over = cut_over;
	p->last.joined = (net_graph >= 0) ? 1 : 0;
	p->last.in_c = 0;

	if (out_result_buf) *out_result_buf = encoded_buf;
	return 0;

fail:
	xmx_abort();
	nr_img_pipe_reset_history(p);
	return -1;
}

int nr_img_pipe_serve_table(struct nr_img_pipe *p, struct xmx_serve_args *s,
			    const struct nr_live_settings *live,
			    char *err, size_t err_cap)
{
	if (!p || !s || !live || !p->c_last_valid || !p->fg_valid || p->change_metric)
		return 0;
	int raw_buf = p->c_last_raw_buf;
	int out_buf = p->c_last_out_buf;
	if (p->fg_raw_gen == 0ULL || xmx_buf_generation(raw_buf) != p->fg_raw_gen ||
	    (out_buf >= 0 && (p->fg_out_gen == 0ULL || xmx_buf_generation(out_buf) != p->fg_out_gen))) {
		p->c_last_valid = 0;
		fg_destroy_all(p);
		return 0;
	}
	int width = p->c_last_width;
	int height = p->c_last_height;
	int temporal = live->temporal > 0.0f ? 1 : 0;
	uint64_t motion = p->c_last_motion;

	s->frame = p->c_last_args;
	for (int par = 0; par < 2; ++par) {
		for (int b = 0; b < 2; ++b) {
			s->first[par][b] = -1;
			s->pre[par][b] = -1;
			s->post[par][b] = -1;
		}
	}

	int turns = temporal ? 2 : 1;
	for (int t = 0; t < turns; ++t) {
		int par = p->parity;
		int cut = temporal;
		uint64_t fmot = (motion != 0ULL && cut) ? motion : 0ULL;
		int fg = fg_get_or_capture(p, NR_FG_FIRST, par, cut, fmot,
					   raw_buf, out_buf, width, height, live, err, err_cap);
		if (fg < 0) return -1;
		s->first[par][cut] = fg;

		int hturns = temporal ? 2 : 1;
		for (int h = 0; h < hturns; ++h) {
			int pg = fg_get_or_capture(p, NR_FG_PRE, par, h,
						   (fmot != 0ULL && h) ? 1ULL : 0ULL,
						   raw_buf, out_buf, width, height, live, err, err_cap);
			int og = fg_get_or_capture(p, NR_FG_POST, par, h,
						   h ? fmot : 0ULL,
						   raw_buf, out_buf, width, height, live, err, err_cap);
			if (pg < 0 || og < 0) return -1;
			s->pre[par][h] = pg;
			s->post[par][h] = og;
		}
		if (temporal) pipe_trade(p);
	}

	struct nr_stats_slot *cw = find_slot(&p->stats, motion != 0ULL ? "follow_apart" : "cut");
	s->cut_words = cw ? cw->scalars_buf : -1;
	s->follow = 0;
	s->share_words = -1;
	if (motion != 0ULL && temporal) {
		struct nr_stats_slot *sw = find_slot(&p->stats, "follow_share");
		s->follow = 1;
		s->share_words = sw ? sw->scalars_buf : -1;
		s->frame.cut_count = p->c_last_follow_apart_count;
		s->frame.cut_elements = (uint64_t)p->c_last_iw * (uint64_t)p->c_last_ih * 3ull;
		s->frame.share_count = p->c_last_follow_share_count;
		s->frame.share_elements = (uint64_t)p->c_last_iw * (uint64_t)p->c_last_ih;
	}
	s->parity = p->parity;
	s->history_frames = p->history_frames;
	return 1;
}

int nr_img_pipe_resume(struct nr_img_pipe *p, int raw_buf, int width, int height,
		       int vk_format, const struct nr_live_settings *live,
		       int out_buf, struct nr_gpu_ownership *own,
		       struct xmx_serve_args *s, int failed,
		       int *out_result_buf, char *err, size_t err_cap)
{
	if (!p || !s || !p->c_last_valid) {
		set_err(err, err_cap, "a frame handed back with no C frame behind it");
		return -1;
	}
	double started_ms = now_ms();
	uint64_t motion_addr = p->c_last_motion;
	struct nr_crop crop = p->c_last_crop;
	if (own) {
		if (s->result.stage >= 1) own->acquired = 1;
		if (s->result.stage >= 2) own->released = 1;
	}
	if (failed) {
		set_err(err, err_cap, "xmx_frame_run: %s", xmx_error());
		goto fail;
	}
	if (s->result.status == 3) {
		if (pipe_c_exact(p, &s->frame, &s->result, live, motion_addr, err, err_cap) != 0)
			goto fail;
	}
	int game_reset = s->frame.game_reset < 0 ? -1 : (s->frame.game_reset ? 1 : 0);
	if (pipe_c_done(p, raw_buf, width, height, vk_format, live, out_buf, game_reset,
			own, &s->frame, &s->result, &crop, started_ms, started_ms,
			motion_addr, out_result_buf, err, err_cap) != 0)
		goto fail;
	return 0;

fail:
	xmx_abort();
	nr_img_pipe_reset_history(p);
	return -1;
}

void nr_img_pipe_serve_state(struct nr_img_pipe *p, const struct xmx_serve_args *s,
			     int answered)
{
	if (!p || !s) return;
	if (p->fg_valid && s->parity != p->parity) pipe_trade(p);
	p->history_frames = s->history_frames;
	if (answered && p->c_last_valid) {
		double first_stamp = (s->result.stamps[1] - s->result.stamps[0]) / 1e6;
		int follow = s->frame.follow ? 1 : 0;
		int cut_over = (s->result.history && s->result.cut > s->frame.cut_limit) ? 1 : 0;
		record_c_figures(p, &s->result, s->last_prep_ms - first_stamp,
				 0, 0.0, &p->c_last_crop, 0.0, follow, cut_over);
	}
}

void nr_img_pipe_free(struct nr_img_pipe *p)
{
	if (!p) return;
	pipe_clear(p);
	if (p->mask_buf >= 0) xmx_buf_destroy(p->mask_buf);
	p->mask_buf = -1;
	free(p->mask_host);
	p->mask_host = NULL;
	p->mask_bytes = 0;
	for (int i = 0; i < NR_NOISE_KEPT; ++i) {
		free(p->noise[i].halves);
		p->noise[i].halves = NULL;
	}
	nr_img_stats_free(&p->stats);
}

/* The interface mask's buffer filled for this frame: four words of header, the count at zero, then
 * the mask's bytes (image_mask.glsl), as `GPUImagePipeline._interface`. */
static int pipe_interface(struct nr_img_pipe *p, const uint8_t *ui_mask, int width, int height,
			  char *err, size_t err_cap)
{
	uint64_t pixels = (uint64_t)width * (uint64_t)height;
	uint64_t nbytes = 16ull + (pixels + 3ull) / 4ull * 4ull;
	if (p->mask_buf < 0 || p->mask_bytes != nbytes) {
		if (p->mask_buf >= 0) xmx_buf_destroy(p->mask_buf);
		free(p->mask_host);
		p->mask_host = (uint8_t *)malloc((size_t)nbytes);
		p->mask_buf = p->mask_host ? xmx_buf_create_kind(nbytes, XMX_BUF_HOST_WRITE) : -1;
		p->mask_bytes = p->mask_buf >= 0 ? nbytes : 0;
		if (p->mask_buf < 0) {
			set_err(err, err_cap, "the interface mask's buffer: %s", xmx_error());
			return -1;
		}
	}
	memset(p->mask_host, 0, (size_t)nbytes);
	memcpy(p->mask_host + 16, ui_mask, (size_t)pixels);
	if (xmx_buf_upload(p->mask_buf, p->mask_host, 0, nbytes) != 0) {
		set_err(err, err_cap, "the interface mask's upload: %s", xmx_error());
		return -1;
	}
	return 0;
}
