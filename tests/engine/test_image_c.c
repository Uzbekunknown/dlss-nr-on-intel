#define _CRT_SECURE_NO_WARNINGS
#define _POSIX_C_SOURCE 200809L

#include "nr_image_c.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int read_exact(const char *path, void *dst, size_t bytes)
{
	FILE *f = fopen(path, "rb");
	if (!f) return -1;
	size_t n = fread(dst, 1, bytes, f);
	fclose(f);
	return n == bytes ? 0 : -1;
}

static int write_exact(const char *path, const void *src, size_t bytes)
{
	FILE *f = fopen(path, "wb");
	if (!f) return -1;
	size_t n = fwrite(src, 1, bytes, f);
	fclose(f);
	return n == bytes ? 0 : -1;
}

static uint32_t fbits(float v)
{
	union { float f; uint32_t u; } u = { v };
	return u.u;
}

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		return 1; \
	} \
} while (0)

static int run_host_tests(void)
{
	/* Formats */
	CHECK(nr_format_supported(NR_VK_FORMAT_R8G8B8A8_UNORM) == 1);
	CHECK(nr_format_supported(NR_VK_FORMAT_R8G8B8A8_SRGB) == 1);
	CHECK(nr_format_supported(NR_VK_FORMAT_B8G8R8A8_UNORM) == 1);
	CHECK(nr_format_supported(NR_VK_FORMAT_B8G8R8A8_SRGB) == 1);
	CHECK(nr_format_supported(NR_VK_FORMAT_A2B10G10R10_UNORM_PACK32) == 1);
	CHECK(nr_format_supported(97) == 0);
	/* The most held pixels a mask may count and be used: nr_daemon's `held.mean() > 0.55` false,
	 * as gpu_image_pipeline.interface_limit gives them. */
	CHECK(nr_interface_limit(0) == 0);
	CHECK(nr_interface_limit(1) == 0);
	CHECK(nr_interface_limit(2) == 1);
	CHECK(nr_interface_limit(20) == 11);
	CHECK(nr_interface_limit(100) == 55);
	CHECK(nr_interface_limit(921600) == 506880);
	CHECK(nr_interface_limit(2073600) == 1140480);
	CHECK(nr_format_is_bgra(37) == 0);
	CHECK(nr_format_is_bgra(43) == 0);
	CHECK(nr_format_is_bgra(44) == 1);
	CHECK(nr_format_is_bgra(50) == 1);

	/* Profiles & live settings defaults */
	struct nr_live_settings def;
	nr_live_settings_default(&def);
	CHECK(strcmp(def.profile, "standard") == 0);
	CHECK(def.min_extent == 320);   /* nr_knobs' own; test_daemon_c.py holds the rest to it */
	CHECK(def.temporal == 1.0f && def.hold == 1.0f && def.release == 24.0f);
	CHECK(nr_profile_find("standard") != NULL);
	CHECK(nr_profile_find("hogwarts") != NULL);
	CHECK(nr_profile_find("hogwarts")->has_automatic_mask == 1);
	CHECK(nr_profile_find("nonexistent") == NULL);

	/* Float -> FP16 rounding ties */
	CHECK(nr_float_to_half_bits(0.0f) == 0x0000u);
	CHECK(nr_float_to_half_bits(-0.0f) == 0x8000u);
	CHECK(nr_float_to_half_bits(1.0f) == 0x3C00u);
	CHECK(nr_float_to_half_bits(-1.0f) == 0xBC00u);
	CHECK(nr_float_to_half_bits(65504.0f) == 0x7BFFu);
	CHECK(nr_float_to_half_bits(65519.0f) == 0x7BFFu);
	CHECK(nr_float_to_half_bits(65520.0f) == 0x7C00u);
	CHECK(nr_float_to_half_bits(-65520.0f) == 0xFC00u);
	/* Halfway between 0 and 2^-24 is 2^-25 (0x33000000): ties to even -> 0 */
	union { uint32_t u; float f; } tie0 = { 0x33000000u };
	union { uint32_t u; float f; } tie1 = { 0x33000001u };
	CHECK(nr_float_to_half_bits(tie0.f) == 0x0000u);
	CHECK(nr_float_to_half_bits(tie1.f) == 0x0001u);

	/* Feature lanes */
	float lanes[5];
	const struct nr_profile_desc *hog = nr_profile_find("hogwarts");
	nr_feature_lanes(hog->normalized_style, hog->local_tone_strength,
			 hog->local_structure_strength, hog->has_automatic_mask,
			 hog->skin_structure_strength, hog->automatic_mask_structure_strength,
			 lanes);
	CHECK(lanes[2] == 1.0f);
	CHECK(lanes[3] == nr_half_quantize_f32(0.27f));
	CHECK(lanes[4] == nr_half_quantize_f32(0.84f));

	/* Grade for styles */
	float grade[3];
	CHECK(nr_grade_for(0.0f, 1.0f, grade) == 0);
	CHECK(nr_grade_for(0.0078125f, 0.0f, grade) == 0);
	CHECK(nr_grade_for(0.0078125f, 1.0f, grade) == 1);
	CHECK(fabsf(grade[0] - powf(2.0f, -0.1f)) < 1e-6f);
	CHECK(fabsf(grade[1] - (-0.25f)) < 1e-6f);
	CHECK(fabsf(grade[2] - 0.9f) < 1e-6f);
	CHECK(nr_grade_for(0.015625f, 1.0f, grade) == 1);
	CHECK(fabsf(grade[0] - 1.0f) < 1e-6f);
	CHECK(fabsf(grade[1]) < 1e-6f);
	CHECK(fabsf(grade[2] - 0.85f) < 1e-6f);

	/* Release slope */
	CHECK(nr_release_slope(0.0f) == 0.0f);
	CHECK(nr_release_slope(8.0f) == -255.0f / 8.0f);

	/* Render extent & linear grid */
	int rw = 0, rh = 0;
	nr_render_extent(640, 360, 0.35, 128, &rw, &rh);
	CHECK(rw == 228 && rh == 128);
	nr_render_extent(640, 360, 0.35, 320, &rw, &rh);
	CHECK(rw == 320 && rh == 180);
	nr_render_extent(800, 450, 0.35, 320, &rw, &rh);
	CHECK(rw == 320 && rh == 180);
	nr_render_extent(1920, 1080, 1.0, 320, &rw, &rh);
	CHECK(rw == 1920 && rh == 1080);
	nr_render_extent(160, 28, 0.4, 128, &rw, &rh);
	CHECK(rw == 120 && rh == 64);

	uint32_t gx = 0, gy = 0;
	nr_linear_grid(1u, &gx, &gy);
	CHECK(gx == 1u && gy == 1u);
	nr_linear_grid(65535u, &gx, &gy);
	CHECK(gx == 65535u && gy == 1u);
	nr_linear_grid(65536u, &gx, &gy);
	CHECK(gx == 65535u && gy == 2u);
	nr_linear_grid(131071u, &gx, &gy);
	CHECK(gx == 65535u && gy == 3u);

	/* Stats pure checks */
	uint32_t chk_ok[8] = { 0, 1, 2, 0xFFFFFFFFu, 3, 250, 10, 100 };
	uint32_t chk_bad[8] = { 0, 1, 2, 0xFFFFFFFFu, 1, 250, 10, 100 };
	CHECK(nr_stats_bounds_hold(chk_ok) == 1);
	CHECK(nr_stats_bounds_hold(chk_bad) == 0);

	uint32_t max_buf[160 + 96];
	for (int i = 0; i < 96; ++i) max_buf[i] = (i < 8 || i >= 88) ? 2u : 200u;
	for (int i = 0; i < 160; ++i) max_buf[96 + i] = 200u;
	struct nr_crop lc;
	nr_stats_scan_letterbox(max_buf, 160, 96, &lc);
	CHECK(lc.top == 8 && lc.bottom == 88 && lc.left == 0 && lc.right == 160);
	for (int i = 0; i < 96; ++i) max_buf[i] = (i < 40 || i >= 56) ? 0u : 200u;
	nr_stats_scan_letterbox(max_buf, 160, 96, &lc);
	CHECK(lc.top == 0 && lc.bottom == 96 && lc.left == 0 && lc.right == 160);

	uint32_t words[3] = { fbits(100.0f), fbits(0.5f), 0u };
	double dval = 0.0, dbound = 0.0;
	int needs_exact = 0;
	CHECK(nr_stats_delta_eval(words, 64, 64, 3, 1, 0.5, &dval, &dbound, &needs_exact) == 0);
	CHECK(fabs(dval - (100.5 / (64.0 * 64.0 * 3.0))) < 1e-12);
	CHECK(needs_exact == 0);
	words[2] = 3u;
	CHECK(nr_stats_delta_eval(words, 64, 64, 3, 0, 0.0, &dval, &dbound, &needs_exact) == 0);
	CHECK(needs_exact == 1);
	words[2] = 0u;
	CHECK(nr_stats_delta_eval(words, 64, 64, 3, 1, dval, &dval, &dbound, &needs_exact) == 0);
	CHECK(needs_exact == 1);

	/* Gate table + gaussian kernel + deterministic noise */
	float *gt = (float *)malloc(65536u * sizeof(float));
	CHECK(gt != NULL);
	nr_gate_table(NR_IMG_BLEND_SCALE, gt);
	CHECK(fabsf(gt[0] - 0.5f * nr_half_quantize_f32(NR_IMG_BLEND_SCALE)) < 1e-6f);
	CHECK(gt[0x8000u] == gt[0]);
	CHECK(gt[0x7C00u] == nr_half_quantize_f32(NR_IMG_BLEND_SCALE));
	CHECK(gt[0xFC00u] == 0.0f);
	CHECK(isnan(gt[0x7E00u]));
	free(gt);

	float kern[NR_IMG_DETAIL_TAPS];
	int taps = nr_gaussian_kernel(NR_IMG_DETAIL_RADIUS, kern, NR_IMG_DETAIL_TAPS);
	CHECK(taps == 25);
	float ksum = 0.0f;
	for (int i = 0; i < taps; ++i) ksum += kern[i];
	CHECK(fabsf(ksum - 1.0f) < 1e-5f);
	CHECK(fabsf(kern[0] - kern[24]) < 1e-7f);

	uint16_t *n0 = (uint16_t *)malloc(8u * 12u * 3u * sizeof(uint16_t));
	uint16_t *n1 = (uint16_t *)malloc(8u * 12u * 3u * sizeof(uint16_t));
	CHECK(n0 && n1);
	CHECK(nr_deterministic_noise_f16(8, 12, 0, n0) == 0);
	CHECK(nr_deterministic_noise_f16(8, 12, 1, n1) == 0);
	CHECK(memcmp(n0, n1, 8u * 12u * 3u * sizeof(uint16_t)) != 0);
	free(n0);
	free(n1);

	printf("test_image_c: all host tests passed\n");
	return 0;
}

