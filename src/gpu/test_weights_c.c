/*
 * test_weights_c.c — unit tests for nr_safetensors and nr_weights_c, plus --dump-gpu parity mode.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "nr_safetensors.h"
#include "nr_weights_c.h"
#include "xmx.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

/* ---- Compact SHA-256 for buffer byte parity checks ---- */

struct sha256_ctx {
	uint32_t state[8];
	uint64_t count;
	uint8_t buf[64];
};

static uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

static void sha256_transform(uint32_t s[8], const uint8_t block[64])
{
	static const uint32_t k[64] = {
		0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
		0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
		0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
		0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
		0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
		0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
		0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
		0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
	};
	uint32_t w[64];
	for (int i = 0; i < 16; i++) {
		w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16)
		     | ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
	}
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = s[0], b = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
	for (int i = 0; i < 64; i++) {
		uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t temp1 = h + S1 + ch + k[i] + w[i];
		uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t temp2 = S0 + maj;
		h = g; g = f; f = e; e = d + temp1;
		d = c; c = b; b = a; a = temp1 + temp2;
	}
	s[0] += a; s[1] += b; s[2] += c; s[3] += d; s[4] += e; s[5] += f; s[6] += g; s[7] += h;
}

static void sha256_hex(const void *data, size_t len, char out[65])
{
	struct sha256_ctx ctx = {
		{ 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
		  0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u },
		0, { 0 }
	};
	const uint8_t *p = (const uint8_t *)data;
	while (len > 0) {
		size_t idx = (size_t)(ctx.count & 63u);
		size_t take = 64u - idx;
		if (take > len) take = len;
		memcpy(ctx.buf + idx, p, take);
		ctx.count += take;
		p += take;
		len -= take;
		if ((ctx.count & 63u) == 0) sha256_transform(ctx.state, ctx.buf);
	}
	uint64_t total_bits = ctx.count * 8u;
	uint8_t pad = 0x80u;
	size_t idx = (size_t)(ctx.count & 63u);
	ctx.buf[idx++] = pad;
	if (idx > 56) {
		memset(ctx.buf + idx, 0, 64u - idx);
		sha256_transform(ctx.state, ctx.buf);
		idx = 0;
	}
	memset(ctx.buf + idx, 0, 56u - idx);
	for (int i = 0; i < 8; i++) ctx.buf[56 + i] = (uint8_t)(total_bits >> ((7 - i) * 8));
	sha256_transform(ctx.state, ctx.buf);
	for (int i = 0; i < 8; i++) snprintf(out + i * 8, 9, "%08x", ctx.state[i]);
	out[64] = '\0';
}

/* ---- Host Unit Tests ---- */

static void test_half_roundtrip(void)
{
	assert(nr_float_to_half(0.0f) == 0x0000u);
	assert(nr_float_to_half(-0.0f) == 0x8000u);
	assert(nr_float_to_half(1.0f) == 0x3C00u);
	assert(nr_float_to_half(-2.0f) == 0xC000u);
	assert(nr_float_to_half(INFINITY) == 0x7C00u);
	assert(nr_float_to_half(-INFINITY) == 0xFC00u);
	for (uint32_t h = 0; h < 65536u; h++) {
		float f = nr_half_to_float((uint16_t)h);
		uint16_t h2 = nr_float_to_half(f);
		if ((h & 0x7FFFu) > 0x7C00u) {
			/* NaN keeps sign and becomes quiet */
			assert((h2 & 0x7FFFu) > 0x7C00u);
			assert((h2 & 0x8000u) == (h & 0x8000u));
		} else {
			assert(h2 == (uint16_t)h);
		}
	}
}

