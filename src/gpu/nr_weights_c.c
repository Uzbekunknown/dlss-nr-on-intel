/*
 * nr_weights_c.c — topology, E4M3 quantization, weight layout transforms, and DeviceWeights.
 */
#include "nr_weights_c.h"
#include "xmx.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t cap, const char *fmt, ...)
{
	if (!err || !cap) return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, cap, fmt, ap);
	va_end(ap);
}

static void wbuf_reset(struct nr_wbuf *w)
{
	w->id = -1;
	w->nbytes = 0;
	w->e4m3 = 0;
	w->by_column = 0;
}

static void wbuf_free(struct nr_wbuf *w)
{
	if (w->id >= 0) {
		xmx_buf_destroy(w->id);
		w->id = -1;
	}
	w->nbytes = 0;
	w->e4m3 = 0;
	w->by_column = 0;
}

static void block_weights_reset(struct nr_block_weights *b)
{
	memset(b, 0, sizeof *b);
	b->kind = NR_BLOCK_NONE;
	wbuf_reset(&b->qkv);
	wbuf_reset(&b->out);
	wbuf_reset(&b->bias);
	wbuf_reset(&b->scale);
	wbuf_reset(&b->attn_cos);
	wbuf_reset(&b->ffn_cos);
	wbuf_reset(&b->expand);
	wbuf_reset(&b->branch);
	wbuf_reset(&b->ffn_out);
	wbuf_reset(&b->first);
	wbuf_reset(&b->project);
	wbuf_reset(&b->weight3);
	wbuf_reset(&b->ffn_proj);
}

static void block_weights_free(struct nr_block_weights *b)
{
	wbuf_free(&b->qkv);
	wbuf_free(&b->out);
	wbuf_free(&b->bias);
	wbuf_free(&b->scale);
	wbuf_free(&b->attn_cos);
	wbuf_free(&b->ffn_cos);
	wbuf_free(&b->expand);
	wbuf_free(&b->branch);
	wbuf_free(&b->ffn_out);
	wbuf_free(&b->first);
	wbuf_free(&b->project);
	wbuf_free(&b->weight3);
	wbuf_free(&b->ffn_proj);
	b->kind = NR_BLOCK_NONE;
}

static void edge_weights_reset(struct nr_edge_weights *e)
{
	memset(e, 0, sizeof *e);
	wbuf_reset(&e->weight0);
	wbuf_reset(&e->sine);
}

static void edge_weights_free(struct nr_edge_weights *e)
{
	wbuf_free(&e->weight0);
	wbuf_free(&e->sine);
	e->ready = 0;
}

/* ---- Topology ---- */

int nr_topology_init(struct nr_topology *t, const int depths[5], char *err, size_t err_cap)
{
	if (!t || !depths) { set_err(err, err_cap, "invalid topology args"); return -1; }
	memset(t, 0, sizeof *t);
	for (int i = 0; i < 5; i++) {
		if (depths[i] < 1 || depths[i] > NR_MAX_STAGE_DEPTH) {
			set_err(err, err_cap, "stage depth %d out of range", depths[i]);
			return -1;
		}
		t->depths[i] = depths[i];
	}
	if (depths[0] == 4 && depths[1] == 4 && depths[2] == 6 && depths[3] == 8 && depths[4] == 8)
		t->preset = 'A';
	else if (depths[0] == 2 && depths[1] == 2 && depths[2] == 2 && depths[3] == 2 && depths[4] == 2)
		t->preset = 'B';

	t->stem = 0;
	t->has_phase[0] = 1;
	t->phase[0] = 0;
	int index = 1;

	for (int level = 0; level < 4; level++) {
		int d = t->depths[level];
		t->encoder[level].count = d - 1;
		for (int p = 0; p < d - 1; p++) t->encoder[level].blocks[p] = index + p;
		t->encoder[level].transition = index + d - 1;
		t->encoder[level].heads = 1 << level;
		for (int p = 0; p < d; p++) {
			if (index + p >= NR_MAX_BLOCKS) { set_err(err, err_cap, "too many blocks"); return -1; }
			t->has_phase[index + p] = 1;
			t->phase[index + p] = (uint8_t)(p & 3);
		}
		index += d;
	}

	t->split_encoder_count = t->depths[4];
	for (int p = 0; p < t->depths[4]; p++) {
		if (index + p >= NR_MAX_BLOCKS) { set_err(err, err_cap, "too many blocks"); return -1; }
		t->split_encoder[p] = index + p;
		t->has_phase[index + p] = 1;
		t->phase[index + p] = (uint8_t)(p & 3);
	}
	index += t->depths[4];

	for (int p = 0; p < NR_BOTTLENECK_DEPTH; p++) {
		if (index + p >= NR_MAX_BLOCKS) { set_err(err, err_cap, "too many blocks"); return -1; }
		t->bottleneck[p] = index + p;
	}
	index += NR_BOTTLENECK_DEPTH;

	if (index >= NR_MAX_BLOCKS) { set_err(err, err_cap, "too many blocks"); return -1; }
	t->merge = index++;

	t->split_decoder_count = t->depths[4];
	for (int p = 0; p < t->depths[4]; p++) {
		if (index + p >= NR_MAX_BLOCKS) { set_err(err, err_cap, "too many blocks"); return -1; }
		t->split_decoder[p] = index + p;
		t->has_phase[index + p] = 1;
		t->phase[index + p] = (uint8_t)((t->depths[4] + p) & 3);
	}
	index += t->depths[4];

	for (int i = 0; i < 4; i++) {
		int level = 3 - i;
		int d = t->depths[level];
		t->decoder[i].upsample = index;
		t->decoder[i].count = d - 1;
		for (int p = 0; p < d - 1; p++) t->decoder[i].blocks[p] = index + 1 + p;
		t->decoder[i].skip_level = level;
		t->decoder[i].heads = 1 << level;
		for (int p = 0; p < d; p++) {
			if (index + p >= NR_MAX_BLOCKS) { set_err(err, err_cap, "too many blocks"); return -1; }
			t->has_phase[index + p] = 1;
			t->phase[index + p] = (uint8_t)((d + p) & 3);
		}
		index += d;
	}

	if (index >= NR_MAX_BLOCKS) { set_err(err, err_cap, "too many blocks"); return -1; }
	t->head = index;
	t->has_phase[t->head] = 1;
	t->phase[t->head] = 1;
	t->block_count = index + 1;
	return 0;
}

