/*
 * test_net_c.c — unit tests for nr_net_c, --device-probe child entry point,
 * and --run-head GPU execution helper for bit-exact parity checks.
 */
#include "nr_net_c.h"
#include "xmx.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check_geometry_case(int w, int h, int min_dim, int want_w, int want_h)
{
	int gw = 0, gh = 0;
	nr_network_geometry(w, h, min_dim, &gw, &gh);
	if (gw != want_w || gh != want_h) {
		fprintf(stderr, "network_geometry(%d,%d,%d): got (%d,%d), expected (%d,%d)\n",
			w, h, min_dim, gw, gh, want_w, want_h);
		exit(1);
	}
}

static void check_window_case(int h, int w, int oy, int ox,
			      int want_ph, int want_pw, int want_across, uint32_t want_pad)
{
	int ph = 0, pw = 0, across = 0;
	uint32_t pad = 0;
	nr_window_extent(h, w, oy, ox, &ph, &pw, &across, &pad);
	if (ph != want_ph || pw != want_pw || across != want_across || pad != want_pad) {
		fprintf(stderr, "window_extent(%d,%d,%d,%d): got (%d,%d,%d,0x%x)\n",
			h, w, oy, ox, ph, pw, across, pad);
		exit(1);
	}
}

static int run_host_tests(void)
{
	/* Ground-truth outputs matching src/ref/nr_frame.network_geometry */
	check_geometry_case(320, 320, 320, 320, 320);
	check_geometry_case(1024, 576, 320, 1024, 576);
	check_geometry_case(1280, 720, 320, 1344, 768);
	check_geometry_case(1920, 1080, 320, 1920, 1152);
	check_geometry_case(640, 480, 320, 640, 512);
	check_geometry_case(100, 100, 128, 128, 128);

	check_window_case(320, 320, 0, 0, 320, 320, 40, 0u);
	check_window_case(160, 160, -4, -4, 168, 168, 21, 0x40004u);
	check_window_case(160, 160, -4, 0, 168, 160, 20, 0x40000u);
	check_window_case(20, 36, -4, -4, 24, 40, 5, 0x40004u);

	struct nr_rt rt;
	memset(&rt, 0, sizeof rt);
	snprintf(rt.work_dir, sizeof rt.work_dir, "C:/dlss-nr/work");
	char path[512];
	assert(nr_rt_spv_path(&rt, NULL, "resident.spv", path, sizeof path) == 0);
	assert(strcmp(path, "C:/dlss-nr/work/resident.spv") == 0);

	/* The device's part given: these checks call nothing in libxmx (CMakeLists.txt delay-loads it
	 * on Windows, for a machine with no Vulkan loader). */
	rt.compact_head = 1;
	uint64_t k1 = nr_rt_graph_key_with(&rt, 0);
	uint64_t s1 = nr_rt_scratch_key_with(&rt, 0);
	rt.batch_ffn = 1;
	uint64_t k2 = nr_rt_graph_key_with(&rt, 0);
	uint64_t s2 = nr_rt_scratch_key_with(&rt, 0);
	assert(k1 != k2);
	assert(s1 == s2);

	printf("test_net_c host tests OK\n");
	return 0;
}

static int run_head_cmd(int argc, char **argv)
{
	if (argc < 8) {
		fprintf(stderr, "usage: %s --run-head <work> <st> <H> <W> <in.bin> <out.bin>\n", argv[0]);
		return 1;
	}
	const char *work_dir = argv[2];
	const char *st_path = argv[3];
	int H = atoi(argv[4]);
	int W = atoi(argv[5]);
	const char *in_path = argv[6];
	const char *out_path = argv[7];

	char err[512];
	struct nr_rt rt;
	if (nr_rt_init(&rt, work_dir, err, sizeof err) != 0) {
		fprintf(stderr, "nr_rt_init failed: %s\n", err);
		return 1;
	}
	struct nr_safetensors st;
	if (nr_st_open(st_path, &st, err, sizeof err) != 0) {
		fprintf(stderr, "nr_st_open failed: %s\n", err);
		return 1;
	}
	struct nr_resident_frame frame;
	if (nr_resident_frame_init(&frame, &rt, &st, H, W, 0, err, sizeof err) != 0) {
		fprintf(stderr, "nr_resident_frame_init failed: %s\n", err);
		nr_st_close(&st);
		return 1;
	}

	size_t in_bytes = (size_t)H * (size_t)W * 16u * (rt.input_fp16 ? 2u : 4u);
	int cols = rt.compact_head ? 4 : 16;
	size_t out_bytes = (size_t)H * (size_t)W * (size_t)cols * 4u;
	void *in_buf = malloc(in_bytes);
	void *out_buf = malloc(out_bytes);
	if (!in_buf || !out_buf) {
		fprintf(stderr, "out of memory\n");
		free(in_buf); free(out_buf);
		nr_resident_frame_free(&frame);
		nr_st_close(&st);
		return 1;
	}

	FILE *fin = fopen(in_path, "rb");
	if (!fin || fread(in_buf, 1, in_bytes, fin) != in_bytes) {
		fprintf(stderr, "failed to read input features %s (%zu bytes)\n", in_path, in_bytes);
		if (fin) fclose(fin);
		free(in_buf); free(out_buf);
		nr_resident_frame_free(&frame);
		nr_st_close(&st);
		return 1;
	}
	fclose(fin);

	int passes = 0;
	if (nr_resident_frame_run(&frame, in_buf, out_buf, &passes, err, sizeof err) != 0) {
		fprintf(stderr, "nr_resident_frame_run failed: %s\n", err);
		free(in_buf); free(out_buf);
		nr_resident_frame_free(&frame);
		nr_st_close(&st);
		return 1;
	}

	/* Second replay call should keep the same graph and output */
	int passes2 = 0;
	if (nr_resident_frame_run(&frame, in_buf, out_buf, &passes2, err, sizeof err) != 0) {
		fprintf(stderr, "second nr_resident_frame_run failed: %s\n", err);
		free(in_buf); free(out_buf);
		nr_resident_frame_free(&frame);
		nr_st_close(&st);
		return 1;
	}

	FILE *fout = fopen(out_path, "wb");
	if (!fout || fwrite(out_buf, 1, out_bytes, fout) != out_bytes) {
		fprintf(stderr, "failed to write output head %s\n", out_path);
		if (fout) fclose(fout);
		free(in_buf); free(out_buf);
		nr_resident_frame_free(&frame);
		nr_st_close(&st);
		return 1;
	}
	fclose(fout);

	printf("passes=%d passes2=%d e4m3=%d by_col=%d wide=%d branched=%d staging=%d\n",
	       passes, passes2, rt.e4m3_weights, rt.weights_by_column,
	       rt.wide_window_mask, rt.fuse_branched_ffn, xmx_staging_mode());

	free(in_buf);
	free(out_buf);
	nr_resident_frame_free(&frame);
	nr_st_close(&st);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 3 && strcmp(argv[1], "--device-probe") == 0) {
		return nr_device_probe_child(argv[2]) == 0 ? 0 : 1;
	}
	if (argc >= 3 && strcmp(argv[1], "--test-probe") == 0) {
		char err[512];
		if (nr_check_device(argv[0], argv[2], err, sizeof err) != 0) {
			fprintf(stderr, "nr_check_device failed: %s\n", err);
			return 1;
		}
		printf("test_net_c device probe OK\n");
		return 0;
	}
	if (argc >= 2 && strcmp(argv[1], "--run-head") == 0) {
		return run_head_cmd(argc, argv);
	}
	return run_host_tests();
}