static void test_e4m3_encode(void)
{
	int16_t lut[65536];
	nr_e4m3_build_lookup(lut);
	int count = 0;
	for (uint32_t i = 0; i < 65536u; i++) {
		if (lut[i] >= 0) count++;
	}
	assert(count == 254);
	assert(lut[0x0000u] == 0x00);
	assert(lut[0x8000u] == 0x80);
	assert(lut[0x3C00u] == 0x38); /* 1.0 */
	assert(lut[0xBC00u] == 0xB8); /* -1.0 */

	uint16_t in4[4] = { 0x3C00u, 0x4000u, 0x8000u, 0xBC00u }; /* 1, 2, -0, -1 */
	uint8_t out4[4] = { 0 };
	assert(nr_e4m3_encode_f16(in4, 4, 4, out4) == 0);
	/* swizzle [0, 2, 1, 3] */
	assert(out4[0] == (uint8_t)lut[in4[0]]);
	assert(out4[1] == (uint8_t)lut[in4[2]]);
	assert(out4[2] == (uint8_t)lut[in4[1]]);
	assert(out4[3] == (uint8_t)lut[in4[3]]);

	uint16_t bad[4] = { 0x3C01u, 0x3C00u, 0x3C00u, 0x3C00u }; /* not representable in E4M3 */
	assert(nr_e4m3_encode_f16(bad, 4, 4, out4) != 0);
	assert(nr_e4m3_encode_f16(in4, 4, 2, out4) != 0); /* cols % 4 != 0 */
}

static void write_temp_safetensors(const char *path, const char *json, const void *payload, size_t plen)
{
	FILE *f = fopen(path, "wb");
	assert(f != NULL);
	uint64_t hlen = (uint64_t)strlen(json);
	uint8_t hdr[8];
	for (int i = 0; i < 8; i++) hdr[i] = (uint8_t)(hlen >> (8 * i));
	assert(fwrite(hdr, 1, 8, f) == 8);
	assert(fwrite(json, 1, (size_t)hlen, f) == (size_t)hlen);
	if (plen) assert(fwrite(payload, 1, plen, f) == plen);
	fclose(f);
}

static void test_safetensors_and_topology(void)
{
	char tmp_path[256];
#ifdef _WIN32
	snprintf(tmp_path, sizeof tmp_path, "work/test_st_%d.safetensors", _getpid());
#else
	snprintf(tmp_path, sizeof tmp_path, "work/test_st_%d.safetensors", (int)getpid());
#endif
	/* Build synthetic Preset B metadata & minimal tensors to test parser + topology_init. */
	const char *json =
		"{"
		"\"__metadata__\":{\"fully_logical\":\"true\",\"note\":\"a\\\"b\\\\c\\u0020\"},"
		"\"b\\u006c\\u006fck0.layer0.qkv_weight\":{\"shape\":[2,6],\"data_offsets\":[0,24],\"dtype\":\"F16\"},"
		"\"scale\":{\"dtype\":\"F32\",\"shape\":[2],\"data_offsets\":[24,32]}"
		"}";
	uint8_t payload[32];
	memset(payload, 0, sizeof payload);
	uint16_t h1 = nr_float_to_half(1.5f);
	memcpy(payload, &h1, 2);
	float f1 = -2.25f;
	memcpy(payload + 24, &f1, 4);
	write_temp_safetensors(tmp_path, json, payload, sizeof payload);

	struct nr_safetensors st;
	char err[256];
	assert(nr_st_open(tmp_path, &st, err, sizeof err) == 0);
	assert(st.count == 2);
	const struct nr_st_tensor *t1 = nr_st_find(&st, "block0.layer0.qkv_weight");
	assert(t1 && t1->dtype == NR_ST_F16 && t1->ndim == 2 && t1->shape[0] == 2 && t1->shape[1] == 6);
	float buf[12];
	assert(nr_st_read_f32(t1, buf, 12) == 0);
	assert(buf[0] == 1.5f);
	const struct nr_st_tensor *t2 = nr_st_find(&st, "scale");
	assert(t2 && t2->dtype == NR_ST_F32 && t2->ndim == 1 && t2->shape[0] == 2);
	assert(nr_st_read_f32(t2, buf, 12) == 0);
	assert(buf[0] == -2.25f);
	nr_st_close(&st);

	/* Missing fully_logical must fail */
	const char *bad_json = "{\"__metadata__\":{\"fully_logical\":\"false\"}}";
	write_temp_safetensors(tmp_path, bad_json, NULL, 0);
	assert(nr_st_open(tmp_path, &st, err, sizeof err) != 0);
	remove(tmp_path);

	/* Topology checks for A and B */
	int da[5] = { 4, 4, 6, 8, 8 }, db[5] = { 2, 2, 2, 2, 2 };
	struct nr_topology ta, tb;
	assert(nr_topology_init(&ta, da, err, sizeof err) == 0);
	assert(ta.preset == 'A' && ta.block_count == 71 && ta.merge == 39 && ta.head == 70);
	assert(nr_topology_init(&tb, db, err, sizeof err) == 0);
	assert(tb.preset == 'B' && tb.block_count == 31 && tb.merge == 19 && tb.head == 30);

	int oy, ox;
	nr_topology_window_origin(&ta, 0, &oy, &ox); assert(oy == 0 && ox == 0);
	nr_topology_window_origin(&ta, 2, &oy, &ox); assert(oy == -4 && ox == -4);
	nr_topology_window_origin(&ta, 3, &oy, &ox); assert(oy == 0 && ox == -4);
	nr_topology_window_origin(&ta, 4, &oy, &ox); assert(oy == -4 && ox == 0);
	nr_topology_window_origin(&ta, 70, &oy, &ox); assert(oy == -4 && ox == -4);

	assert(nr_preset_of(NULL) == 'A');
	assert(nr_preset_of("b") == 'B');
	assert(nr_preset_of("  B ") == 'B');
	assert(nr_preset_of("bogus") == 'A');
}