static int st_has_block_tensor(const struct nr_safetensors *st, int block, const char *suffix)
{
	char name[128];
	snprintf(name, sizeof name, "block%d.%s", block, suffix);
	return nr_st_find(st, name) != NULL;
}

int nr_topology_from_safetensors(const struct nr_safetensors *st, struct nr_topology *t,
				 char *err, size_t err_cap)
{
	if (!st || !t) { set_err(err, err_cap, "invalid args"); return -1; }
	int depths[5] = { 0, 0, 0, 0, 0 };
	int index = 1;
	for (int level = 0; level < 4; level++) {
		int start = index;
		while (!st_has_block_tensor(st, index, "layer0.weight0")) {
			if (!st_has_block_tensor(st, index, "layer0.qkv_weight")) {
				set_err(err, err_cap, "block%d: no window block at level %d", index, level);
				return -1;
			}
			index++;
			if (index >= NR_MAX_BLOCKS) { set_err(err, err_cap, "too many blocks"); return -1; }
		}
		index++;
		depths[level] = index - start;
	}
	int start = index;
	while (!st_has_block_tensor(st, index, "layer4.weight")) {
		if (!st_has_block_tensor(st, index, "layer2.attn_bias")) {
			set_err(err, err_cap, "block%d: no split block in 512 stage", index);
			return -1;
		}
		index++;
		if (index >= NR_MAX_BLOCKS) { set_err(err, err_cap, "too many blocks"); return -1; }
	}
	depths[4] = index + 1 - start;
	if (nr_topology_init(t, depths, err, err_cap)) return -1;

	if (!st_has_block_tensor(st, t->merge, "layer0.conv_weight")) {
		set_err(err, err_cap, "block%d lacks layer0.conv_weight", t->merge);
		return -1;
	}
	if (!st_has_block_tensor(st, t->head, "layer0.blend_scale")) {
		set_err(err, err_cap, "block%d lacks layer0.blend_scale", t->head);
		return -1;
	}
	for (int i = 0; i < NR_BOTTLENECK_DEPTH; i++) {
		if (!st_has_block_tensor(st, t->bottleneck[i], "layer2.qkv_weight")) {
			set_err(err, err_cap, "block%d lacks layer2.qkv_weight", t->bottleneck[i]);
			return -1;
		}
	}
	for (int i = 0; i < t->split_decoder_count; i++) {
		if (!st_has_block_tensor(st, t->split_decoder[i], "layer2.attn_bias")) {
			set_err(err, err_cap, "block%d lacks layer2.attn_bias", t->split_decoder[i]);
			return -1;
		}
	}
	for (int i = 0; i < 4; i++) {
		if (!st_has_block_tensor(st, t->decoder[i].upsample, "layer0.sin")) {
			set_err(err, err_cap, "block%d lacks layer0.sin", t->decoder[i].upsample);
			return -1;
		}
	}
	if (st_has_block_tensor(st, t->block_count, "layer0.qkv_weight")
	    || st_has_block_tensor(st, t->block_count, "layer0.weight")) {
		set_err(err, err_cap, "blocks past head block%d", t->head);
		return -1;
	}
	return 0;
}

void nr_topology_window_origin(const struct nr_topology *t, int index, int *out_y, int *out_x)
{
	static const int oy[4] = { 0, -4, 0, -4 };
	static const int ox[4] = { 0, -4, -4, 0 };
	if (!t || index < 0 || index >= NR_MAX_BLOCKS || !t->has_phase[index]) {
		*out_y = 0;
		*out_x = 0;
		return;
	}
	uint8_t p = t->phase[index] & 3u;
	*out_y = oy[p];
	*out_x = ox[p];
}

int nr_blend_scale_of(const struct nr_safetensors *st, const struct nr_topology *t, float *out)
{
	if (!st || !t || !out) return -1;
	char name[128];
	snprintf(name, sizeof name, "block%d.layer0.blend_scale", t->head);
	const struct nr_st_tensor *tensor = nr_st_find(st, name);
	if (!tensor || tensor->nelem < 1) return -1;
	float val = 0.0f;
	if (tensor->dtype == NR_ST_F32) memcpy(&val, tensor->data, 4);
	else {
		uint16_t h = 0;
		memcpy(&h, tensor->data, 2);
		val = nr_half_to_float(h);
	}
	*out = val;
	return 0;
}

char nr_preset_of(const char *value)
{
	if (!value) return 'A';
	while (*value && isspace((unsigned char)*value)) value++;
	if (!*value) return 'A';
	char ch = (char)toupper((unsigned char)*value);
	const char *tail = value + 1;
	while (*tail && isspace((unsigned char)*tail)) tail++;
	if (*tail != '\0') return 'A';
	return (ch == 'A' || ch == 'B') ? ch : 'A';
}