static int cmd_dump_host_tables(const char *out_dir)
{
	char path[1024];
	float *gt = (float *)malloc(65536u * sizeof(float));
	if (!gt) return 1;
	nr_gate_table(NR_IMG_BLEND_SCALE, gt);
	snprintf(path, sizeof(path), "%s/gate_table.bin", out_dir);
	if (write_exact(path, gt, 65536u * sizeof(float)) != 0) { free(gt); return 1; }
	free(gt);

	float kern[NR_IMG_DETAIL_TAPS];
	int taps = nr_gaussian_kernel(NR_IMG_DETAIL_RADIUS, kern, NR_IMG_DETAIL_TAPS);
	if (taps <= 0) return 1;
	snprintf(path, sizeof(path), "%s/kernel4.bin", out_dir);
	if (write_exact(path, kern, (size_t)taps * sizeof(float)) != 0) return 1;

	uint16_t *noise = (uint16_t *)malloc(128u * 128u * 3u * sizeof(uint16_t));
	if (!noise) return 1;
	nr_deterministic_noise_f16(128, 128, 19, noise);
	snprintf(path, sizeof(path), "%s/noise_128_128_19.bin", out_dir);
	int rc = write_exact(path, noise, 128u * 128u * 3u * sizeof(uint16_t));
	free(noise);
	return rc != 0 ? 1 : 0;
}