static void test_transforms(void)
{
	/* _fused_branched_f16: G=2, (2, 4, 2, 32, 32) */
	size_t G = 2;
	size_t exp_n = G * 4u * G * 32u * 32u;
	size_t br_n = G * 4u * 32u * 32u;
	uint16_t *exp_src = (uint16_t *)malloc(exp_n * 2u);
	uint16_t *br_src = (uint16_t *)malloc(br_n * 2u);
	uint16_t *exp_dst = (uint16_t *)malloc(exp_n * 2u);
	uint16_t *br_dst = (uint16_t *)malloc(br_n * 2u);
	assert(exp_src && br_src && exp_dst && br_dst);
	for (size_t i = 0; i < exp_n; i++) exp_src[i] = (uint16_t)(i & 0x3FFFu);
	for (size_t i = 0; i < br_n; i++) br_src[i] = (uint16_t)((i * 3u) & 0x3FFFu);

	struct nr_st_tensor exp_t = { "exp", NR_ST_F16, 5, { 2, 4, 2, 32, 32 }, exp_n, 0, exp_n * 2u, exp_src };
	struct nr_st_tensor br_t = { "br", NR_ST_F16, 4, { 2, 4, 32, 32 }, br_n, 0, br_n * 2u, br_src };
	assert(nr_fused_branched_f16(&exp_t, &br_t, exp_dst, exp_n, br_dst, br_n) == 0);
	/* Check element (oh=1, ih=0, r=5, br=3, c=17) */
	size_t dst_idx = (((1u * 2u + 0u) * 32u + 5u) * 128u) + (3u * 32u + 17u);
	size_t src_idx = ((((1u * 4u + 3u) * 2u + 0u) * 32u + 5u) * 32u) + 17u;
	assert(exp_dst[dst_idx] == exp_src[src_idx]);
	assert(memcmp(br_dst, br_src, br_n * 2u) == 0);

	free(exp_src); free(br_src); free(exp_dst); free(br_dst);
}

/* ---- GPU Parity Dump Mode ---- */

static void dump_wbuf(FILE *out, const char *label, const struct nr_wbuf *w)
{
	if (w->id < 0) return;
	uint8_t *buf = (uint8_t *)malloc((size_t)w->nbytes);
	assert(buf != NULL);
	if (xmx_buf_download(w->id, buf, 0, (unsigned long long)w->nbytes) != 0) {
		fprintf(stderr, "xmx_buf_download failed for %s: %s\n", label, xmx_error());
		exit(1);
	}
	char hex[65];
	sha256_hex(buf, (size_t)w->nbytes, hex);
	fprintf(out, "%s\t%llu\t%d\t%d\t%s\n",
		label, (unsigned long long)w->nbytes, w->e4m3, w->by_column, hex);
	free(buf);
}