int nr_preset_weights_path(const char *work_dir, char preset, char *out, size_t cap)
{
	if (!work_dir || !out || !cap) return -1;
	char p = (preset == 'B' || preset == 'b') ? 'B' : 'A';
	const char *name = (p == 'B') ? "dlssnr-b-logical.safetensors" : "dlssnr-logical.safetensors";
	size_t len = strlen(work_dir);
	while (len > 0 && (work_dir[len - 1] == '/' || work_dir[len - 1] == '\\')) len--;
	int n = snprintf(out, cap, "%.*s/mlxw/%s", (int)len, work_dir, name);
	return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* ---- E4M3 Lookup & Encoder ---- */

static int e4m3_ready;
static int16_t e4m3_table[65536];

void nr_e4m3_build_lookup(int16_t out_table[65536])
{
	for (size_t i = 0; i < 65536; i++) out_table[i] = -1;
	for (int code = 0; code < 256; code++) {
		if ((code & 0x7F) == 0x7F) continue;
		int exponent = (code >> 3) & 15;
		int mantissa = code & 7;
		double value = (exponent == 0)
			? (mantissa / 8.0) * ldexp(1.0, -6)
			: (1.0 + mantissa / 8.0) * ldexp(1.0, exponent - 7);
		float fv = (code & 0x80) ? (float)(-value) : (float)value;
		uint16_t hbits = nr_float_to_half(fv);
		out_table[hbits] = (int16_t)code;
	}
}

static const int16_t *get_e4m3_table(void)
{
	if (!e4m3_ready) {
		nr_e4m3_build_lookup(e4m3_table);
		e4m3_ready = 1;
	}
	return e4m3_table;
}

int nr_e4m3_encode_f16(const uint16_t *src, size_t nelem, size_t cols, uint8_t *dst)
{
	if (!src || !dst || !cols || (cols % 4u) != 0 || (nelem % 4u) != 0) return -1;
	const int16_t *tbl = get_e4m3_table();
	for (size_t i = 0; i < nelem; i += 4) {
		int16_t c0 = tbl[src[i + 0]];
		int16_t c1 = tbl[src[i + 1]];
		int16_t c2 = tbl[src[i + 2]];
		int16_t c3 = tbl[src[i + 3]];
		if ((c0 | c1 | c2 | c3) < 0) return -1;
		dst[i + 0] = (uint8_t)c0;
		dst[i + 1] = (uint8_t)c2;
		dst[i + 2] = (uint8_t)c1;
		dst[i + 3] = (uint8_t)c3;
	}
	return 0;
}

/* ---- Weight Layout Transforms ---- */

static int swizzle_ready;
static uint16_t bias_swizzle[4096];

static const uint16_t *get_bias_swizzle(void)
{
	if (!swizzle_ready) {
		for (int entry = 0; entry < 4096; entry++) {
			int q = entry / 64, k = entry % 64;
			int qy = q / 8, qx = q % 8;
			int ky = k / 8, kx = k % 8;
			bias_swizzle[entry] = (uint16_t)(
				(((qy >> 2) & 1) << 11) |
				(((qx >> 2) & 1) << 10) |
				(((ky >> 2) & 1) << 9) |
				(((kx >> 2) & 1) << 8) |
				(((qy >> 0) & 1) << 7) |
				(((qx >> 1) & 1) << 6) |
				(((qx >> 0) & 1) << 5) |
				(((ky >> 0) & 1) << 4) |
				(((kx >> 1) & 1) << 3) |
				(((ky >> 1) & 1) << 2) |
				(((qy >> 1) & 1) << 1) |
				((kx >> 0) & 1));
		}
		swizzle_ready = 1;
	}
	return bias_swizzle;
}

int nr_recover_attention_bias_f32(const struct nr_st_tensor *t, float *dst, size_t max_elems)
{
	if (!t || !dst || t->ndim != 3 || t->shape[1] != 64 || t->shape[2] != 64) return -1;
	size_t heads = (size_t)t->shape[0];
	size_t total = heads * 4096u;
	if (total > max_elems) return -1;
	const uint16_t *swz = get_bias_swizzle();
	if (t->dtype == NR_ST_F16) {
		const uint16_t *src = (const uint16_t *)t->data;
		for (size_t h = 0; h < heads; h++) {
			const uint16_t *hs = src + h * 4096u;
			float *hd = dst + h * 4096u;
			for (size_t i = 0; i < 4096u; i++) hd[i] = nr_half_to_float(hs[swz[i]]);
		}
	} else {
		const float *src = (const float *)t->data;
		for (size_t h = 0; h < heads; h++) {
			const float *hs = src + h * 4096u;
			float *hd = dst + h * 4096u;
			for (size_t i = 0; i < 4096u; i++) hd[i] = hs[swz[i]];
		}
	}
	return 0;
}

int nr_fused_branched_f16(const struct nr_st_tensor *exp_t, const struct nr_st_tensor *br_t,
			  uint16_t *exp_out, size_t exp_cap,
			  uint16_t *br_out, size_t br_cap)
{
	if (!exp_t || !br_t || exp_t->ndim != 5 || br_t->ndim != 4) return -1;
	uint64_t g = exp_t->shape[0];
	if (exp_t->shape[1] != 4 || exp_t->shape[2] != g || exp_t->shape[3] != 32 || exp_t->shape[4] != 32)
		return -1;
	if (br_t->shape[0] != g || br_t->shape[1] != 4 || br_t->shape[2] != 32 || br_t->shape[3] != 32)
		return -1;
	if (exp_t->nelem > exp_cap || br_t->nelem > br_cap) return -1;

	/* expansion_weight.transpose(0, 2, 3, 1, 4).reshape(G, G*32, 128) */
	size_t G = (size_t)g;
	if (exp_t->dtype == NR_ST_F16) {
		const uint16_t *s = (const uint16_t *)exp_t->data;
		size_t out_idx = 0;
		for (size_t oh = 0; oh < G; oh++) {
			for (size_t ih = 0; ih < G; ih++) {
				for (size_t r = 0; r < 32; r++) {
					for (size_t br = 0; br < 4; br++) {
						const uint16_t *row = s + ((((oh * 4u + br) * G + ih) * 32u + r) * 32u);
						memcpy(exp_out + out_idx, row, 32u * sizeof(uint16_t));
						out_idx += 32u;
					}
				}
			}
		}
	} else {
		const float *s = (const float *)exp_t->data;
		size_t out_idx = 0;
		for (size_t oh = 0; oh < G; oh++) {
			for (size_t ih = 0; ih < G; ih++) {
				for (size_t r = 0; r < 32; r++) {
					for (size_t br = 0; br < 4; br++) {
						const float *row = s + ((((oh * 4u + br) * G + ih) * 32u + r) * 32u);
						for (size_t c = 0; c < 32; c++)
							exp_out[out_idx++] = nr_float_to_half(row[c]);
					}
				}
			}
		}
	}
	return nr_st_read_f16(br_t, br_out, br_cap);
}

/* ---- GPU Buffer Upload ---- */

static int upload_bytes_buf(const void *data, size_t nbytes, struct nr_wbuf *out)
{
	wbuf_reset(out);
	int id = xmx_buf_create((unsigned long long)nbytes);
	if (id < 0) return -1;
	if (xmx_buf_upload(id, data, 0, (unsigned long long)nbytes) != 0) {
		xmx_buf_destroy(id);
		return -1;
	}
	out->id = id;
	out->nbytes = (uint64_t)nbytes;
	return 0;
}

int nr_upload_f16_buf(const uint16_t *data, size_t nelem, struct nr_wbuf *out)
{
	return upload_bytes_buf(data, nelem * 2u, out);
}

int nr_upload_f32_buf(const float *data, size_t nelem, struct nr_wbuf *out)
{
	return upload_bytes_buf(data, nelem * 4u, out);
}

int nr_upload_st_f32(const struct nr_st_tensor *t, struct nr_wbuf *out)
{
	if (!t || !out) return -1;
	if (t->dtype == NR_ST_F32) return upload_bytes_buf(t->data, (size_t)t->nbytes, out);
	float *tmp = (float *)malloc((size_t)t->nelem * sizeof(float));
	if (!tmp) return -1;
	int r = nr_st_read_f32(t, tmp, (size_t)t->nelem);
	if (!r) r = nr_upload_f32_buf(tmp, (size_t)t->nelem, out);
	free(tmp);
	return r;
}

int nr_upload_st_f16(const struct nr_st_tensor *t, struct nr_wbuf *out)
{
	if (!t || !out) return -1;
	if (t->dtype == NR_ST_F16) return upload_bytes_buf(t->data, (size_t)t->nbytes, out);
	uint16_t *tmp = (uint16_t *)malloc((size_t)t->nelem * sizeof(uint16_t));
	if (!tmp) return -1;
	int r = nr_st_read_f16(t, tmp, (size_t)t->nelem);
	if (!r) r = nr_upload_f16_buf(tmp, (size_t)t->nelem, out);
	free(tmp);
	return r;
}

int nr_upload_weight_f16(const uint16_t *data, int ndim, const uint64_t *shape,
			 const struct nr_weight_caps *caps, int want_e4m3,
			 int by_column_override, struct nr_wbuf *out)
{
	if (!data || ndim < 1 || !shape || !caps || !out) return -1;
	wbuf_reset(out);

	size_t rows = ndim >= 2 ? (size_t)shape[ndim - 2] : 1u;
	size_t cols = (size_t)shape[ndim - 1];
	size_t batch = 1u;
	for (int i = 0; i < ndim - 2; i++) batch *= (size_t)shape[i];
	size_t nelem = batch * rows * cols;

	int by_column;
	if (by_column_override >= 0) {
		by_column = by_column_override != 0;
	} else {
		by_column = (caps->weights_by_column && ndim >= 2 && cols > 32u
			     && (cols % 32u) == 0 && (rows % 32u) == 0);
	}

	uint16_t *transposed = NULL;
	const uint16_t *stored = data;
	size_t stored_cols = cols;
	if (by_column && ndim >= 2) {
		transposed = (uint16_t *)malloc(nelem * sizeof(uint16_t));
		if (!transposed) return -1;
		for (size_t b = 0; b < batch; b++) {
			const uint16_t *src = data + b * rows * cols;
			uint16_t *dst = transposed + b * rows * cols;
			for (size_t r = 0; r < rows; r++)
				for (size_t c = 0; c < cols; c++)
					dst[c * rows + r] = src[r * cols + c];
		}
		stored = transposed;
		stored_cols = rows;
	}

	int uploaded = 0;
	if (want_e4m3 && caps->e4m3_weights && stored_cols > 0 && (stored_cols % 4u) == 0) {
		uint8_t *codes = (uint8_t *)malloc(nelem);
		if (codes) {
			if (nr_e4m3_encode_f16(stored, nelem, stored_cols, codes) == 0) {
				if (upload_bytes_buf(codes, nelem, out) == 0) {
					if (xmx_buf_mark_e4m3(out->id) != 0) {
						wbuf_free(out);
						free(codes);
						free(transposed);
						return -1;
					}
					out->e4m3 = 1;
					uploaded = 1;
				}
			}
			free(codes);
		}
	}

	if (!uploaded) {
		if (nr_upload_f16_buf(stored, nelem, out) != 0) {
			free(transposed);
			return -1;
		}
	}
	free(transposed);

	if (by_column) {
		if (xmx_buf_mark_by_column(out->id) != 0) {
			wbuf_free(out);
			return -1;
		}
		out->by_column = 1;
	}
	return 0;
}

static int upload_st_weight(const struct nr_safetensors *st, const char *name,
			    const struct nr_weight_caps *caps, int want_e4m3,
			    int by_column_override, struct nr_wbuf *out,
			    char *err, size_t err_cap)
{
	const struct nr_st_tensor *t = nr_st_find(st, name);
	if (!t) {
		set_err(err, err_cap, "missing weight %s", name);
		return -1;
	}
	if (t->dtype == NR_ST_F16) {
		if (nr_upload_weight_f16((const uint16_t *)t->data, t->ndim, t->shape,
					 caps, want_e4m3, by_column_override, out)) {
			set_err(err, err_cap, "upload failed for %s: %s", name, xmx_error());
			return -1;
		}
		return 0;
	}
	uint16_t *tmp = (uint16_t *)malloc((size_t)t->nelem * sizeof(uint16_t));
	if (!tmp) { set_err(err, err_cap, "out of memory"); return -1; }
	int r = nr_st_read_f16(t, tmp, (size_t)t->nelem);
	if (!r) r = nr_upload_weight_f16(tmp, t->ndim, t->shape, caps, want_e4m3, by_column_override, out);
	free(tmp);
	if (r) set_err(err, err_cap, "upload failed for %s: %s", name, xmx_error());
	return r;
}

static const struct nr_st_tensor *require_tensor(const struct nr_safetensors *st, const char *name,
						 char *err, size_t err_cap)
{
	const struct nr_st_tensor *t = nr_st_find(st, name);
	if (!t) set_err(err, err_cap, "missing weight %s", name);
	return t;
}

static int wide_e4m3_for(const struct nr_weight_caps *caps, int channels, int transition)
{
	if (!caps->staged_window_packed) return 0;
	if (caps->wide_e4m3_all) return 1;
	if (transition || caps->wide_e4m3_min <= 0) return 0;
	return channels >= caps->wide_e4m3_min;
}

/* ---- DeviceWeights ---- */

void nr_weight_caps_from_runtime(struct nr_weight_caps *caps, int fuse_branched_ffn)
{
	memset(caps, 0, sizeof *caps);
	caps->e4m3_weights = xmx_e4m3_weights();
	caps->weights_by_column = xmx_weights_by_column();
	caps->fused_by_column = xmx_fused_by_column();
	caps->staged_window_packed = xmx_staged_window_packed();
	caps->fuse_branched_ffn = fuse_branched_ffn != 0;
	const char *c32 = getenv("NR_C32_BY_COLUMN");
	caps->c32_by_column = (!c32 || strcmp(c32, "0") != 0);
	const char *wide = getenv("NR_WIDE_E4M3");
	if (!wide || !*wide) wide = "512";
	if (!strcmp(wide, "0")) {
		caps->wide_e4m3_all = 0;
		caps->wide_e4m3_min = 0;
	} else if (!strcmp(wide, "all")) {
		caps->wide_e4m3_all = 1;
		caps->wide_e4m3_min = 0;
	} else {
		caps->wide_e4m3_all = 0;
		caps->wide_e4m3_min = atoi(wide);
	}
}

static int init_edge(struct nr_edge_weights *e, const struct nr_safetensors *st,
		     const struct nr_weight_caps *caps, int index, int is_up,
		     const char *w0_name, const char *sine_name, char *err, size_t err_cap)
{
	edge_weights_reset(e);
	e->index = index;
	e->is_up = is_up;
	const struct nr_st_tensor *w0 = require_tensor(st, w0_name, err, err_cap);
	if (!w0 || w0->ndim < 2) {
		set_err(err, err_cap, "bad edge weight %s", w0_name);
		return -1;
	}
	e->out_channels = (int)w0->shape[1];
	if (upload_st_weight(st, w0_name, caps, 0, -1, &e->weight0, err, err_cap)) {
		edge_weights_free(e);
		return -1;
	}
	if (sine_name) {
		const struct nr_st_tensor *sin_t = require_tensor(st, sine_name, err, err_cap);
		if (!sin_t || nr_upload_st_f32(sin_t, &e->sine)) {
			set_err(err, err_cap, "edge sine upload failed (%s)", sine_name);
			edge_weights_free(e);
			return -1;
		}
	}
	e->ready = 1;
	return 0;
}

int nr_device_weights_init(struct nr_device_weights *dw, const struct nr_safetensors *st,
			   const struct nr_weight_caps *caps, char *err, size_t err_cap)
{
	if (!dw || !st || !caps) { set_err(err, err_cap, "invalid args"); return -1; }
	memset(dw, 0, sizeof *dw);
	wbuf_reset(&dw->adapter);
	wbuf_reset(&dw->merge_sin);
	wbuf_reset(&dw->merge_cos);
	wbuf_reset(&dw->merge_sincos);
	wbuf_reset(&dw->head);
	edge_weights_reset(&dw->bottleneck);
	edge_weights_reset(&dw->decoder_input);
	for (int i = 0; i < NR_MAX_BLOCKS; i++) {
		block_weights_reset(&dw->blocks[i]);
		edge_weights_reset(&dw->down_edges[i]);
		edge_weights_reset(&dw->up_edges[i]);
	}
	dw->caps = *caps;

	if (nr_topology_from_safetensors(st, &dw->topo, err, err_cap)) goto fail;
	if (nr_blend_scale_of(st, &dw->topo, &dw->blend_scale)) {
		set_err(err, err_cap, "missing blend_scale");
		goto fail;
	}

	const struct nr_st_tensor *adapter_t = require_tensor(st, "block0.layer0.input_adapter_weight",
							      err, err_cap);
	if (!adapter_t || nr_upload_st_f16(adapter_t, &dw->adapter)) {
		set_err(err, err_cap, "adapter upload failed");
		goto fail;
	}

	char n1[128], n2[128];
	int split_last = dw->topo.split_encoder[dw->topo.split_encoder_count - 1];
	snprintf(n1, sizeof n1, "block%d.layer4.weight", split_last);
	if (init_edge(&dw->bottleneck, st, &dw->caps, split_last, 0, n1, NULL, err, err_cap)) goto fail;

	snprintf(n1, sizeof n1, "block%d.layer0.conv_weight", dw->topo.merge);
	snprintf(n2, sizeof n2, "block%d.layer0.inp_upsample_sin", dw->topo.merge);
	if (init_edge(&dw->decoder_input, st, &dw->caps, dw->topo.merge, 1, n1, n2, err, err_cap)) goto fail;

	snprintf(n1, sizeof n1, "block%d.layer0.inp_merge_sin", dw->topo.head);
	snprintf(n2, sizeof n2, "block%d.layer0.inp_merge_cos", dw->topo.head);
	const struct nr_st_tensor *msin = require_tensor(st, n1, err, err_cap);
	const struct nr_st_tensor *mcos = require_tensor(st, n2, err, err_cap);
	if (!msin || !mcos || msin->nelem > 1024 || mcos->nelem > 1024) goto fail;
	if (nr_upload_st_f32(msin, &dw->merge_sin) || nr_upload_st_f32(mcos, &dw->merge_cos)) {
		set_err(err, err_cap, "merge sin/cos upload failed");
		goto fail;
	}
	size_t nsin = (size_t)msin->nelem, ncos = (size_t)mcos->nelem;
	float *sincos = (float *)malloc((nsin + ncos) * sizeof(float));
	if (!sincos) { set_err(err, err_cap, "out of memory"); goto fail; }
	if (nr_st_read_f32(msin, sincos, nsin) || nr_st_read_f32(mcos, sincos + nsin, ncos)
	    || nr_upload_f32_buf(sincos, nsin + ncos, &dw->merge_sincos)) {
		free(sincos);
		set_err(err, err_cap, "merge_sincos upload failed");
		goto fail;
	}
	free(sincos);

	snprintf(n1, sizeof n1, "block%d.layer0.out_gain", dw->topo.head);
	snprintf(n2, sizeof n2, "block%d.layer0.out_conv_weight", dw->topo.head);
	const struct nr_st_tensor *og = require_tensor(st, n1, err, err_cap);
	const struct nr_st_tensor *oc = require_tensor(st, n2, err, err_cap);
	if (!og || !oc || og->ndim != 2 || oc->ndim != 2
	    || og->shape[0] != 16 || og->shape[1] != 4
	    || oc->shape[0] != 16 || oc->shape[1] != 4) {
		set_err(err, err_cap, "unexpected head weight shape");
		goto fail;
	}
	uint16_t head_mat[32 * 16];
	memset(head_mat, 0, sizeof head_mat);
	uint16_t g16[16 * 4], c16[16 * 4];
	if (nr_st_read_f16(og, g16, 64) || nr_st_read_f16(oc, c16, 64)) goto fail;
	for (int r = 0; r < 16; r++) {
		memcpy(head_mat + r * 16, g16 + r * 4, 4u * sizeof(uint16_t));
		memcpy(head_mat + (16 + r) * 16, c16 + r * 4, 4u * sizeof(uint16_t));
	}
	if (nr_upload_f16_buf(head_mat, 32u * 16u, &dw->head)) {
		set_err(err, err_cap, "head upload failed");
		goto fail;
	}
	return 0;

fail:
	nr_device_weights_free(dw);
	return -1;
}

static int upload_bias_tensor(const struct nr_safetensors *st, const char *name, int index, int heads,
			      struct nr_wbuf *out, char *err, size_t err_cap)
{
	const struct nr_st_tensor *t = require_tensor(st, name, err, err_cap);
	if (!t) return -1;
	(void)index;
	if (heads == 1 || heads == 16) {
		float *buf = (float *)malloc((size_t)t->nelem * sizeof(float));
		if (!buf) { set_err(err, err_cap, "out of memory"); return -1; }
		int r = nr_recover_attention_bias_f32(t, buf, (size_t)t->nelem);
		if (!r) r = nr_upload_f32_buf(buf, (size_t)t->nelem, out);
		free(buf);
		if (r) set_err(err, err_cap, "bias upload failed (%s)", name);
		return r;
	}
	if (nr_upload_st_f32(t, out)) {
		set_err(err, err_cap, "bias upload failed (%s)", name);
		return -1;
	}
	return 0;
}

static int build_split_block(struct nr_device_weights *dw, const struct nr_safetensors *st,
			     int index, struct nr_block_weights *b, char *err, size_t err_cap)
{
	char name[128];
	b->kind = NR_BLOCK_SPLIT;
	b->index = index;
	b->heads = 16;
	nr_topology_window_origin(&dw->topo, index, &b->origin_y, &b->origin_x);

	snprintf(name, sizeof name, "block%d.layer3.projection_weight", index);
	const struct nr_st_tensor *proj = require_tensor(st, name, err, err_cap);
	if (!proj || proj->ndim < 2) return -1;
	b->channels = (int)proj->shape[0];
	b->groups = b->channels / 64;

	int e4m3_wide = wide_e4m3_for(&dw->caps, b->channels, 0);

	snprintf(name, sizeof name, "block%d.layer0.first_projection_weight", index);
	if (upload_st_weight(st, name, &dw->caps, e4m3_wide, -1, &b->first, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer0.group_expand_weight", index);
	if (upload_st_weight(st, name, &dw->caps, 0, -1, &b->expand, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer0.group_project_weight", index);
	if (upload_st_weight(st, name, &dw->caps, 0, -1, &b->project, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer1.weight3", index);
	if (upload_st_weight(st, name, &dw->caps, e4m3_wide, -1, &b->weight3, err, err_cap)) goto fail;

	snprintf(name, sizeof name, "block%d.layer1.ffn_cos_skip", index);
	if (nr_upload_st_f32(require_tensor(st, name, err, err_cap), &b->ffn_cos)) goto fail;

	snprintf(name, sizeof name, "block%d.layer2.qkv_weight", index);
	if (upload_st_weight(st, name, &dw->caps, e4m3_wide, -1, &b->qkv, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer2.attn_scale", index);
	if (nr_upload_st_f32(require_tensor(st, name, err, err_cap), &b->scale)) goto fail;
	snprintf(name, sizeof name, "block%d.layer2.attn_bias", index);
	if (upload_bias_tensor(st, name, index, 16, &b->bias, err, err_cap)) goto fail;

	snprintf(name, sizeof name, "block%d.layer3.projection_weight", index);
	if (upload_st_weight(st, name, &dw->caps, e4m3_wide, -1, &b->out, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer3.attn_cos_skip", index);
	if (nr_upload_st_f32(require_tensor(st, name, err, err_cap), &b->attn_cos)) goto fail;
	return 0;

fail:
	block_weights_free(b);
	return -1;
}

static int build_global_block(struct nr_device_weights *dw, const struct nr_safetensors *st,
			      int index, struct nr_block_weights *b, char *err, size_t err_cap)
{
	char name[128];
	b->kind = NR_BLOCK_GLOBAL;
	b->index = index;
	b->heads = 32;

	snprintf(name, sizeof name, "block%d.layer4.projection_weight", index);
	const struct nr_st_tensor *proj = require_tensor(st, name, err, err_cap);
	if (!proj || proj->ndim < 2) return -1;
	b->channels = (int)proj->shape[0];

	snprintf(name, sizeof name, "block%d.layer0.weight", index);
	const struct nr_st_tensor *exp_t = require_tensor(st, name, err, err_cap);
	if (!exp_t || exp_t->ndim < 2) return -1;
	b->hidden_width = (int)exp_t->shape[1];

	if (upload_st_weight(st, name, &dw->caps, 1, -1, &b->expand, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer1.weight", index);
	if (upload_st_weight(st, name, &dw->caps, 1, -1, &b->ffn_proj, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer1.ffn_cos_skip", index);
	if (nr_upload_st_f32(require_tensor(st, name, err, err_cap), &b->ffn_cos)) goto fail;
	snprintf(name, sizeof name, "block%d.layer2.qkv_weight", index);
	if (upload_st_weight(st, name, &dw->caps, 1, -1, &b->qkv, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer2.attn_scale", index);
	if (nr_upload_st_f32(require_tensor(st, name, err, err_cap), &b->scale)) goto fail;
	snprintf(name, sizeof name, "block%d.layer4.projection_weight", index);
	if (upload_st_weight(st, name, &dw->caps, 1, -1, &b->out, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer4.attn_cos_skip", index);
	if (nr_upload_st_f32(require_tensor(st, name, err, err_cap), &b->attn_cos)) goto fail;
	return 0;

fail:
	block_weights_free(b);
	return -1;
}

static int build_window_block(struct nr_device_weights *dw, const struct nr_safetensors *st,
			      int index, int heads, struct nr_block_weights *b,
			      char *err, size_t err_cap)
{
	char name[128], name2[128];
	b->kind = NR_BLOCK_WINDOW;
	b->index = index;
	b->heads = heads;
	nr_topology_window_origin(&dw->topo, index, &b->origin_y, &b->origin_x);

	snprintf(name, sizeof name, "block%d.layer0.projection_weight", index);
	const struct nr_st_tensor *proj = require_tensor(st, name, err, err_cap);
	if (!proj || proj->ndim < 2) return -1;
	b->channels = (int)proj->shape[0];

	int gemm_only = b->channels > 32;
	int col32 = !gemm_only && dw->caps.fused_by_column && dw->caps.c32_by_column;
	int e4m3 = gemm_only && wide_e4m3_for(&dw->caps, b->channels, 0);
	int bc_override = gemm_only ? -1 : col32;

	snprintf(name, sizeof name, "block%d.layer0.qkv_weight", index);
	if (upload_st_weight(st, name, &dw->caps, e4m3, bc_override, &b->qkv, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer0.projection_weight", index);
	if (upload_st_weight(st, name, &dw->caps, e4m3, bc_override, &b->out, err, err_cap)) goto fail;

	snprintf(name, sizeof name, "block%d.layer0.attn_bias", index);
	if (upload_bias_tensor(st, name, index, heads, &b->bias, err, err_cap)) goto fail;
	snprintf(name, sizeof name, "block%d.layer0.attn_scale", index);
	if (nr_upload_st_f32(require_tensor(st, name, err, err_cap), &b->scale)) goto fail;
	snprintf(name, sizeof name, "block%d.layer0.attn_cos_skip", index);
	if (nr_upload_st_f32(require_tensor(st, name, err, err_cap), &b->attn_cos)) goto fail;
	snprintf(name, sizeof name, "block%d.layer0.ffn_cos_skip", index);
	if (nr_upload_st_f32(require_tensor(st, name, err, err_cap), &b->ffn_cos)) goto fail;

	snprintf(name, sizeof name, "block%d.layer0.ffn_expand_weight", index);
	const struct nr_st_tensor *exp_t = nr_st_find(st, name);
	if (exp_t) {
		b->branched = 1;
		snprintf(name2, sizeof name2, "block%d.layer0.ffn_branch_projection_weight", index);
		const struct nr_st_tensor *br_t = require_tensor(st, name2, err, err_cap);
		if (!br_t) goto fail;
		size_t G = (size_t)exp_t->shape[0];
		b->groups = (int)G;
		uint16_t *exp_buf = (uint16_t *)malloc((size_t)exp_t->nelem * sizeof(uint16_t));
		uint16_t *br_buf = (uint16_t *)malloc((size_t)br_t->nelem * sizeof(uint16_t));
		if (!exp_buf || !br_buf) {
			free(exp_buf); free(br_buf);
			set_err(err, err_cap, "out of memory");
			goto fail;
		}
		int ok = (nr_fused_branched_f16(exp_t, br_t, exp_buf, (size_t)exp_t->nelem,
						br_buf, (size_t)br_t->nelem) == 0);
		if (ok) {
			uint64_t exp_shape[3] = { G, G * 32u, 128u };
			uint64_t br_shape[3] = { G, 128u, 32u };
			int br_col = dw->caps.fuse_branched_ffn ? (dw->caps.fused_by_column ? 1 : 0) : bc_override;
			ok = (nr_upload_weight_f16(exp_buf, 3, exp_shape, &dw->caps, 0, br_col, &b->expand) == 0 &&
			      nr_upload_weight_f16(br_buf, 3, br_shape, &dw->caps, 0, br_col, &b->branch) == 0);
		}
		free(exp_buf);
		free(br_buf);
		if (!ok) {
			set_err(err, err_cap, "branched FFN upload failed for block%d", index);
			goto fail;
		}
		snprintf(name, sizeof name, "block%d.layer0.ffn_output_projection_weight", index);
		if (upload_st_weight(st, name, &dw->caps, e4m3, bc_override, &b->ffn_out, err, err_cap)) goto fail;
	} else {
		b->branched = 0;
		b->groups = 0;
		snprintf(name, sizeof name, "block%d.layer0.weight1", index);
		if (upload_st_weight(st, name, &dw->caps, e4m3, bc_override, &b->expand, err, err_cap)) goto fail;
		snprintf(name, sizeof name, "block%d.layer0.weight2", index);
		if (upload_st_weight(st, name, &dw->caps, e4m3, bc_override, &b->branch, err, err_cap)) goto fail;
	}
	return 0;

fail:
	block_weights_free(b);
	return -1;
}

const struct nr_block_weights *nr_device_weights_block(struct nr_device_weights *dw,
						       const struct nr_safetensors *st,
						       int index, int heads, int family,
						       char *err, size_t err_cap)
{
	if (!dw || !st || index < 0 || index >= NR_MAX_BLOCKS) {
		set_err(err, err_cap, "invalid block index %d", index);
		return NULL;
	}
	struct nr_block_weights *b = &dw->blocks[index];
	if (b->kind != NR_BLOCK_NONE) {
		if (b->kind != family) {
			set_err(err, err_cap, "block %d family mismatch", index);
			return NULL;
		}
		return b;
	}
	int r = -1;
	if (family == NR_BLOCK_SPLIT) r = build_split_block(dw, st, index, b, err, err_cap);
	else if (family == NR_BLOCK_GLOBAL) r = build_global_block(dw, st, index, b, err, err_cap);
	else if (family == NR_BLOCK_WINDOW) r = build_window_block(dw, st, index, heads, b, err, err_cap);
	else set_err(err, err_cap, "unknown block family %d", family);
	return r == 0 ? b : NULL;
}

const struct nr_edge_weights *nr_device_weights_edge(struct nr_device_weights *dw,
						     const struct nr_safetensors *st,
						     int index, int is_up,
						     char *err, size_t err_cap)
{
	if (!dw || !st || index < 0 || index >= NR_MAX_BLOCKS) {
		set_err(err, err_cap, "invalid edge index %d", index);
		return NULL;
	}
	struct nr_edge_weights *e = is_up ? &dw->up_edges[index] : &dw->down_edges[index];
	if (e->ready) return e;
	char n1[128], n2[128];
	snprintf(n1, sizeof n1, "block%d.layer0.weight0", index);
	snprintf(n2, sizeof n2, "block%d.layer0.sin", index);
	if (init_edge(e, st, &dw->caps, index, is_up, n1, is_up ? n2 : NULL, err, err_cap))
		return NULL;
	return e;
}

void nr_device_weights_free(struct nr_device_weights *dw)
{
	if (!dw) return;
	wbuf_free(&dw->adapter);
	edge_weights_free(&dw->bottleneck);
	edge_weights_free(&dw->decoder_input);
	wbuf_free(&dw->merge_sin);
	wbuf_free(&dw->merge_cos);
	wbuf_free(&dw->merge_sincos);
	wbuf_free(&dw->head);
	for (int i = 0; i < NR_MAX_BLOCKS; i++) {
		block_weights_free(&dw->blocks[i]);
		edge_weights_free(&dw->down_edges[i]);
		edge_weights_free(&dw->up_edges[i]);
	}
}