static int cmd_dump_gate(const char *bs_str, const char *out_path)
{
	float bs = (float)atof(bs_str);
	float *gt = (float *)malloc(65536u * sizeof(float));
	if (!gt) return 1;
	nr_gate_table(bs, gt);
	int rc = write_exact(out_path, gt, 65536u * sizeof(float));
	free(gt);
	return rc != 0 ? 1 : 0;
}

static int cmd_dump_noise(const char *h_str, const char *w_str, const char *f_str, const char *out_path)
{
	int h = atoi(h_str), w = atoi(w_str), fidx = atoi(f_str);
	if (h <= 0 || w <= 0) return 1;
	size_t n = (size_t)h * (size_t)w * 3u;
	uint16_t *buf = (uint16_t *)malloc(n * sizeof(uint16_t));
	if (!buf) return 1;
	nr_deterministic_noise_f16(h, w, fidx, buf);
	int rc = write_exact(out_path, buf, n * sizeof(uint16_t));
	free(buf);
	return rc != 0 ? 1 : 0;
}

static int cmd_run_prep(int argc, char **argv)
{
	/* --run-prep work w h fmt iw ih nw nh top bot left right profile frame_idx raw_bin hist_bin out_bin */
	if (argc != 19) {
		fprintf(stderr, "usage: --run-prep work w h fmt iw ih nw nh t b l r profile fidx raw hist out\n");
		return 1;
	}
	const char *work_dir = argv[2];
	int w = atoi(argv[3]), h = atoi(argv[4]), fmt = atoi(argv[5]);
	int iw = atoi(argv[6]), ih = atoi(argv[7]);
	int nw = atoi(argv[8]), nh = atoi(argv[9]);
	struct nr_crop crop = { atoi(argv[10]), atoi(argv[11]), atoi(argv[12]), atoi(argv[13]) };
	const char *profile_name = argv[14];
	int frame_idx = atoi(argv[15]);
	const char *raw_path = argv[16];
	const char *hist_path = argv[17];
	const char *out_path = argv[18];

	const struct nr_profile_desc *prof = nr_profile_find(profile_name);
	if (!prof) { fprintf(stderr, "unknown profile %s\n", profile_name); return 1; }

	char err[512] = "";
	struct nr_rt rt;
	if (nr_rt_init(&rt, work_dir, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_rt_init: %s\n", err);
		return 1;
	}
	struct nr_img_prep prep;
	if (nr_img_prep_init(&prep, &rt, w, h, fmt, iw, ih, nw, nh, &crop, 1, frame_idx,
			     err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_img_prep_init: %s\n", err);
		return 1;
	}
	size_t raw_bytes = (size_t)w * (size_t)h * 4u;
	uint8_t *raw_host = (uint8_t *)malloc(raw_bytes);
	int raw_buf = xmx_buf_create_kind(raw_bytes, XMX_BUF_DEVICE);
	int tgt_buf = xmx_buf_create_kind(prep.feature_nbytes, XMX_BUF_DEVICE);
	int hist_buf = -1;
	if (!raw_host || raw_buf < 0 || tgt_buf < 0 || read_exact(raw_path, raw_host, raw_bytes) != 0 ||
	    xmx_buf_upload(raw_buf, raw_host, 0, raw_bytes) != 0) {
		fprintf(stderr, "raw setup failed\n");
		return 1;
	}
	free(raw_host);

	if (strcmp(hist_path, "-") != 0) {
		size_t hbytes = (size_t)prep.history_nbytes;
		void *hhost = malloc(hbytes);
		hist_buf = xmx_buf_create_kind(hbytes, XMX_BUF_DEVICE);
		if (!hhost || hist_buf < 0 || read_exact(hist_path, hhost, hbytes) != 0 ||
		    xmx_buf_upload(hist_buf, hhost, 0, hbytes) != 0) {
			fprintf(stderr, "hist setup failed\n");
			return 1;
		}
		free(hhost);
	}

	if (xmx_begin() != 0 ||
	    nr_img_prep_record(&prep, raw_buf, tgt_buf, hist_buf,
			       prof->normalized_style, prof->local_tone_strength,
			       prof->local_structure_strength, prof->has_automatic_mask,
			       prof->skin_structure_strength,
			       prof->automatic_mask_structure_strength, err, sizeof(err)) != 0 ||
	    xmx_submit() < 0) {
		fprintf(stderr, "prep run failed: %s / %s\n", err, xmx_error());
		xmx_abort();
		return 1;
	}
	void *out_host = malloc((size_t)prep.feature_nbytes);
	if (!out_host || xmx_buf_download(tgt_buf, out_host, 0, prep.feature_nbytes) != 0 ||
	    write_exact(out_path, out_host, (size_t)prep.feature_nbytes) != 0) {
		fprintf(stderr, "prep output write failed\n");
		return 1;
	}
	free(out_host);
	if (hist_buf >= 0) xmx_buf_destroy(hist_buf);
	xmx_buf_destroy(tgt_buf);
	xmx_buf_destroy(raw_buf);
	nr_img_prep_free(&prep);
	return 0;
}

static int cmd_run_compose(int argc, char **argv)
{
	/* --run-compose work w h fmt t b l r hw hh hrw hch blend intensity conf hold rel
	 *               profile detail colour raw_bin head_bin hist_bin prev_bin praw mot_bin out_enc out_neur out_comp */
	if (argc != 30) {
		fprintf(stderr, "bad --run-compose arg count %d\n", argc);
		return 1;
	}
	const char *work_dir = argv[2];
	int w = atoi(argv[3]), h = atoi(argv[4]), fmt = atoi(argv[5]);
	struct nr_crop crop = { atoi(argv[6]), atoi(argv[7]), atoi(argv[8]), atoi(argv[9]) };
	int hw = atoi(argv[10]), hh = atoi(argv[11]), hrw = atoi(argv[12]), hch = atoi(argv[13]);
	float blend = (float)atof(argv[14]), intensity = (float)atof(argv[15]);
	float conf = (float)atof(argv[16]), hold = (float)atof(argv[17]), rel = (float)atof(argv[18]);
	const char *profile_name = argv[19];
	float detail = (float)atof(argv[20]), colour = (float)atof(argv[21]);
	const char *raw_path = argv[22], *head_path = argv[23];
	const char *hist_path = argv[24], *prev_path = argv[25];
	int praw = atoi(argv[26]);
	const char *mot_path = argv[27];
	const char *out_enc = argv[28], *out_neur = argv[29];

	const struct nr_profile_desc *prof = nr_profile_find(profile_name);
	if (!prof) return 1;
	char err[512] = "";
	struct nr_rt rt;
	if (nr_rt_init(&rt, work_dir, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_rt_init: %s\n", err);
		return 1;
	}
	struct nr_img_compose comp;
	if (nr_img_compose_init(&comp, &rt, w, h, hw, hh, fmt, &crop, hrw, hch, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_img_compose_init: %s\n", err);
		return 1;
	}
	float grade[3];
	int has_grade = nr_grade_for(prof->normalized_style, prof->local_tone_strength, grade);
	if (nr_img_compose_configure(&comp, intensity, conf, hold, rel, blend,
				     has_grade ? grade : NULL, 1, detail, colour,
				     NR_IMG_DETAIL_RADIUS, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_img_compose_configure: %s\n", err);
		return 1;
	}

	size_t raw_bytes = (size_t)w * (size_t)h * 4u;
	size_t head_bytes = (size_t)hh * (size_t)hrw * (size_t)hch * 4u;
	size_t act_bytes = (size_t)comp.width * (size_t)comp.height * 12u;
	int raw_buf = xmx_buf_create_kind(raw_bytes, XMX_BUF_DEVICE);
	int head_buf = xmx_buf_create_kind(head_bytes, XMX_BUF_DEVICE);
	void *tmp = malloc(head_bytes > raw_bytes ? head_bytes : raw_bytes);
	CHECK(tmp && raw_buf >= 0 && head_buf >= 0);
	CHECK(read_exact(raw_path, tmp, raw_bytes) == 0 && xmx_buf_upload(raw_buf, tmp, 0, raw_bytes) == 0);
	CHECK(read_exact(head_path, tmp, head_bytes) == 0 && xmx_buf_upload(head_buf, tmp, 0, head_bytes) == 0);
	free(tmp);

	int hist_buf = -1, prev_buf = -1, mot_buf = -1;
	if (strcmp(hist_path, "-") != 0) {
		void *hb = malloc(act_bytes);
		hist_buf = xmx_buf_create_kind(act_bytes, XMX_BUF_DEVICE);
		CHECK(hb && hist_buf >= 0 && read_exact(hist_path, hb, act_bytes) == 0 &&
		      xmx_buf_upload(hist_buf, hb, 0, act_bytes) == 0);
		free(hb);
	}
	if (strcmp(prev_path, "-") != 0) {
		size_t pbytes = praw ? raw_bytes : act_bytes;
		void *pb = malloc(pbytes);
		prev_buf = xmx_buf_create_kind(pbytes, XMX_BUF_DEVICE);
		CHECK(pb && prev_buf >= 0 && read_exact(prev_path, pb, pbytes) == 0 &&
		      xmx_buf_upload(prev_buf, pb, 0, pbytes) == 0);
		free(pb);
	}
	uint64_t mot_addr = 0ULL;
	if (strcmp(mot_path, "-") != 0) {
		size_t mbytes = (size_t)w * (size_t)h * 8u;
		void *mb = malloc(mbytes);
		mot_buf = xmx_buf_create_kind(mbytes, XMX_BUF_DEVICE);
		CHECK(mb && mot_buf >= 0 && read_exact(mot_path, mb, mbytes) == 0 &&
		      xmx_buf_upload(mot_buf, mb, 0, mbytes) == 0);
		free(mb);
		mot_addr = xmx_buf_address(mot_buf);
	}

	int enc_out = -1;
	if (xmx_begin() != 0 ||
	    nr_img_compose_record(&comp, raw_buf, head_buf, hist_buf, prev_buf, -1, 1,
				  mot_addr, NR_IMG_STALE, praw, &enc_out, err, sizeof(err)) != 0 ||
	    xmx_submit() < 0) {
		fprintf(stderr, "compose record/submit failed: %s / %s\n", err, xmx_error());
		xmx_abort();
		return 1;
	}

	void *ebuf = malloc(raw_bytes), *nbuf = malloc(act_bytes);
	CHECK(ebuf && nbuf);
	CHECK(xmx_buf_download(enc_out, ebuf, 0, raw_bytes) == 0 &&
	      write_exact(out_enc, ebuf, raw_bytes) == 0);
	CHECK(xmx_buf_download(comp.neural_buf, nbuf, 0, act_bytes) == 0 &&
	      write_exact(out_neur, nbuf, act_bytes) == 0);
	free(ebuf);
	free(nbuf);
	if (mot_buf >= 0) xmx_buf_destroy(mot_buf);
	if (prev_buf >= 0) xmx_buf_destroy(prev_buf);
	if (hist_buf >= 0) xmx_buf_destroy(hist_buf);
	xmx_buf_destroy(head_buf);
	xmx_buf_destroy(raw_buf);
	nr_img_compose_free(&comp);
	return 0;
}

static int cmd_run_pipeline(int argc, char **argv)
{
	/* --run-pipeline work weights spec_txt out_dir */
	if (argc != 6) {
		fprintf(stderr, "usage: --run-pipeline work weights spec_txt out_dir\n");
		return 1;
	}
	const char *work_dir = argv[2];
	const char *weights_path = argv[3];
	const char *spec_path = argv[4];
	const char *out_dir = argv[5];

	char err[512] = "";
	struct nr_rt rt;
	if (nr_rt_init(&rt, work_dir, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_rt_init: %s\n", err);
		return 1;
	}
	struct nr_safetensors st;
	if (nr_st_open(weights_path, &st, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_st_open: %s\n", err);
		return 1;
	}
	struct nr_img_pipe pipe;
	if (nr_img_pipe_init(&pipe, &rt, &st, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_img_pipe_init: %s\n", err);
		nr_st_close(&st);
		return 1;
	}

	FILE *f = fopen(spec_path, "r");
	if (!f) { fprintf(stderr, "cannot open spec %s\n", spec_path); return 1; }

	char line[512];
	int turn = 0;
	int shared_raw = -1, shared_w = 0, shared_h = 0;
	int shared_mot = -1, mot_w = 0, mot_h = 0;
	char meta_path[1024];
	snprintf(meta_path, sizeof(meta_path), "%s/meta.txt", out_dir);
	FILE *mf = fopen(meta_path, "w");
	CHECK(mf != NULL);

	while (fgets(line, sizeof(line), f)) {
		if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
		if (strncmp(line, "RESET", 5) == 0) {
			nr_img_pipe_reset_history(&pipe);
			continue;
		}
		int is_serve = (strncmp(line, "SERVE ", 6) == 0);
		const char *spec = is_serve ? line + 6 : line;
		int w, h, fmt, min_ext, greset, msess, has_mot, use_own, reuse_buf;
		char prof[32], raw_file[256], mot_file[256];
		float intensity, temp, hold, rel, rscale, det, col, cutlim;
		int parsed = sscanf(spec,
			"%d %d %d %31s %f %f %f %f %f %d %f %f %f %d %d %d %d %d %255s %255s",
			&w, &h, &fmt, prof, &intensity, &temp, &hold, &rel, &rscale,
			&min_ext, &det, &col, &cutlim, &greset, &msess, &has_mot,
			&use_own, &reuse_buf, raw_file, mot_file);
		if (parsed != 20) {
			fprintf(stderr, "bad spec line (%d): %s\n", parsed, line);
			return 1;
		}

		struct nr_live_settings live;
		nr_live_settings_default(&live);
		snprintf(live.profile, sizeof(live.profile), "%s", prof);
		live.intensity = intensity;
		live.temporal = temp;
		live.hold = hold;
		live.release = rel;
		live.render_scale = rscale;
		live.min_extent = min_ext;
		live.detail_strength = det;
		live.colour_strength = col;
		live.cut_limit = cutlim;

		size_t rbytes = (size_t)w * (size_t)h * 4u;
		void *rhost = malloc(rbytes);
		CHECK(rhost && read_exact(raw_file, rhost, rbytes) == 0);
		int raw_buf = -1;
		if (reuse_buf || is_serve) {
			if (shared_raw < 0 || shared_w != w || shared_h != h) {
				if (shared_raw >= 0) xmx_buf_destroy(shared_raw);
				shared_raw = xmx_buf_create_kind(rbytes, XMX_BUF_DEVICE);
				shared_w = w; shared_h = h;
			}
			raw_buf = shared_raw;
		} else {
			raw_buf = xmx_buf_create_kind(rbytes, XMX_BUF_DEVICE);
		}
		CHECK(raw_buf >= 0 && xmx_buf_upload(raw_buf, rhost, 0, rbytes) == 0);
		free(rhost);

		uint64_t mot_addr = 0ULL;
		int tmp_mot = -1;
		if (has_mot) {
			size_t mbytes = (size_t)w * (size_t)h * 8u;
			void *mhost = malloc(mbytes);
			CHECK(mhost && read_exact(mot_file, mhost, mbytes) == 0);
			int mb = -1;
			if (reuse_buf || is_serve) {
				if (shared_mot < 0 || mot_w != w || mot_h != h) {
					if (shared_mot >= 0) xmx_buf_destroy(shared_mot);
					shared_mot = xmx_buf_create_kind(mbytes, XMX_BUF_DEVICE);
					mot_w = w; mot_h = h;
				}
				mb = shared_mot;
			} else {
				mb = tmp_mot = xmx_buf_create_kind(mbytes, XMX_BUF_DEVICE);
			}
			CHECK(mb >= 0 && xmx_buf_upload(mb, mhost, 0, mbytes) == 0);
			free(mhost);
			mot_addr = xmx_buf_address(mb);
		}

		struct nr_gpu_ownership own;
		memset(&own, 0, sizeof(own));
		own.enabled = use_own ? 1 : 0;
		own.external_a = -1;
		own.external_b = -1;
		own.wait_sem = -1;
		own.signal_sem = -1;

		int ans_buf = -1;
		if (is_serve) {
			struct xmx_serve_args sa;
			memset(&sa, 0, sizeof(sa));
			int armed = nr_img_pipe_serve_table(&pipe, &sa, &live, err, sizeof(err));
			if (armed != 1) {
				fprintf(stderr, "frame %d serve_table failed (%d): %s\n", turn, armed, err);
				return 1;
			}
			sa.frame.game_reset = greset;
			int src = xmx_serve_frame(&sa);
			if (src == 0) {
				nr_img_pipe_serve_state(&pipe, &sa, 1);
				ans_buf = pipe.compose.encoded_buf;
			} else if (src == 2 || src < 0) {
				nr_img_pipe_serve_state(&pipe, &sa, 0);
				if (nr_img_pipe_resume(&pipe, raw_buf, w, h, fmt, &live, -1,
						       &own, &sa, src < 0, &ans_buf, err, sizeof(err)) != 0) {
					fprintf(stderr, "frame %d resume failed: %s\n", turn, err);
					return 1;
				}
			} else {
				fprintf(stderr, "frame %d serve_frame returned %d unexpectedly\n", turn, src);
				return 1;
			}
			own.acquired = sa.result.stage >= 1 ? 1 : 0;
			own.released = sa.result.stage >= 2 ? 1 : 0;
		} else {
			int rc = nr_img_pipe_process(&pipe, raw_buf, w, h, fmt, &live, mot_addr,
						     -1, greset, msess, use_own ? &own : NULL,
						     &ans_buf, err, sizeof(err));
			if (rc != 0) {
				fprintf(stderr, "frame %d failed: %s\n", turn, err);
				return 1;
			}
		}

		char out_enc[1024], out_neur[1024];
		snprintf(out_enc, sizeof(out_enc), "%s/enc_%d.bin", out_dir, turn);
		void *ebuf = malloc(rbytes);
		CHECK(ebuf && xmx_buf_download(ans_buf, ebuf, 0, rbytes) == 0 &&
		      write_exact(out_enc, ebuf, rbytes) == 0);
		free(ebuf);

		if (temp > 0.0f && pipe.previous_neural_buf >= 0) {
			size_t nbytes = (size_t)pipe.aw * (size_t)pipe.ah * 12u;
			snprintf(out_neur, sizeof(out_neur), "%s/neur_%d.bin", out_dir, turn);
			void *nbuf = malloc(nbytes);
			CHECK(nbuf && xmx_buf_download(pipe.previous_neural_buf, nbuf, 0, nbytes) == 0 &&
			      write_exact(out_neur, nbuf, nbytes) == 0);
			free(nbuf);
		}

		char chg_str[32];
		if (pipe.last.has_change) snprintf(chg_str, sizeof(chg_str), "%.9g", pipe.last.change);
		else snprintf(chg_str, sizeof(chg_str), "off");
		fprintf(mf, "turn=%d crop=%d,%d,%d,%d cut=%.9g chg=%s hist=%d mot=%d cut_over=%d joined=%d in_c=%d hframes=%d acq=%d rel=%d made=%u uploads=%u\n",
			turn, pipe.last.crop.top, pipe.last.crop.bottom, pipe.last.crop.left, pipe.last.crop.right,
			pipe.last.cut, chg_str,
			pipe.last.history, pipe.last.motion, pipe.last.cut_over,
			pipe.last.joined, pipe.last.in_c, pipe.history_frames,
			own.acquired, own.released, pipe.frames_made, pipe.weights_made);

		if (tmp_mot >= 0) xmx_buf_destroy(tmp_mot);
		if (!reuse_buf) xmx_buf_destroy(raw_buf);
		turn++;
	}

	fclose(mf);
	fclose(f);
	if (shared_raw >= 0) xmx_buf_destroy(shared_raw);
	if (shared_mot >= 0) xmx_buf_destroy(shared_mot);
	nr_img_pipe_free(&pipe);
	nr_st_close(&st);
	printf("test_image_c: pipeline %d frames OK\n", turn);
	return 0;
}

static int cmd_test_buf_reuse(int argc, char **argv)
{
	if (argc != 4) {
		fprintf(stderr, "usage: test_image_c --test-buf-reuse WORK_DIR WEIGHTS\n");
		return 1;
	}
	const char *work_dir = argv[2];
	const char *weights_path = argv[3];

	char err[512] = "";
	struct nr_rt rt;
	if (nr_rt_init(&rt, work_dir, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_rt_init: %s\n", err);
		return 1;
	}
	struct nr_safetensors st;
	if (nr_st_open(weights_path, &st, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_st_open: %s\n", err);
		return 1;
	}
	struct nr_img_pipe pipe;
	if (nr_img_pipe_init(&pipe, &rt, &st, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_img_pipe_init: %s\n", err);
		nr_st_close(&st);
		return 1;
	}

	const int w = 160, h = 96, fmt = 44;
	const size_t rbytes = (size_t)w * (size_t)h * 4u;
	uint8_t *in_host = (uint8_t *)malloc(rbytes);
	uint8_t *out1 = (uint8_t *)malloc(rbytes);
	uint8_t *out2 = (uint8_t *)malloc(rbytes);
	CHECK(in_host && out1 && out2);
	for (size_t i = 0; i < rbytes; ++i) in_host[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);

	struct nr_live_settings live;
	nr_live_settings_default(&live);
	live.render_scale = 1.0f;
	live.min_extent = 128;

	int raw_buf = xmx_buf_create_kind(rbytes, XMX_BUF_DEVICE);
	int out_buf = xmx_buf_create_kind(rbytes, XMX_BUF_DEVICE);
	CHECK(raw_buf >= 0 && out_buf >= 0);
	uint64_t raw_gen1 = xmx_buf_generation(raw_buf);
	uint64_t out_gen1 = xmx_buf_generation(out_buf);
	CHECK(raw_gen1 != 0ULL && out_gen1 != 0ULL && raw_gen1 != out_gen1);
	CHECK(xmx_buf_upload(raw_buf, in_host, 0, rbytes) == 0);

	struct nr_gpu_ownership own;
	memset(&own, 0, sizeof(own));
	own.enabled = 1;
	own.external_a = -1;
	own.external_b = -1;
	own.wait_sem = -1;
	own.signal_sem = -1;

	/* Two frames so the first builds/caches region + network graph and the second captures
	 * `first`/`pre`/`post` graphs in `run_frame_in_c` referencing `raw_buf` and `out_buf`. */
	int ans = -1;
	for (int f = 0; f < 2; ++f) {
		own.acquired = own.released = 0;
		CHECK(nr_img_pipe_process(&pipe, raw_buf, w, h, fmt, &live, 0ULL, out_buf,
					  -1, 0, &own, &ans, err, sizeof(err)) == 0);
		CHECK(ans == out_buf);
	}
	CHECK(pipe.fg_valid && pipe.c_last_valid);
	CHECK(pipe.fg_raw_buf == raw_buf && pipe.fg_raw_gen == raw_gen1);
	CHECK(pipe.fg_out_buf == out_buf && pipe.fg_out_gen == out_gen1);
	CHECK(xmx_buf_download(out_buf, out1, 0, rbytes) == 0);

	/* Destroy and immediately reallocate both buffers without resetting history:
	 * libxmx reuses the same slot IDs, so generation tracking must reject stale graphs
	 * both in `nr_img_pipe_serve_table` and in `ensure_fg_ready`. */
	int old_raw = raw_buf, old_out = out_buf;
	CHECK(xmx_buf_destroy(raw_buf) == 0);
	CHECK(xmx_buf_destroy(out_buf) == 0);
	CHECK(xmx_buf_generation(old_raw) == 0ULL && xmx_buf_generation(old_out) == 0ULL);

	raw_buf = xmx_buf_create_kind(rbytes, XMX_BUF_DEVICE);
	out_buf = xmx_buf_create_kind(rbytes, XMX_BUF_DEVICE);
	CHECK(raw_buf == old_raw && out_buf == old_out);
	uint64_t raw_gen2 = xmx_buf_generation(raw_buf);
	uint64_t out_gen2 = xmx_buf_generation(out_buf);
	CHECK(raw_gen2 != raw_gen1 && out_gen2 != out_gen1);
	CHECK(xmx_buf_upload(raw_buf, in_host, 0, rbytes) == 0);

	struct xmx_serve_args sa;
	memset(&sa, 0, sizeof(sa));
	CHECK(nr_img_pipe_serve_table(&pipe, &sa, &live, err, sizeof(err)) == 0);

	/* Re-capture graphs cleanly with the reused slot IDs WITHOUT calling reset_history
	 * first (would have caused VK_ERROR_DEVICE_LOST with stale VkBuffer/BDA handles). */
	own.acquired = own.released = 0;
	CHECK(nr_img_pipe_process(&pipe, raw_buf, w, h, fmt, &live, 0ULL, out_buf,
				  -1, 0, &own, &ans, err, sizeof(err)) == 0);
	CHECK(ans == out_buf);
	CHECK(pipe.fg_valid && pipe.fg_raw_buf == raw_buf && pipe.fg_raw_gen == raw_gen2);
	CHECK(pipe.fg_out_buf == out_buf && pipe.fg_out_gen == out_gen2);

	/* nr_img_pipe_reset_history must also drop captured graphs and c_last_valid, and
	 * a fresh 2-frame sequence on the reused slots must produce identical bytes. */
	nr_img_pipe_reset_history(&pipe);
	CHECK(!pipe.fg_valid && !pipe.c_last_valid && pipe.history_frames == 0);
	for (int f = 0; f < 2; ++f) {
		own.acquired = own.released = 0;
		CHECK(nr_img_pipe_process(&pipe, raw_buf, w, h, fmt, &live, 0ULL, out_buf,
					  -1, 0, &own, &ans, err, sizeof(err)) == 0);
		CHECK(ans == out_buf);
	}
	CHECK(xmx_buf_download(out_buf, out2, 0, rbytes) == 0);
	CHECK(memcmp(out1, out2, rbytes) == 0);

	free(in_host);
	free(out1);
	free(out2);
	nr_img_pipe_free(&pipe);
	CHECK(xmx_buf_destroy(raw_buf) == 0);
	CHECK(xmx_buf_destroy(out_buf) == 0);
	nr_st_close(&st);
	printf("test_image_c: buffer generation reuse OK\n");
	return 0;
}

int main(int argc, char **argv)
{
	if (argc <= 1) return run_host_tests();
	if (strcmp(argv[1], "--dump-host-tables") == 0 && argc == 3)
		return cmd_dump_host_tables(argv[2]);
	if (strcmp(argv[1], "--dump-gate") == 0 && argc == 4)
		return cmd_dump_gate(argv[2], argv[3]);
	if (strcmp(argv[1], "--dump-noise") == 0 && argc == 6)
		return cmd_dump_noise(argv[2], argv[3], argv[4], argv[5]);
	if (strcmp(argv[1], "--run-prep") == 0)
		return cmd_run_prep(argc, argv);
	if (strcmp(argv[1], "--run-compose") == 0)
		return cmd_run_compose(argc, argv);
	if (strcmp(argv[1], "--run-pipeline") == 0)
		return cmd_run_pipeline(argc, argv);
	if (strcmp(argv[1], "--test-buf-reuse") == 0)
		return cmd_test_buf_reuse(argc, argv);
	fprintf(stderr, "unknown option %s\n", argv[1]);
	return 1;
}