static int dump_gpu_parity(const char *st_path, const char *work_dir,
			   const struct nr_weight_caps *caps, const char *out_path)
{
	char p_gemm[512], p_unary[512], p_row[512], p_hist[512], p_tiled[512], p_staged[512];
	snprintf(p_gemm, sizeof p_gemm, "%s/gemm_resident.spv", work_dir);
	snprintf(p_unary, sizeof p_unary, "%s/resident.spv", work_dir);
	snprintf(p_row, sizeof p_row, "%s/attention.spv", work_dir);
	snprintf(p_hist, sizeof p_hist, "%s/history.spv", work_dir);
	snprintf(p_tiled, sizeof p_tiled, "%s/gemm_tiled.spv", work_dir);
	snprintf(p_staged, sizeof p_staged, "%s/gemm_staged.spv", work_dir);
	if (xmx_init(p_gemm) != 0 || xmx_res_init(p_gemm, p_unary, p_row, p_hist, p_tiled, p_staged) != 0) {
		fprintf(stderr, "xmx init failed: %s\n", xmx_error());
		return 1;
	}

	struct nr_safetensors st;
	char err[256];
	if (nr_st_open(st_path, &st, err, sizeof err) != 0) {
		fprintf(stderr, "nr_st_open failed: %s\n", err);
		return 1;
	}
	struct nr_device_weights dw;
	if (nr_device_weights_init(&dw, &st, caps, err, sizeof err) != 0) {
		fprintf(stderr, "nr_device_weights_init failed: %s\n", err);
		nr_st_close(&st);
		return 1;
	}

	FILE *out = fopen(out_path, "wb");
	if (!out) {
		fprintf(stderr, "cannot open %s\n", out_path);
		nr_device_weights_free(&dw);
		nr_st_close(&st);
		return 1;
	}
	fprintf(out, "META\tpreset=%c\tblock_count=%d\tblend_scale=%.9g\n",
		dw.topo.preset ? dw.topo.preset : '?', dw.topo.block_count, (double)dw.blend_scale);

	dump_wbuf(out, "edge.adapter", &dw.adapter);
	dump_wbuf(out, "edge.bottleneck.w0", &dw.bottleneck.weight0);
	dump_wbuf(out, "edge.decoder_in.w0", &dw.decoder_input.weight0);
	dump_wbuf(out, "edge.decoder_in.sine", &dw.decoder_input.sine);
	dump_wbuf(out, "edge.merge_sin", &dw.merge_sin);
	dump_wbuf(out, "edge.merge_cos", &dw.merge_cos);
	dump_wbuf(out, "edge.merge_sincos", &dw.merge_sincos);
	dump_wbuf(out, "edge.head", &dw.head);

	char lbl[128];
	/* Build all blocks and edges in topology order */
	const struct nr_block_weights *b = nr_device_weights_block(&dw, &st, dw.topo.stem, 1, NR_BLOCK_WINDOW, err, sizeof err);
	assert(b != NULL);
	for (int lv = 0; lv < 4; lv++) {
		int h = dw.topo.encoder[lv].heads;
		for (int i = 0; i < dw.topo.encoder[lv].count; i++) {
			b = nr_device_weights_block(&dw, &st, dw.topo.encoder[lv].blocks[i], h, NR_BLOCK_WINDOW, err, sizeof err);
			assert(b != NULL);
		}
		int tr = dw.topo.encoder[lv].transition;
		b = nr_device_weights_block(&dw, &st, tr, h, NR_BLOCK_WINDOW, err, sizeof err);
		assert(b != NULL);
		const struct nr_edge_weights *e = nr_device_weights_edge(&dw, &st, tr, 0, err, sizeof err);
		assert(e != NULL);
		snprintf(lbl, sizeof lbl, "down.%d.w0", tr);
		dump_wbuf(out, lbl, &e->weight0);
	}
	for (int i = 0; i < dw.topo.split_encoder_count; i++) {
		b = nr_device_weights_block(&dw, &st, dw.topo.split_encoder[i], 16, NR_BLOCK_SPLIT, err, sizeof err);
		assert(b != NULL);
	}
	for (int i = 0; i < NR_BOTTLENECK_DEPTH; i++) {
		b = nr_device_weights_block(&dw, &st, dw.topo.bottleneck[i], 32, NR_BLOCK_GLOBAL, err, sizeof err);
		assert(b != NULL);
	}
	for (int i = 0; i < dw.topo.split_decoder_count; i++) {
		b = nr_device_weights_block(&dw, &st, dw.topo.split_decoder[i], 16, NR_BLOCK_SPLIT, err, sizeof err);
		assert(b != NULL);
	}
	for (int i = 0; i < 4; i++) {
		int up = dw.topo.decoder[i].upsample, h = dw.topo.decoder[i].heads;
		const struct nr_edge_weights *e = nr_device_weights_edge(&dw, &st, up, 1, err, sizeof err);
		assert(e != NULL);
		snprintf(lbl, sizeof lbl, "up.%d.w0", up); dump_wbuf(out, lbl, &e->weight0);
		snprintf(lbl, sizeof lbl, "up.%d.sine", up); dump_wbuf(out, lbl, &e->sine);
		b = nr_device_weights_block(&dw, &st, up, h, NR_BLOCK_WINDOW, err, sizeof err);
		assert(b != NULL);
		for (int j = 0; j < dw.topo.decoder[i].count; j++) {
			b = nr_device_weights_block(&dw, &st, dw.topo.decoder[i].blocks[j], h, NR_BLOCK_WINDOW, err, sizeof err);
			assert(b != NULL);
		}
	}
	b = nr_device_weights_block(&dw, &st, dw.topo.head, 1, NR_BLOCK_WINDOW, err, sizeof err);
	assert(b != NULL);

	for (int i = 0; i < dw.topo.block_count; i++) {
		const struct nr_block_weights *bw = &dw.blocks[i];
		if (bw->kind == NR_BLOCK_NONE) {
			assert(i == dw.topo.merge);
			continue;
		}
		snprintf(lbl, sizeof lbl, "b%d.meta\t%d\t%d\t%d\t%d\t%d\t%d\t%d",
			 i, bw->kind, bw->heads, bw->channels, bw->branched, bw->groups, bw->origin_y, bw->origin_x);
		fprintf(out, "%s\n", lbl);
		snprintf(lbl, sizeof lbl, "b%d.qkv", i); dump_wbuf(out, lbl, &bw->qkv);
		snprintf(lbl, sizeof lbl, "b%d.out", i); dump_wbuf(out, lbl, &bw->out);
		snprintf(lbl, sizeof lbl, "b%d.bias", i); dump_wbuf(out, lbl, &bw->bias);
		snprintf(lbl, sizeof lbl, "b%d.scale", i); dump_wbuf(out, lbl, &bw->scale);
		snprintf(lbl, sizeof lbl, "b%d.attn_cos", i); dump_wbuf(out, lbl, &bw->attn_cos);
		snprintf(lbl, sizeof lbl, "b%d.ffn_cos", i); dump_wbuf(out, lbl, &bw->ffn_cos);
		snprintf(lbl, sizeof lbl, "b%d.expand", i); dump_wbuf(out, lbl, &bw->expand);
		snprintf(lbl, sizeof lbl, "b%d.branch", i); dump_wbuf(out, lbl, &bw->branch);
		snprintf(lbl, sizeof lbl, "b%d.ffn_out", i); dump_wbuf(out, lbl, &bw->ffn_out);
		snprintf(lbl, sizeof lbl, "b%d.first", i); dump_wbuf(out, lbl, &bw->first);
		snprintf(lbl, sizeof lbl, "b%d.project", i); dump_wbuf(out, lbl, &bw->project);
		snprintf(lbl, sizeof lbl, "b%d.weight3", i); dump_wbuf(out, lbl, &bw->weight3);
		snprintf(lbl, sizeof lbl, "b%d.ffn_proj", i); dump_wbuf(out, lbl, &bw->ffn_proj);
	}

	fclose(out);
	nr_device_weights_free(&dw);
	nr_st_close(&st);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 10 && !strcmp(argv[1], "--dump-gpu")) {
		struct nr_weight_caps caps;
		nr_weight_caps_from_runtime(&caps, atoi(argv[8]));
		caps.e4m3_weights = atoi(argv[4]);
		caps.weights_by_column = atoi(argv[5]);
		caps.fused_by_column = atoi(argv[6]);
		caps.staged_window_packed = atoi(argv[7]);
		return dump_gpu_parity(argv[2], argv[3], &caps, argv[9]);
	}
	test_half_roundtrip();
	test_e4m3_encode();
	test_safetensors_and_topology();
	test_transforms();
	printf("test_weights_c: all host unit checks passed\n");
	return 0;
}
