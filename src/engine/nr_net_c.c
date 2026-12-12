/*
 * nr_net_c.c — resident Vulkan runtime initialization, device probes, geometry,
 * scratch aliasing arena, and ResidentFrame whole-network command graph capture.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "nr_net_c.h"
#include "xmx.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

static void set_err(char *err, size_t cap, const char *fmt, ...)
{
	if (!err || !cap) return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, cap, fmt, ap);
	va_end(ap);
}

static int env_flag(const char *name, int fallback)
{
	const char *v = getenv(name);
	if (!v || !*v) return fallback;
	return strcmp(v, "0") != 0;
}

static int file_exists(const char *path)
{
	if (!path || !*path) return 0;
#ifdef _WIN32
	DWORD attr = GetFileAttributesA(path);
	return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
#else
	return access(path, R_OK) == 0;
#endif
}

int nr_rt_spv_path(const struct nr_rt *rt, const char *env_name, const char *filename,
		   char *out, size_t cap)
{
	if (!rt || !filename || !out || !cap) return -1;
	if (env_name && *env_name) {
		const char *ov = getenv(env_name);
		if (ov && *ov) {
			int n = snprintf(out, cap, "%s", ov);
			return (n > 0 && (size_t)n < cap) ? 0 : -1;
		}
	}
	size_t wlen = strlen(rt->work_dir);
	const char *sep = (wlen > 0 && (rt->work_dir[wlen - 1] == '/' || rt->work_dir[wlen - 1] == '\\'))
			  ? "" : "/";
	int n = snprintf(out, cap, "%s%s%s", rt->work_dir, sep, filename);
	return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int spv_from_dir(const char *dir, const char *env_name, const char *filename,
			char *out, size_t cap)
{
	if (env_name && *env_name) {
		const char *ov = getenv(env_name);
		if (ov && *ov) {
			int n = snprintf(out, cap, "%s", ov);
			return (n > 0 && (size_t)n < cap) ? 0 : -1;
		}
	}
	size_t wlen = strlen(dir);
	const char *sep = (wlen > 0 && (dir[wlen - 1] == '/' || dir[wlen - 1] == '\\')) ? "" : "/";
	int n = snprintf(out, cap, "%s%s%s", dir, sep, filename);
	return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

/* ---- Geometry & window extents ---- */

static int field_alignment(int extent)
{
	int reductions = 0;
	int size = extent;
	for (int level = 0; level < 6; level++) {
		int half = ((size + 1) / 2 + 3) / 4 * 4;
		reductions += (half < size) ? 1 : 0;
		reductions += (level == 0 && half % 8 != 0) ? 1 : 0;
		size = half;
	}
	return 1 << reductions;
}

void nr_network_geometry(int width, int height, int minimum, int *out_w, int *out_h)
{
	int floor_dim = minimum > 128 ? minimum : 128;
	int aw = field_alignment(width);
	int ah = field_alignment(height);
	int fw = ((width + aw - 1) / aw) * aw;
	int fh = ((height + ah - 1) / ah) * ah;
	if (fw < floor_dim) fw = floor_dim;
	if (fh < floor_dim) fh = floor_dim;
	if (fw % (4 * aw) == 0 && fh % (4 * ah) == 0) fw += aw;
	if (out_w) *out_w = ((fw + 63) / 64) * 64;
	if (out_h) *out_h = ((fh + 63) / 64) * 64;
}

void nr_window_extent(int height, int width, int origin_y, int origin_x,
		      int *out_ph, int *out_pw, int *out_across, uint32_t *out_pad)
{
	int top = -origin_y;
	int left = -origin_x;
	int ph = ((height + top + 7) / 8) * 8;
	int pw = ((width + left + 7) / 8) * 8;
	if (out_ph) *out_ph = ph;
	if (out_pw) *out_pw = pw;
	if (out_across) *out_across = pw / 8;
	if (out_pad) *out_pad = ((uint32_t)top << 16) | ((uint32_t)left & 0xFFFFu);
}

/* ---- Hardware verification GEMM probes ---- */

/* Verify hardware E4M3-byte decode against identical FP16 B matrix (xmxres._e4m3_decodes). */
static int check_e4m3_decodes(void)
{
	if (!xmx_e4m3_weights()) return 0;

	/* Gather all 254 representable E4M3 FP16 bit patterns from nr_e4m3_build_lookup. */
	int16_t tbl[65536];
	uint16_t valid[256];
	int nvalid = 0;
	nr_e4m3_build_lookup(tbl);
	for (int i = 0; i < 65536 && nvalid < 256; i++)
		if (tbl[i] >= 0) valid[nvalid++] = (uint16_t)i;
	if (nvalid < 254) return 0;

	enum { M = 64, N = 32, K = 64 };
	uint16_t a_h[M * K];
	uint16_t b_h[K * N];
	uint8_t b_e4[K * N];
	float out_ref[M * N];
	float out_e4[M * N];

	memset(a_h, 0, sizeof a_h);
	for (int i = 0; i < M; i++) a_h[i * K + i] = 0x3C00u; /* identity A */
	for (int i = 0; i < K * N; i++) b_h[i] = valid[i % nvalid];
	if (nr_e4m3_encode_f16(b_h, K * N, N, b_e4) != 0) return 0;

	int ba = xmx_buf_create_kind((uint64_t)(M * K) * 2u, XMX_BUF_HOST_WRITE);
	int bf = xmx_buf_create_kind((uint64_t)(K * N) * 2u, XMX_BUF_HOST_WRITE);
	int be = xmx_buf_create_kind((uint64_t)(K * N), XMX_BUF_HOST_WRITE);
	int cf = xmx_buf_create_kind((uint64_t)(M * N) * 4u, XMX_BUF_HOST_READ);
	int ce = xmx_buf_create_kind((uint64_t)(M * N) * 4u, XMX_BUF_HOST_READ);
	int ok = 0;

	if (ba >= 0 && bf >= 0 && be >= 0 && cf >= 0 && ce >= 0) {
		if (xmx_buf_upload(ba, a_h, 0, sizeof a_h) == 0 &&
		    xmx_buf_upload(bf, b_h, 0, sizeof b_h) == 0 &&
		    xmx_buf_upload(be, b_e4, 0, sizeof b_e4) == 0 &&
		    xmx_buf_mark_e4m3(be) == 0 &&
		    xmx_begin() == 0 &&
		    xmx_rec_gemm(ba, bf, cf, M, N, K, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) == 0 &&
		    xmx_rec_gemm(ba, be, ce, M, N, K, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) == 0 &&
		    xmx_submit() >= 0 &&
		    xmx_buf_download(cf, out_ref, 0, sizeof out_ref) == 0 &&
		    xmx_buf_download(ce, out_e4, 0, sizeof out_e4) == 0) {
			ok = (memcmp(out_ref, out_e4, sizeof out_ref) == 0);
		}
	}
	if (ce >= 0) xmx_buf_destroy(ce);
	if (cf >= 0) xmx_buf_destroy(cf);
	if (be >= 0) xmx_buf_destroy(be);
	if (bf >= 0) xmx_buf_destroy(bf);
	if (ba >= 0) xmx_buf_destroy(ba);
	return ok;
}

/* Verify by-column transposed B read matches row-major B bit-for-bit (xmxres._by_column_reads). */
static int check_by_column_reads(void)
{
	if (!xmx_weights_by_column()) return 0;

	enum { M = 64, N = 64, K = 64 };
	uint16_t a_h[M * K];
	uint16_t b_row[K * N];
	uint16_t b_col[N * K];
	float out_row[M * N];
	float out_col[M * N];

	uint32_t rng = 0x2468ACE1u;
	for (int i = 0; i < M * K; i++) {
		rng = rng * 1664525u + 1013904223u;
		float v = (float)(int32_t)((rng >> 16) & 0xFFu) * 0.01f - 1.25f;
		a_h[i] = nr_float_to_half(v);
	}
	for (int r = 0; r < K; r++) {
		for (int c = 0; c < N; c++) {
			rng = rng * 1664525u + 1013904223u;
			float v = (float)(int32_t)((rng >> 16) & 0xFFu) * 0.01f - 1.25f;
			uint16_t h = nr_float_to_half(v);
			b_row[r * N + c] = h;
			b_col[c * K + r] = h;
		}
	}

	int ba = xmx_buf_create_kind((uint64_t)(M * K) * 2u, XMX_BUF_HOST_WRITE);
	int br = xmx_buf_create_kind((uint64_t)(K * N) * 2u, XMX_BUF_HOST_WRITE);
	int bc = xmx_buf_create_kind((uint64_t)(N * K) * 2u, XMX_BUF_HOST_WRITE);
	int cr = xmx_buf_create_kind((uint64_t)(M * N) * 4u, XMX_BUF_HOST_READ);
	int cc = xmx_buf_create_kind((uint64_t)(M * N) * 4u, XMX_BUF_HOST_READ);
	int ok = 0;

	if (ba >= 0 && br >= 0 && bc >= 0 && cr >= 0 && cc >= 0) {
		if (xmx_buf_upload(ba, a_h, 0, sizeof a_h) == 0 &&
		    xmx_buf_upload(br, b_row, 0, sizeof b_row) == 0 &&
		    xmx_buf_upload(bc, b_col, 0, sizeof b_col) == 0 &&
		    xmx_buf_mark_by_column(bc) == 0 &&
		    xmx_begin() == 0 &&
		    xmx_rec_gemm(ba, br, cr, M, N, K, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) == 0 &&
		    xmx_rec_gemm(ba, bc, cc, M, N, K, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) == 0 &&
		    xmx_submit() >= 0 &&
		    xmx_buf_download(cr, out_row, 0, sizeof out_row) == 0 &&
		    xmx_buf_download(cc, out_col, 0, sizeof out_col) == 0) {
			ok = (memcmp(out_row, out_col, sizeof out_row) == 0);
		}
	}
	if (cc >= 0) xmx_buf_destroy(cc);
	if (cr >= 0) xmx_buf_destroy(cr);
	if (bc >= 0) xmx_buf_destroy(bc);
	if (br >= 0) xmx_buf_destroy(br);
	if (ba >= 0) xmx_buf_destroy(ba);
	return ok;
}

/* ---- Runtime init & capability checks ---- */

int nr_rt_init(struct nr_rt *rt, const char *work_dir, char *err, size_t err_cap)
{
	if (!rt || !work_dir || !*work_dir) {
		set_err(err, err_cap, "invalid runtime args");
		return -1;
	}
	memset(rt, 0, sizeof *rt);
	if (snprintf(rt->work_dir, sizeof rt->work_dir, "%s", work_dir) >= (int)sizeof rt->work_dir) {
		set_err(err, err_cap, "work_dir path too long");
		return -1;
	}

	char spv[640], gemm[640], unary[640], row[640], hist[640], tiled[640], staged[640];
	if (nr_rt_spv_path(rt, "XMX_SPV", "gemm_coopmat.spv", spv, sizeof spv) ||
	    nr_rt_spv_path(rt, "XMX_GEMM_SPV", "gemm_resident.spv", gemm, sizeof gemm) ||
	    nr_rt_spv_path(rt, "XMX_UNARY_SPV", "resident.spv", unary, sizeof unary) ||
	    nr_rt_spv_path(rt, "XMX_ROW_SPV", "attention.spv", row, sizeof row) ||
	    nr_rt_spv_path(rt, "XMX_HISTORY_SPV", "history.spv", hist, sizeof hist) ||
	    nr_rt_spv_path(rt, "XMX_TILED_SPV", "gemm_tiled.spv", tiled, sizeof tiled) ||
	    nr_rt_spv_path(rt, "XMX_STAGED_SPV", "gemm_staged.spv", staged, sizeof staged)) {
		set_err(err, err_cap, "shader path buffer overflow");
		return -1;
	}

	if (xmx_init(spv) != 0) {
		set_err(err, err_cap, "xmx_init: %s", xmx_error());
		return -1;
	}
	if (xmx_res_init(gemm, unary, row, hist, tiled, staged) != 0) {
		set_err(err, err_cap, "xmx_res_init: %s", xmx_error());
		return -1;
	}

	char s32[640], deep[640], wide[640], rows[640];
	if (nr_rt_spv_path(rt, "XMX_STAGED32_SPV", "gemm_staged32.spv", s32, sizeof s32) == 0 &&
	    nr_rt_spv_path(rt, "XMX_STAGED_DEEP_SPV", "gemm_staged32_deep.spv", deep, sizeof deep) == 0 &&
	    file_exists(s32) && file_exists(deep)) {
		if (xmx_staged32_init(s32, deep) != 0) {
			set_err(err, err_cap, "xmx_staged32_init: %s", xmx_error());
			return -1;
		}
	}
	if (nr_rt_spv_path(rt, "XMX_STAGED_WIDE_SPV", "gemm_staged_wide.spv", wide, sizeof wide) == 0 &&
	    file_exists(wide)) {
		if (xmx_staged_wide_init(wide) != 0) {
			set_err(err, err_cap, "xmx_staged_wide_init: %s", xmx_error());
			return -1;
		}
	}
	if (nr_rt_spv_path(rt, "XMX_ROWS_SPV", "attention_rows.spv", rows, sizeof rows) == 0 &&
	    file_exists(rows)) {
		if (xmx_rows_init(rows) != 0) {
			set_err(err, err_cap, "xmx_rows_init: %s", xmx_error());
			return -1;
		}
	}

	rt->fused_by_column = xmx_fused_by_column();
	rt->staged_window_packed = xmx_staged_window_packed();
	rt->e4m3_weights = check_e4m3_decodes();
	rt->weights_by_column = check_by_column_reads();

	rt->fuse_qk = env_flag("NR_FUSE_QK", 1);
	rt->batch_ffn = env_flag("NR_BATCH_FFN", 1);
	rt->input_fp16 = env_flag("NR_INPUT_FP16", 1);
	rt->compact_head = env_flag("NR_COMPACT_HEAD", 1);
	rt->fuse_residual = env_flag("NR_FUSE_RESIDUAL", 1);
	rt->fuse_window_residual = env_flag("NR_FUSE_WINDOW_RESIDUAL", 1);
	rt->fuse_window_attention = env_flag("NR_FUSE_WINDOW_ATTENTION", 1);
	rt->fuse_attention_merge = env_flag("NR_FUSE_ATTENTION_MERGE", 1);
	rt->window_merged = env_flag("NR_WINDOW_MERGED", 1);
	rt->qkv_epilogue = env_flag("NR_QKV_EPILOGUE", 1);
	rt->fuse_glue = env_flag("NR_FUSE_GLUE", 1);
	rt->fuse_ffn = env_flag("NR_FUSE_FFN", 1);
	rt->fuse_partition = env_flag("NR_FUSE_PARTITION", 1);
	rt->fuse_transition = env_flag("NR_FUSE_TRANSITION", 1);
	rt->fuse_merge_ffn = env_flag("NR_FUSE_MERGE_FFN", 1);
	rt->fuse_stem_ffn = env_flag("NR_FUSE_STEM_FFN", 1);
	rt->fuse_pool = env_flag("NR_FUSE_POOL", 1);
	rt->fuse_window_block = env_flag("NR_FUSE_WINDOW_BLOCK", 1);
	rt->fuse_head = env_flag("NR_FUSE_HEAD", 1);
	rt->fuse_global_attention = env_flag("NR_FUSE_GLOBAL_ATTENTION", 1);
	rt->use_scratch_arena = env_flag("NR_SCRATCH_ARENA", 1);

	const char *fm = getenv("NR_FRAME_MODE");
	if (!fm || !*fm || strcmp(fm, "replay") == 0) rt->frame_mode = NR_FRAME_REPLAY;
	else if (strcmp(fm, "single") == 0) rt->frame_mode = NR_FRAME_SINGLE;
	else if (strcmp(fm, "block") == 0) rt->frame_mode = NR_FRAME_BLOCK;
	else {
		set_err(err, err_cap, "NR_FRAME_MODE must be block, single or replay");
		return -1;
	}

	const char *bf = getenv("NR_FUSE_BRANCHED_FFN");
	if (bf && *bf) {
		rt->fuse_branched_ffn = strcmp(bf, "0") != 0;
	} else {
		if (nr_rt_ensure_ffn(rt, err, err_cap) != 0) return -1;
		rt->fuse_branched_ffn = (xmx_ffn_in_regs() > 0 && xmx_ffn_direct_epi()) ? 1 : 0;
	}

	const char *ww = getenv("NR_FUSE_WIDE_WINDOW_BLOCK");
	if (!ww || !*ww || strcmp(ww, "1") == 0) rt->wide_window_mask = 3;
	else if (strcmp(ww, "0") == 0) rt->wide_window_mask = 0;
	else if (strcmp(ww, "64") == 0) rt->wide_window_mask = 1;
	else if (strcmp(ww, "128") == 0) rt->wide_window_mask = 2;
	else {
		set_err(err, err_cap, "NR_FUSE_WIDE_WINDOW_BLOCK must be 0, 1, 64 or 128");
		return -1;
	}

	/* Probe window_block_wide availability up front if enabled; gracefully turn off if layout probe fails. */
	if (rt->wide_window_mask && nr_rt_ensure_window_block_wide(rt, err, err_cap) == 0) {
		if (!xmx_window_block_wide_ok()) rt->wide_window_mask = 0;
	} else if (rt->wide_window_mask) {
		rt->wide_window_mask = 0;
	}
	return 0;
}

int nr_rt_ensure_ffn(struct nr_rt *rt, char *err, size_t err_cap)
{
	if (rt->ffn_ready) return 0;
	char p[640];
	if (nr_rt_spv_path(rt, "XMX_FFN_SPV", "ffn_fused.spv", p, sizeof p)) return -1;
	if (xmx_ffn_init(p) != 0) {
		set_err(err, err_cap, "xmx_ffn_init: %s", xmx_error());
		return -1;
	}
	rt->ffn_ready = 1;
	return 0;
}

int nr_rt_ensure_window(struct nr_rt *rt, char *err, size_t err_cap)
{
	if (rt->window_ready) return 0;
	char p[640];
	if (nr_rt_spv_path(rt, "XMX_WINDOW_SPV", "window_attention.spv", p, sizeof p)) return -1;
	if (xmx_window_init(p, (unsigned)(rt->window_merged ? 1 : 0)) != 0) {
		set_err(err, err_cap, "xmx_window_init: %s", xmx_error());
		return -1;
	}
	rt->window_ready = 1;
	return 0;
}

int nr_rt_ensure_window_block(struct nr_rt *rt, char *err, size_t err_cap)
{
	if (rt->window_block_ready) return 0;
	char p[640];
	if (nr_rt_spv_path(rt, "XMX_WINDOW_BLOCK_SPV", "window_block.spv", p, sizeof p)) return -1;
	if (xmx_window_block_init(p) != 0) {
		set_err(err, err_cap, "xmx_window_block_init: %s", xmx_error());
		return -1;
	}
	rt->window_block_ready = 1;
	return 0;
}

int nr_rt_ensure_window_block_wide(struct nr_rt *rt, char *err, size_t err_cap)
{
	if (rt->window_block_wide_ready) return 0;
	char p64[640], p128[640];
	if (nr_rt_spv_path(rt, "XMX_WINDOW_BLOCK64_SPV", "window_block64.spv", p64, sizeof p64) ||
	    nr_rt_spv_path(rt, "XMX_WINDOW_BLOCK128_SPV", "window_block128.spv", p128, sizeof p128))
		return -1;
	if (!file_exists(p64) || !file_exists(p128)) return -1;
	if (xmx_window_block_wide_init(p64, p128) != 0) {
		set_err(err, err_cap, "xmx_window_block_wide_init: %s", xmx_error());
		return -1;
	}
	rt->window_block_wide_ready = 1;
	return 0;
}

int nr_rt_ensure_global_attention(struct nr_rt *rt, char *err, size_t err_cap)
{
	if (rt->global_attn_ready) return 0;
	char p[640];
	if (nr_rt_spv_path(rt, "XMX_GLOBAL_ATTENTION_SPV", "global_attention.spv", p, sizeof p)) return -1;
	if (xmx_global_attention_init(p) != 0) {
		set_err(err, err_cap, "xmx_global_attention_init: %s", xmx_error());
		return -1;
	}
	rt->global_attn_ready = 1;
	return 0;
}

uint64_t nr_rt_graph_key_with(const struct nr_rt *rt, uint64_t specialization)
{
	uint64_t k = 0;
	k |= (uint64_t)(rt->batch_ffn ? 1 : 0) << 0;
	k |= (uint64_t)(rt->fuse_qk ? 1 : 0) << 1;
	k |= (uint64_t)(rt->fuse_residual ? 1 : 0) << 2;
	k |= (uint64_t)(rt->fuse_window_residual ? 1 : 0) << 3;
	k |= (uint64_t)(rt->fuse_window_attention ? 1 : 0) << 4;
	k |= (uint64_t)(rt->fuse_attention_merge ? 1 : 0) << 5;
	k |= (uint64_t)(rt->window_merged ? 1 : 0) << 6;
	k |= (uint64_t)(rt->qkv_epilogue ? 1 : 0) << 7;
	k |= (uint64_t)(rt->fuse_glue ? 1 : 0) << 8;
	k |= (uint64_t)(rt->fuse_ffn ? 1 : 0) << 9;
	k |= (uint64_t)(rt->fuse_branched_ffn ? 1 : 0) << 10;
	k |= (uint64_t)(rt->fuse_partition ? 1 : 0) << 11;
	k |= (uint64_t)(rt->fuse_transition ? 1 : 0) << 12;
	k |= (uint64_t)(rt->fuse_merge_ffn ? 1 : 0) << 13;
	k |= (uint64_t)(rt->fuse_stem_ffn ? 1 : 0) << 14;
	k |= (uint64_t)(rt->fuse_pool ? 1 : 0) << 15;
	k |= (uint64_t)(rt->fuse_window_block ? 1 : 0) << 16;
	k |= (uint64_t)(rt->fuse_head ? 1 : 0) << 17;
	k |= (uint64_t)(rt->fuse_global_attention ? 1 : 0) << 18;
	k |= (uint64_t)(rt->input_fp16 ? 1 : 0) << 19;
	k |= (uint64_t)(rt->compact_head ? 1 : 0) << 20;
	k |= (uint64_t)(rt->wide_window_mask & 3) << 21;
	k |= specialization << 24;
	return k;
}

uint64_t nr_rt_graph_key(const struct nr_rt *rt)
{
	return nr_rt_graph_key_with(rt, (uint64_t)xmx_specialization());
}

uint64_t nr_rt_scratch_key_with(const struct nr_rt *rt, uint64_t specialization)
{
	return nr_rt_graph_key_with(rt, specialization) & ~0x7ull;
}

uint64_t nr_rt_scratch_key(const struct nr_rt *rt)
{
	return nr_rt_scratch_key_with(rt, (uint64_t)xmx_specialization());
}

/* ---- Child-process device probe (half_probe + matrix shape probe) ---- */

static void set_env_var(const char *k, const char *v)
{
#ifdef _WIN32
	SetEnvironmentVariableA(k, v);
#else
	setenv(k, v, 1);
#endif
}

/* The probes print what the Python daemon's print (`half_rounding_probe`, `matrix_shape_probe`,
 * `device_probe_child`), word for word, so a log reads the same from either daemon; what each
 * fails on is Python's too. */
static int run_half_probe(const char *work_dir, int *did_init)
{
	char hp[640] = "half_probe.spv";
	if (spv_from_dir(work_dir, NULL, "half_probe.spv", hp, sizeof hp) || !file_exists(hp)) {
		printf("half rounding: NOT CHECKED (no %s)\n", hp);
		fflush(stdout);
		return 0;
	}

	set_env_var("XMX_UNARY_SPV", hp);

	char spv[640], gemm[640], row[640], hist[640], tiled[640], staged[640];
	if (spv_from_dir(work_dir, "XMX_SPV", "gemm_coopmat.spv", spv, sizeof spv) ||
	    spv_from_dir(work_dir, "XMX_GEMM_SPV", "gemm_resident.spv", gemm, sizeof gemm) ||
	    spv_from_dir(work_dir, "XMX_ROW_SPV", "attention.spv", row, sizeof row) ||
	    spv_from_dir(work_dir, "XMX_HISTORY_SPV", "history.spv", hist, sizeof hist) ||
	    spv_from_dir(work_dir, "XMX_TILED_SPV", "gemm_tiled.spv", tiled, sizeof tiled) ||
	    spv_from_dir(work_dir, "XMX_STAGED_SPV", "gemm_staged.spv", staged, sizeof staged))
		return -1;

	if (xmx_init(spv) != 0) {
		fprintf(stderr, "device probe xmx_init: %s\n", xmx_error());
		return -1;
	}
	if (xmx_res_init(gemm, hp, row, hist, tiled, staged) != 0) {
		fprintf(stderr, "device probe xmx_res_init: %s\n", xmx_error());
		return -1;
	}
	*did_init = 1;

	/* Cover ordinary values, FP16 subnormals, far-below subnormals, overflow & exact boundaries. */
	enum { COUNT = 16384 };
	float *in = (float *)calloc(COUNT, sizeof(float));
	float *out[3];
	for (int s = 0; s < 3; s++) out[s] = (float *)malloc(COUNT * sizeof(float));
	if (!in || !out[0] || !out[1] || !out[2]) {
		free(in);
		for (int s = 0; s < 3; s++) free(out[s]);
		return -1;
	}
	uint32_t rng = 0x55551111u;
	for (int i = 0; i < COUNT - 16; i++) {
		rng = rng * 1664525u + 1013904223u;
		float u = (float)((rng >> 8) & 0xFFFFFFu) / 16777216.0f * 2.0f - 1.0f;
		if (i < 8192) in[i] = u * 8.0f;
		else if (i < 12288) in[i] = u * 1e-5f;
		else if (i < 14336) in[i] = u * 1e-7f;
		else in[i] = u * 1e5f;
	}
	const float specials[10] = {
		0.0f, -0.0f, 65504.0f, 65520.0f, 65519.0f,
		-65519.0f, 6.09e-5f, 5.96e-8f, 2.98e-8f, 65519.99f
	};
	memcpy(in + (COUNT - 16), specials, sizeof specials);

	/* half_probe.comp writes its three spellings to the second, third and fourth buffers. */
	static const char *const names[3] = { "bit-twiddled", "packHalf2x16", "float16_t" };
	int b_in = xmx_buf_create_kind((uint64_t)COUNT * 4u, XMX_BUF_HOST_WRITE);
	int b_out[3];
	for (int s = 0; s < 3; s++) b_out[s] = xmx_buf_create_kind((uint64_t)COUNT * 4u, XMX_BUF_HOST_READ);
	int rc = -1;

	if (b_in >= 0 && b_out[0] >= 0 && b_out[1] >= 0 && b_out[2] >= 0 &&
	    xmx_buf_upload(b_in, in, 0, (uint64_t)COUNT * 4u) == 0 &&
	    xmx_begin() == 0 &&
	    xmx_rec_unary(0u, b_in, b_out[0], b_out[1], b_out[2], COUNT, 1, 1.0f, 0, 0, 0, 0, 0) == 0 &&
	    xmx_submit() >= 0 &&
	    xmx_buf_download(b_out[0], out[0], 0, (uint64_t)COUNT * 4u) == 0 &&
	    xmx_buf_download(b_out[1], out[1], 0, (uint64_t)COUNT * 4u) == 0 &&
	    xmx_buf_download(b_out[2], out[2], 0, (uint64_t)COUNT * 4u) == 0) {
		int bad[3] = { 0, 0, 0 };
		for (int i = 0; i < COUNT; i++) {
			float want = nr_half_to_float(nr_float_to_half(in[i]));
			uint32_t wb;
			memcpy(&wb, &want, 4);
			for (int s = 0; s < 3; s++) {
				uint32_t gb;
				memcpy(&gb, &out[s][i], 4);
				if (wb != gb && !(isnan(want) && isnan(out[s][i]))) bad[s]++;
			}
		}
		printf("half rounding: %s %d/%d, %s %d/%d, %s %d/%d\n", names[0], bad[0], COUNT,
		       names[1], bad[1], COUNT, names[2], bad[2], COUNT);
		/* What publish.glsl's half_round runs on this driver, which libxmx chose (xmx_init). */
		int used = xmx_half_by_cast() ? 2 : 1;
		if (bad[used] > 0) {
			printf("FAIL: %s disagrees with float16 on %d of %d values; every rounding point in "
			       "publish.glsl would move, per frame, silently.\n", names[used], bad[used], COUNT);
		} else {
			if (bad[1] > 0 && used != 1)
				printf("  note: packHalf2x16's round trip is folded on this driver (%d/%d values); "
				       "half_round uses %s here\n", bad[1], COUNT, names[used]);
			rc = 0;
		}
		fflush(stdout);
	}
	for (int s = 0; s < 3; s++) {
		if (b_out[s] >= 0) xmx_buf_destroy(b_out[s]);
		free(out[s]);
	}
	if (b_in >= 0) xmx_buf_destroy(b_in);
	free(in);
	return rc;
}

/* NR's matrix shape as the graph's plain GEMMs run it: small integers, whose products and sums
 * float32 holds exactly, so any difference from the exact product is the device's (issue #48).
 * A device that does not offer the shape is tried all the same, as Arc A-series cards are. */
static int run_shape_probe(const char *work_dir, int need_init)
{
	if (need_init) {
		char spv[640], gemm[640], unary[640], row[640], hist[640], tiled[640], staged[640];
		if (spv_from_dir(work_dir, "XMX_SPV", "gemm_coopmat.spv", spv, sizeof spv) ||
		    spv_from_dir(work_dir, "XMX_GEMM_SPV", "gemm_resident.spv", gemm, sizeof gemm) ||
		    spv_from_dir(work_dir, "XMX_UNARY_SPV", "resident.spv", unary, sizeof unary) ||
		    spv_from_dir(work_dir, "XMX_ROW_SPV", "attention.spv", row, sizeof row) ||
		    spv_from_dir(work_dir, "XMX_HISTORY_SPV", "history.spv", hist, sizeof hist) ||
		    spv_from_dir(work_dir, "XMX_TILED_SPV", "gemm_tiled.spv", tiled, sizeof tiled) ||
		    spv_from_dir(work_dir, "XMX_STAGED_SPV", "gemm_staged.spv", staged, sizeof staged))
			return -1;
		if (xmx_init(spv) != 0 || xmx_res_init(gemm, unary, row, hist, tiled, staged) != 0) {
			fprintf(stderr, "shape probe init: %s\n", xmx_error());
			return -1;
		}
	}
	const char *offer = xmx_shape_unoffered()
		? " (the device does not offer this shape; it is tried, as on Arc A-series)" : "";
	enum { M = 128, N = 64, K = 256 };
	uint16_t *a_h = (uint16_t *)malloc(sizeof(uint16_t) * M * K);
	uint16_t *b_h = (uint16_t *)malloc(sizeof(uint16_t) * K * N);
	float *got = (float *)malloc(sizeof(float) * M * N);
	int *a_i = (int *)malloc(sizeof(int) * M * K);
	int *b_i = (int *)malloc(sizeof(int) * K * N);
	if (!a_h || !b_h || !got || !a_i || !b_i) {
		free(a_h); free(b_h); free(got); free(a_i); free(b_i);
		return -1;
	}
	uint32_t rng = 0x33333333u;
	for (int i = 0; i < M * K; i++) {
		rng = rng * 1664525u + 1013904223u;
		a_i[i] = (int)((rng >> 16) % 9u) - 4;           /* -4..4, as numpy's integers(-4, 5) */
		a_h[i] = nr_float_to_half((float)a_i[i]);
	}
	for (int i = 0; i < K * N; i++) {
		rng = rng * 1664525u + 1013904223u;
		b_i[i] = (int)((rng >> 16) % 9u) - 4;
		b_h[i] = nr_float_to_half((float)b_i[i]);
	}
	int ba = xmx_buf_create_kind((uint64_t)(M * K) * 2u, XMX_BUF_HOST_WRITE);
	int bb = xmx_buf_create_kind((uint64_t)(K * N) * 2u, XMX_BUF_HOST_WRITE);
	int bc = xmx_buf_create_kind((uint64_t)(M * N) * 4u, XMX_BUF_HOST_READ);
	int rc = -1;
	if (ba >= 0 && bb >= 0 && bc >= 0 &&
	    xmx_buf_upload(ba, a_h, 0, sizeof(uint16_t) * M * K) == 0 &&
	    xmx_buf_upload(bb, b_h, 0, sizeof(uint16_t) * K * N) == 0 &&
	    xmx_begin() == 0 &&
	    xmx_rec_gemm(ba, bb, bc, M, N, K, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) == 0 &&
	    xmx_submit() >= 0 &&
	    xmx_buf_download(bc, got, 0, sizeof(float) * M * N) == 0) {
		int wrong = 0;
		for (int m = 0; m < M; m++)
			for (int n = 0; n < N; n++) {
				int sum = 0;
				for (int k = 0; k < K; k++) sum += a_i[m * K + k] * b_i[k * N + n];
				if (got[m * N + n] != (float)sum) wrong++;
			}
		if (wrong) {
			printf("FAIL: this GPU computes NR's matrix shape (float16 8x16x16 into float32, 32 lanes) "
			       "wrong on %d of %d values of an exact product%s. The network would draw a wrong "
			       "picture, so NR does not start here (issue #48). NR_SKIP_SHAPE_CHECK=1 runs it "
			       "anyway.\n", wrong, M * N, offer);
		} else {
			printf("matrix shape: float16 8x16x16 into float32 exact on %d of %d values%s\n",
			       M * N, M * N, offer);
			rc = 0;
		}
		fflush(stdout);
	}
	if (bc >= 0) xmx_buf_destroy(bc);
	if (bb >= 0) xmx_buf_destroy(bb);
	if (ba >= 0) xmx_buf_destroy(ba);
	free(a_h); free(b_h); free(got); free(a_i); free(b_i);
	return rc;
}

int nr_device_probe_child(const char *work_dir)
{
	if (!work_dir || !*work_dir) return -1;
	int skip_half = env_flag("NR_SKIP_HALF_CHECK", 0);
	int skip_shape = env_flag("NR_SKIP_SHAPE_CHECK", 0);
	int did_init = 0;
	if (skip_half) {
		printf("half rounding: NOT CHECKED (NR_SKIP_HALF_CHECK=1)\n");
		fflush(stdout);
	} else if (run_half_probe(work_dir, &did_init) != 0) {
		return -1;
	}
	if (skip_shape) {
		printf("matrix shape: NOT CHECKED (NR_SKIP_SHAPE_CHECK=1)\n");
		fflush(stdout);
	} else if (run_shape_probe(work_dir, !did_init) != 0) {
		return -1;
	}
	return 0;
}

#ifdef _WIN32
static size_t append_quoted_arg(char *dst, size_t cap, size_t off, const char *arg)
{
	int need_q = (*arg == '\0');
	for (const char *p = arg; *p; p++) {
		if (*p == ' ' || *p == '\t' || *p == '"') { need_q = 1; break; }
	}
	if (off > 0 && off < cap) dst[off++] = ' ';
	if (!need_q) {
		int n = snprintf(dst + off, off < cap ? cap - off : 0, "%s", arg);
		return off + (n > 0 ? (size_t)n : 0);
	}
	if (off < cap) dst[off++] = '"';
	for (const char *p = arg; *p; p++) {
		size_t bs = 0;
		while (*p == '\\') { bs++; p++; }
		if (*p == '\0') {
			for (size_t i = 0; i < bs * 2 && off < cap; i++) dst[off++] = '\\';
			break;
		} else if (*p == '"') {
			for (size_t i = 0; i < bs * 2 + 1 && off < cap; i++) dst[off++] = '\\';
			if (off < cap) dst[off++] = '"';
		} else {
			for (size_t i = 0; i < bs && off < cap; i++) dst[off++] = '\\';
			if (off < cap) dst[off++] = *p;
		}
	}
	if (off < cap) dst[off++] = '"';
	if (off < cap) dst[off] = '\0';
	return off;
}
#endif

int nr_check_device(const char *self_exe, const char *work_dir, char *err, size_t err_cap)
{
	if (env_flag("NR_SKIP_HALF_CHECK", 0) && env_flag("NR_SKIP_SHAPE_CHECK", 0))
		return 0;
	if (!self_exe || !*self_exe || !work_dir || !*work_dir) {
		set_err(err, err_cap, "invalid args for nr_check_device");
		return -1;
	}
#ifdef _WIN32
	char cmd[2048];
	size_t off = 0;
	off = append_quoted_arg(cmd, sizeof cmd, off, self_exe);
	off = append_quoted_arg(cmd, sizeof cmd, off, "--device-probe");
	off = append_quoted_arg(cmd, sizeof cmd, off, work_dir);
	if (off >= sizeof cmd) {
		set_err(err, err_cap, "device probe command line too long");
		return -1;
	}
	STARTUPINFOA si;
	PROCESS_INFORMATION pi;
	memset(&si, 0, sizeof si);
	memset(&pi, 0, sizeof pi);
	si.cb = sizeof si;
	/* The probe's lines go where the daemon's go (the log the layer opened for it), as the
	 * Python daemon prints its child's; no stdin, as Python gives it none. */
	fflush(stdout);
	fflush(stderr);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = NULL;
	si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
	si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
	if (!CreateProcessA(self_exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
		set_err(err, err_cap, "CreateProcess device probe failed (%lu)",
			(unsigned long)GetLastError());
		return -1;
	}
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	if (code != 0) {
		set_err(err, err_cap, "device validation probe failed (exit %lu)", (unsigned long)code);
		return -1;
	}
	return 0;
#else
	fflush(stdout);
	fflush(stderr);
	pid_t pid = fork();
	if (pid < 0) {
		set_err(err, err_cap, "fork device probe failed");
		return -1;
	}
	if (pid == 0) {
		char *argv[4] = { (char *)self_exe, "--device-probe", (char *)work_dir, NULL };
		execv(self_exe, argv);
		_exit(127);
	}
	int status = 0;
	if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		set_err(err, err_cap, "device validation probe failed");
		return -1;
	}
	return 0;
#endif
}

/* ---- ScratchArena ---- */

enum {
	ROLE_PROJECTION = 0,
	ROLE_BRANCH_VALUE = 1,
	ROLE_INPUT_KEY = 2,
	ROLE_QUERY_PROB = 3,
	ROLE_SCORES_CTX = 4,
	ROLE_RESIDUAL = 5
};

static int role_of_name(const char *name)
{
	if (!strcmp(name, "hidden16") || !strcmp(name, "proj") || !strcmp(name, "key16") ||
	    !strcmp(name, "attended") || !strcmp(name, "attention") ||
	    !strcmp(name, "transition.padded") || !strcmp(name, "transition.projected"))
		return ROLE_PROJECTION;
	if (!strcmp(name, "branch") || !strcmp(name, "v16"))
		return ROLE_BRANCH_VALUE;
	if (!strcmp(name, "value16") || !strcmp(name, "win16") || !strcmp(name, "ffn16") ||
	    !strcmp(name, "k16") || !strcmp(name, "transition.pooled16") ||
	    !strcmp(name, "transition.projected16"))
		return ROLE_INPUT_KEY;
	if (!strcmp(name, "heads16") || !strcmp(name, "core16") || !strcmp(name, "q16") ||
	    !strcmp(name, "probs16") || !strcmp(name, "merged16"))
		return ROLE_QUERY_PROB;
	if (!strcmp(name, "scores") || !strcmp(name, "context") || !strcmp(name, "context16") ||
	    !strcmp(name, "transition.upsampled"))
		return ROLE_SCORES_CTX;
	if (!strcmp(name, "ffn") || !strcmp(name, "transition.scaled"))
		return ROLE_RESIDUAL;
	return -1;
}

static void arena_init(struct nr_scratch_arena *a, int enabled)
{
	memset(a, 0, sizeof *a);
	a->enabled = enabled;
	for (int i = 0; i < NR_SCRATCH_MAX_SLOTS; i++) a->slots[i].buf_id = -1;
	for (int i = 0; i < (int)(sizeof a->direct_bufs / sizeof a->direct_bufs[0]); i++)
		a->direct_bufs[i] = -1;
}

static void arena_free(struct nr_scratch_arena *a)
{
	for (int i = 0; i < a->slot_count; i++) {
		if (a->slots[i].buf_id >= 0) {
			xmx_buf_destroy(a->slots[i].buf_id);
			a->slots[i].buf_id = -1;
		}
	}
	for (int i = 0; i < a->direct_count; i++) {
		if (a->direct_bufs[i] >= 0) {
			xmx_buf_destroy(a->direct_bufs[i]);
			a->direct_bufs[i] = -1;
		}
	}
	a->slot_count = 0;
	a->direct_count = 0;
	a->sealed = 0;
	a->discovering = 0;
}

static int arena_get(struct nr_scratch_arena *a, const char *name, size_t elem_size, uint64_t nelem)
{
	uint64_t bytes = nelem * (uint64_t)elem_size;
	if (bytes < 4u) bytes = 4u;
	if (!a->enabled) {
		if (a->discovering) return 0; /* stand-in value skipped during dry discovery */
		if (a->direct_count >= (int)(sizeof a->direct_bufs / sizeof a->direct_bufs[0]))
			return -1;
		int id = xmx_buf_create_kind(bytes, XMX_BUF_GRAPH);
		if (id >= 0) a->direct_bufs[a->direct_count++] = id;
		return id;
	}
	int role = role_of_name(name);
	int idx = -1;
	for (int i = 0; i < a->slot_count; i++) {
		struct nr_scratch_slot *s = &a->slots[i];
		if (role >= 0) {
			if (s->key_is_role && s->role == role) { idx = i; break; }
		} else {
			if (!s->key_is_role && s->elem_size == elem_size && strcmp(s->name, name) == 0) {
				idx = i;
				break;
			}
		}
	}
	if (idx < 0) {
		if (!a->discovering) return -1;
		if (a->slot_count >= NR_SCRATCH_MAX_SLOTS) return -1;
		idx = a->slot_count++;
		struct nr_scratch_slot *s = &a->slots[idx];
		memset(s, 0, sizeof *s);
		s->key_is_role = (role >= 0);
		s->role = role;
		if (role < 0) snprintf(s->name, sizeof s->name, "%s", name);
		s->elem_size = elem_size;
		s->nbytes = bytes;
		s->touched = 0;
		s->buf_id = xmx_buf_create_kind(256u, XMX_BUF_GRAPH);
		if (s->buf_id < 0) return -1;
	} else if (a->discovering) {
		if (bytes > a->slots[idx].nbytes) a->slots[idx].nbytes = bytes;
	}
	return a->slots[idx].buf_id;
}

static void arena_touch(struct nr_scratch_arena *a, int buf_id)
{
	if (!a->enabled || !a->discovering || buf_id < 0) return;
	for (int i = 0; i < a->slot_count; i++) {
		if (a->slots[i].buf_id == buf_id) {
			a->slots[i].touched = 1;
			return;
		}
	}
}

static int arena_seal(struct nr_scratch_arena *a, char *err, size_t err_cap)
{
	if (!a->enabled) {
		a->discovering = 0;
		a->sealed = 1;
		return 0;
	}
	a->discovering = 0;
	for (int i = 0; i < a->slot_count; i++) {
		if (a->slots[i].buf_id >= 0) {
			xmx_buf_destroy(a->slots[i].buf_id);
			a->slots[i].buf_id = -1;
		}
	}
	for (int i = 0; i < a->slot_count; i++) {
		if (!a->slots[i].touched) continue;
		int id = xmx_buf_create_kind(a->slots[i].nbytes, XMX_BUF_GRAPH);
		if (id < 0) {
			set_err(err, err_cap, "scratch allocation failed: %s", xmx_error());
			return -1;
		}
		a->slots[i].buf_id = id;
	}
	a->sealed = 1;
	return 0;
}

/* ---- Thin recording wrappers (track scratch touches & map errors) ---- */

struct rec_ctx {
	struct nr_resident_frame *f;
	char *err;
	size_t err_cap;
	int failed;
};

static int fail_xmx(struct rec_ctx *rc, const char *what)
{
	set_err(rc->err, rc->err_cap, "%s: %s", what, xmx_error());
	rc->failed = 1;
	return -1;
}

static int sc2(struct rec_ctx *rc, const char *name, uint64_t nelem)
{
	int id = arena_get(&rc->f->arena, name, 2u, nelem);
	if (id < 0) {
		set_err(rc->err, rc->err_cap, "scratch buffer '%s' missing/failed", name);
		rc->failed = 1;
	}
	return id;
}

static int sc4(struct rec_ctx *rc, const char *name, uint64_t nelem)
{
	int id = arena_get(&rc->f->arena, name, 4u, nelem);
	if (id < 0) {
		set_err(rc->err, rc->err_cap, "scratch buffer '%s' missing/failed", name);
		rc->failed = 1;
	}
	return id;
}

static void touch_ids(struct rec_ctx *rc, int a, int b, int c, int d, int e, int f)
{
	struct nr_scratch_arena *ar = &rc->f->arena;
	arena_touch(ar, a); arena_touch(ar, b); arena_touch(ar, c);
	arena_touch(ar, d); arena_touch(ar, e); arena_touch(ar, f);
}

static int rec_unary(struct rec_ctx *rc, unsigned flags, int a, int b, int c, int d,
		     unsigned n, unsigned channels, float p0, unsigned batch,
		     unsigned sa, unsigned sb, unsigned sc, unsigned k)
{
	if (rc->failed) return -1;
	touch_ids(rc, a, b, c, d, -1, -1);
	if (xmx_rec_unary(flags, a, b, c, d, n, channels, p0, batch, sa, sb, sc, k) != 0)
		return fail_xmx(rc, "xmx_rec_unary");
	return 0;
}

static int rec_unary2(struct rec_ctx *rc, unsigned flags, int a, int b, int c, int d, int second,
		      unsigned n, unsigned channels, float p0, unsigned batch,
		      unsigned sa, unsigned sb, unsigned sc, unsigned k)
{
	if (rc->failed) return -1;
	touch_ids(rc, a, b, c, d, second, -1);
	if (xmx_rec_unary2(flags, a, b, c, d, second, n, channels, p0, batch, sa, sb, sc, k) != 0)
		return fail_xmx(rc, "xmx_rec_unary2");
	return 0;
}

static int rec_row(struct rec_ctx *rc, unsigned flags, int a, int b, int c, int d,
		   unsigned rows, unsigned width, unsigned heads, unsigned scaled,
		   unsigned stride, float cap)
{
	if (rc->failed) return -1;
	touch_ids(rc, a, b, c, d, -1, -1);
	if (xmx_rec_row(flags, a, b, c, d, rows, width, heads, scaled, stride, cap) != 0)
		return fail_xmx(rc, "xmx_rec_row");
	return 0;
}

static int rec_gemm(struct rec_ctx *rc, int a, int b, int c, unsigned M, unsigned N, unsigned K,
		    unsigned batch, unsigned sa, unsigned sb, unsigned sc, unsigned bt,
		    unsigned lda, unsigned ldb, unsigned ldc,
		    unsigned oa, unsigned ob, unsigned oc)
{
	if (rc->failed) return -1;
	touch_ids(rc, a, b, c, -1, -1, -1);
	if (xmx_rec_gemm(a, b, c, M, N, K, batch, sa, sb, sc, bt, lda, ldb, ldc, oa, ob, oc) != 0)
		return fail_xmx(rc, "xmx_rec_gemm");
	return 0;
}

static int rec_gemm_residual(struct rec_ctx *rc, int a, int b, int c, int skip, int cosine,
			     unsigned M, unsigned N, unsigned K, unsigned flags)
{
	if (rc->failed) return -1;
	touch_ids(rc, a, b, c, skip, cosine, -1);
	if (xmx_rec_gemm_residual(a, b, c, skip, cosine, M, N, K, flags) != 0)
		return fail_xmx(rc, "xmx_rec_gemm_residual");
	return 0;
}

static int rec_gemm_dual(struct rec_ctx *rc, int a, int b, int c, int half_copy,
			 unsigned M, unsigned N, unsigned K)
{
	if (rc->failed) return -1;
	touch_ids(rc, a, b, c, half_copy, -1, -1);
	if (xmx_rec_gemm_dual(a, b, c, half_copy, M, N, K) != 0)
		return fail_xmx(rc, "xmx_rec_gemm_dual");
	return 0;
}

/* ---- Network block & transition graph recorders ---- */

/* Emit residual addition (`out = branch + skip * cosine`) honoring fuse_residual fallback. */
static int emit_gemm_residual(struct rec_ctx *rc, int a, int b, int target, int skip, int cosine,
			      unsigned M, unsigned N, unsigned K,
			      unsigned epi, int narrow, int skip_half,
			      const uint32_t *win_geom /* NULL or [h,w,across,pad] */)
{
	const struct nr_rt *rt = rc->f->rt;
	unsigned pub_flags = ((epi & 0xFu) << 8) | (narrow ? 0x1000u : 0u);
	unsigned sk_bit = skip_half ? 0x40000u : 0u;
	if (win_geom) {
		if (rt->fuse_window_residual) {
			touch_ids(rc, a, b, target, skip, cosine, -1);
			if (xmx_rec_gemm_window_residual(a, b, target, skip, cosine, M, N, K,
							 pub_flags | sk_bit,
							 win_geom[0], win_geom[1],
							 win_geom[2], win_geom[3]) != 0)
				return fail_xmx(rc, "xmx_rec_gemm_window_residual");
			return 0;
		}
		int br = sc4(rc, "branch", (uint64_t)M * N);
		if (rec_gemm(rc, a, b, br, M, N, K, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)) return -1;
		unsigned pixels = win_geom[0] * win_geom[1];
		unsigned res_fl = XMX_OP_RESIDUAL | pub_flags | 0x4000u | (skip_half ? 0x10000u : 0u);
		return rec_unary(rc, res_fl, br, skip, target, cosine, pixels * N, N, 1.0f,
				 8u, win_geom[0], win_geom[1], win_geom[2], win_geom[3]);
	}
	if (rt->fuse_residual) {
		return rec_gemm_residual(rc, a, b, target, skip, cosine, M, N, K, pub_flags | sk_bit);
	}
	int br = sc4(rc, "branch", (uint64_t)M * N);
	if (rec_gemm(rc, a, b, br, M, N, K, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)) return -1;
	unsigned res_fl = XMX_OP_RESIDUAL | pub_flags | (skip_half ? 0x10000u : 0u);
	return rec_unary(rc, res_fl, br, skip, target, cosine, M * N, N, 1.0f, 0, 0, 0, 0, 0);
}

/* Record `groups` parallel small GEMMs, batched or sequential when !rt->batch_ffn. */
static int emit_ffn_groups(struct rec_ctx *rc, int a, int b, int c,
			   unsigned M, unsigned N, unsigned K, unsigned groups,
			   unsigned lda, unsigned ldb, unsigned ldc,
			   unsigned sa, unsigned sb, unsigned sc,
			   unsigned epi)
{
	unsigned bt = ((epi & 0xFu) << 8) | 0x1000u;
	if (rc->f->rt->batch_ffn) {
		return rec_gemm(rc, a, b, c, M, N, K, groups, sa, sb, sc, bt, lda, ldb, ldc, 0, 0, 0);
	}
	for (unsigned g = 0; g < groups; g++) {
		if (rec_gemm(rc, a, b, c, M, N, K, 1, 0, 0, 0, bt, lda, ldb, ldc,
			     g * sa, g * sb, g * sc))
			return -1;
	}
	return 0;
}

/* Feed-forward network shared by plain (C=32), branched (C>=64), and split (C=512). */
static int record_ffn(struct rec_ctx *rc, const struct nr_block_weights *bw,
		      int in16, int skip_buf, int skip_half, int out_buf,
		      unsigned rows, int out_narrow_e4m3)
{
	struct nr_rt *rt = rc->f->rt;
	unsigned C = (unsigned)bw->channels;
	unsigned out_epi = out_narrow_e4m3 ? XMX_EPI_E4M3 : 0u;
	unsigned out_flags = out_narrow_e4m3 ? 0x1100u : 0u;

	if (bw->kind == NR_BLOCK_SPLIT) {
		int core16 = sc2(rc, "core16", (uint64_t)rows * C);
		int hidden16 = sc2(rc, "hidden16", (uint64_t)rows * (unsigned)bw->groups * 256u);
		int ffn16 = sc2(rc, "ffn16", (uint64_t)rows * C);
		if (rec_gemm(rc, in16, bw->first.id, core16, rows, C, C, 1,
			     0, 0, 0, 0x1100u, 0, 0, 0, 0, 0, 0))
			return -1;
		if (emit_ffn_groups(rc, core16, bw->expand.id, hidden16, rows, 256u, 64u,
				    (unsigned)bw->groups, C, 0, (unsigned)bw->groups * 256u,
				    64u, 64u * 256u, 256u, XMX_EPI_GATE))
			return -1;
		if (emit_ffn_groups(rc, hidden16, bw->project.id, ffn16, rows, 64u, 256u,
				    (unsigned)bw->groups, (unsigned)bw->groups * 256u, 0, C,
				    256u, 256u * 64u, 64u, XMX_EPI_E4M3))
			return -1;
		return emit_gemm_residual(rc, ffn16, bw->weight3.id, out_buf, skip_buf, bw->ffn_cos.id,
					  rows, C, C, out_epi, out_narrow_e4m3, skip_half, NULL);
	}

	if (bw->kind == NR_BLOCK_GLOBAL) {
		unsigned H = (unsigned)bw->hidden_width;
		int hidden16 = sc2(rc, "hidden16", (uint64_t)rows * H);
		if (rec_gemm(rc, in16, bw->expand.id, hidden16, rows, H, C, 1,
			     0, 0, 0, 0x1300u, 0, 0, 0, 0, 0, 0))
			return -1;
		return emit_gemm_residual(rc, hidden16, bw->ffn_proj.id, out_buf, skip_buf, bw->ffn_cos.id,
					  rows, C, H, out_epi, out_narrow_e4m3, skip_half, NULL);
	}

	if (bw->branched) {
		unsigned G = (unsigned)bw->groups;
		unsigned mid_dim = G * 32u;
		int ffn16 = sc2(rc, "ffn16", (uint64_t)rows * mid_dim);
		if (rt->fuse_ffn && rt->fuse_branched_ffn) {
			if (nr_rt_ensure_ffn(rt, rc->err, rc->err_cap) != 0) { rc->failed = 1; return -1; }
			touch_ids(rc, in16, bw->expand.id, bw->branch.id, ffn16, -1, -1);
			if (xmx_rec_ffn(in16, bw->expand.id, bw->branch.id, ffn16, -1, -1,
					rows, C, 128u, G, 0x1100u) != 0)
				return fail_xmx(rc, "xmx_rec_ffn (branched)");
		} else {
			int hidden16 = sc2(rc, "hidden16", (uint64_t)rows * G * 128u);
			if (emit_ffn_groups(rc, in16, bw->expand.id, hidden16, rows, 128u, C, G,
					    0, 0, G * 128u, 0, C * 128u, 128u, XMX_EPI_GATE_E4M3))
				return -1;
			if (emit_ffn_groups(rc, hidden16, bw->branch.id, ffn16, rows, 32u, 128u, G,
					    G * 128u, 0, mid_dim, 128u, 128u * 32u, 32u, XMX_EPI_E4M3))
				return -1;
		}
		return emit_gemm_residual(rc, ffn16, bw->ffn_out.id, out_buf, skip_buf, bw->ffn_cos.id,
					  rows, C, mid_dim, out_epi, out_narrow_e4m3, skip_half, NULL);
	}

	/* Plain 32-channel FFN */
	if (rt->fuse_ffn && (rows % 16u == 0u)) {
		if (nr_rt_ensure_ffn(rt, rc->err, rc->err_cap) != 0) { rc->failed = 1; return -1; }
		unsigned flags = out_flags | (skip_half ? 0x40000u : 0u);
		touch_ids(rc, in16, bw->expand.id, bw->branch.id, out_buf, skip_buf, bw->ffn_cos.id);
		if (xmx_rec_ffn(in16, bw->expand.id, bw->branch.id, out_buf, skip_buf, bw->ffn_cos.id,
				rows, C, 128u, 1u, flags) != 0)
			return fail_xmx(rc, "xmx_rec_ffn (plain)");
		return 0;
	}
	int hidden16 = sc2(rc, "hidden16", (uint64_t)rows * 128u);
	if (rec_gemm(rc, in16, bw->expand.id, hidden16, rows, 128u, C, 1,
		     0, 0, 0, 0x1300u, 0, 0, 0, 0, 0, 0))
		return -1;
	return emit_gemm_residual(rc, hidden16, bw->branch.id, out_buf, skip_buf, bw->ffn_cos.id,
				  rows, C, 128u, out_epi, out_narrow_e4m3, skip_half, NULL);
}

/* Unfused/QKV-window attention sequence (used for C=256, split C=512, or when fused window blocks off). */
static int record_window_attn(struct rec_ctx *rc, const struct nr_block_weights *bw,
			      int img_buf, int img_half, int publish_img,
			      int out_buf, int h, int w,
			      int out_narrow_e4m3, int pooled_buf, int head_buf)
{
	struct nr_rt *rt = rc->f->rt;
	unsigned C = (unsigned)bw->channels;
	unsigned heads = (unsigned)bw->heads;
	int ph = 0, pw = 0, across = 0;
	uint32_t pad = 0;
	nr_window_extent(h, w, bw->origin_y, bw->origin_x, &ph, &pw, &across, &pad);
	unsigned windows = (unsigned)(ph / 8) * (unsigned)(pw / 8);
	unsigned win_rows = windows * 64u;
	unsigned elems = win_rows * C;

	int q16 = sc2(rc, "q16", elems);
	int k16 = sc2(rc, "k16", elems);
	int v16 = sc2(rc, "v16", elems);

	if (rt->qkv_epilogue && rt->fuse_partition) {
		unsigned mode = (img_half ? 1u : 0u) | (publish_img ? 2u : 0u);
		touch_ids(rc, img_buf, bw->qkv.id, q16, k16, v16, bw->scale.id);
		if (xmx_rec_gemm_qkv_window(img_buf, bw->qkv.id, q16, k16, v16, bw->scale.id,
					    win_rows, C, heads, 64u,
					    (unsigned)w, (unsigned)h, (unsigned)across, pad, mode) != 0)
			return fail_xmx(rc, "xmx_rec_gemm_qkv_window");
	} else {
		int part16 = sc2(rc, "win16", elems);
		unsigned p_flags = XMX_OP_PARTITION | (publish_img ? 0x1100u : 0x1000u)
				 | (img_half ? 0x8000u : 0u);
		if (rec_unary(rc, p_flags, img_buf, img_buf, part16, img_buf,
			      elems, C, 1.0f, 8u, (unsigned)h, (unsigned)w, (unsigned)across, pad))
			return -1;
		int qkv32 = sc4(rc, "qkv32", (uint64_t)win_rows * 3u * C);
		if (rec_gemm(rc, part16, bw->qkv.id, qkv32, win_rows, 3u * C, C, 1,
			     0, 0, 0, 0, 0, 0, 0, 0, 0, 0))
			return -1;
		if (rt->fuse_qk) {
			if (rec_row(rc, XMX_ROW_COSINE_PUBLISH | 0x21000u,
				    qkv32, qkv32, q16, bw->scale.id,
				    windows * heads * 64u, 64u, heads, 1u, 0, 0.0f))
				return -1;
			if (rec_row(rc, XMX_ROW_COSINE_PUBLISH | 0x61000u,
				    qkv32, qkv32, k16, qkv32,
				    windows * heads * 64u, 64u, heads, 0u, 0, 0.0f))
				return -1;
		} else {
			int q_tmp = sc2(rc, "qkv_tmp16", elems);
			if (rec_unary(rc, XMX_OP_SPLIT_HEADS | 0x1400u, qkv32, qkv32, q_tmp, qkv32,
				      elems, C, 1.0f, heads, 64u, 0u, 0, 0))
				return -1;
			if (rec_row(rc, XMX_ROW_COSINE_PUBLISH | 0x9000u, q_tmp, q_tmp, q16, bw->scale.id,
				    windows * heads * 64u, 64u, heads, 1u, 0, 0.0f))
				return -1;
			if (rec_unary(rc, XMX_OP_SPLIT_HEADS | 0x1400u, qkv32, qkv32, q_tmp, qkv32,
				      elems, C, 1.0f, heads, 64u, 1u, 0, 0))
				return -1;
			if (rec_row(rc, XMX_ROW_COSINE_PUBLISH | 0x9000u, q_tmp, q_tmp, k16, q_tmp,
				    windows * heads * 64u, 64u, heads, 0u, 0, 0.0f))
				return -1;
		}
		if (rec_unary(rc, XMX_OP_SPLIT_HEADS | 0x1100u, qkv32, qkv32, v16, qkv32,
			      elems, C, 1.0f, heads, 64u, 2u, 0, 0))
			return -1;
	}

	int attended16 = sc2(rc, "attended", elems);
	if (rt->fuse_window_attention) {
		if (nr_rt_ensure_window(rt, rc->err, rc->err_cap) != 0) { rc->failed = 1; return -1; }
		touch_ids(rc, q16, k16, v16, bw->bias.id, attended16, -1);
		if (xmx_rec_window_attention(q16, k16, v16, bw->bias.id, attended16,
					     windows * heads, heads,
					     (unsigned)(rt->window_merged ? 1 : 0)) != 0)
			return fail_xmx(rc, "xmx_rec_window_attention");
	} else {
		unsigned bh = windows * heads;
		int scores32 = sc4(rc, "scores", (uint64_t)bh * 64u * 64u);
		int probs16 = sc2(rc, "probs16", (uint64_t)bh * 64u * 64u);
		int ctx32 = sc4(rc, "context", elems);
		if (rec_gemm(rc, q16, k16, scores32, 64u, 64u, 32u, bh,
			     64u * 32u, 64u * 32u, 64u * 64u, 1u, 0, 0, 0, 0, 0, 0))
			return -1;
		if (rec_row(rc, XMX_ROW_SOFTMAX | 0x3000u, scores32, bw->bias.id, probs16, scores32,
			    bh * 64u, 64u, heads, 0u, 0, 0.0f))
			return -1;
		if (rec_gemm(rc, probs16, v16, ctx32, 64u, 32u, 64u, bh,
			     64u * 64u, 64u * 32u, 64u * 32u, 0u, 0, 0, 0, 0, 0, 0))
			return -1;
		if (rec_unary(rc, XMX_OP_MERGE_HEADS | 0x1100u, ctx32, ctx32, attended16, ctx32,
			      elems, C, 1.0f, heads, 64u, 0, 0, 0))
			return -1;
	}

	uint32_t win_geom[4] = { (uint32_t)h, (uint32_t)w, (uint32_t)across, pad };
	if (pooled_buf >= 0) {
		int raw32 = out_buf;
		int mid_raw = sc4(rc, "proj", (uint64_t)(h * w) * C);
		(void)raw32;
		/* For stem unfused path, write float32 raw then pool2_skip into (out_buf, pooled_buf). */
		if (rt->fuse_window_residual && rt->fuse_pool) {
			touch_ids(rc, attended16, bw->out.id, out_buf, img_buf, bw->attn_cos.id, pooled_buf);
			if (xmx_rec_gemm_window_residual_pool(attended16, bw->out.id, out_buf,
							      img_buf, bw->attn_cos.id, pooled_buf,
							      win_rows, C, C, img_half ? 0x40000u : 0u,
							      (unsigned)h, (unsigned)w, (unsigned)across, pad) != 0)
				return fail_xmx(rc, "xmx_rec_gemm_window_residual_pool");
			return 0;
		}
		if (emit_gemm_residual(rc, attended16, bw->out.id, mid_raw, img_buf, bw->attn_cos.id,
				       win_rows, C, C, 0u, 0, img_half, win_geom))
			return -1;
		if (rt->fuse_pool) {
			return rec_unary2(rc, XMX_OP_POOL2_SKIP | 0x1100u, mid_raw, mid_raw,
					  pooled_buf, mid_raw, out_buf,
					  (unsigned)((h / 2) * (w / 2)) * C, C, 1.0f,
					  0, 0, (unsigned)w, 0, 0);
		}
		if (rec_unary(rc, XMX_OP_E4M3_HALF, mid_raw, mid_raw, out_buf, mid_raw,
			      (unsigned)(h * w) * C, 0, 1.0f, 0, 0, 0, 0, 0))
			return -1;
		return rec_unary(rc, XMX_OP_POOL2 | 0x1100u, mid_raw, mid_raw, pooled_buf, mid_raw,
				 (unsigned)((h / 2) * (w / 2)) * C, C, 1.0f, 0, 0, (unsigned)w, 0, 0);
	}

	if (head_buf >= 0) {
		int blk16 = sc2(rc, "proj", (uint64_t)(h * w) * C);
		if (emit_gemm_residual(rc, attended16, bw->out.id, blk16, img_buf, bw->attn_cos.id,
				       win_rows, C, C, XMX_EPI_NONE, 1, img_half, win_geom))
			return -1;
		unsigned compact_bit = rt->compact_head ? 0x10000u : 0u;
		return rec_gemm(rc, blk16, head_buf, out_buf, (unsigned)(h * w), 16u, C, 1,
				0, 0, 0, compact_bit, 0, 0, rt->compact_head ? 4u : 0u, 0, 0, 0);
	}

	return emit_gemm_residual(rc, attended16, bw->out.id, out_buf, img_buf, bw->attn_cos.id,
				  win_rows, C, C, out_narrow_e4m3 ? XMX_EPI_E4M3 : 0u,
				  out_narrow_e4m3, img_half, win_geom);
}

/* Record one attention half (fused window_block / window_block_wide / unfused). */
static int record_window_block_attn(struct rec_ctx *rc, const struct nr_block_weights *bw,
				    int img_buf, int img_half, int out_buf,
				    int h, int w, int out_narrow_e4m3,
				    int pooled_buf, int head_buf)
{
	struct nr_rt *rt = rc->f->rt;
	int C = bw->channels;
	int ph = 0, pw = 0, across = 0;
	uint32_t pad = 0;
	nr_window_extent(h, w, bw->origin_y, bw->origin_x, &ph, &pw, &across, &pad);
	unsigned windows = (unsigned)(ph / 8) * (unsigned)(pw / 8);

	if (C == 32 && rt->fuse_window_block &&
	    (head_buf < 0 || rt->fuse_head) &&
	    (pooled_buf < 0 || rt->fuse_pool)) {
		if (nr_rt_ensure_window_block(rt, rc->err, rc->err_cap) != 0) { rc->failed = 1; return -1; }
		unsigned flags = 0;
		if (img_half) flags |= 0x8000u;
		if (head_buf >= 0) {
			flags |= rt->compact_head ? 0x1000000u : 0x3000000u;
		} else if (pooled_buf >= 0) {
			flags |= 0x800000u;
		} else if (out_narrow_e4m3) {
			flags |= 0x1100u;
		}
		int aux = (head_buf >= 0) ? head_buf : pooled_buf;
		touch_ids(rc, img_buf, bw->qkv.id, bw->out.id, out_buf, bw->bias.id, bw->attn_cos.id);
		touch_ids(rc, bw->scale.id, aux, -1, -1, -1, -1);
		if (xmx_rec_window_block(img_buf, bw->qkv.id, bw->out.id, out_buf,
					 bw->bias.id, bw->attn_cos.id, bw->scale.id, aux,
					 windows, (unsigned)h, (unsigned)w, (unsigned)across,
					 pad, flags) != 0)
			return fail_xmx(rc, "xmx_rec_window_block");
		return 0;
	}

	if ((C == 64 || C == 128) && (rt->wide_window_mask & (C == 64 ? 1 : 2)) &&
	    rt->window_block_wide_ready && xmx_window_block_wide_ok()) {
		unsigned flags = (img_half ? 0x8000u : 0x4000u) | (out_narrow_e4m3 ? 0x1100u : 0u);
		touch_ids(rc, img_buf, bw->qkv.id, bw->out.id, out_buf, bw->bias.id, bw->attn_cos.id);
		touch_ids(rc, bw->scale.id, -1, -1, -1, -1, -1);
		if (xmx_rec_window_block_wide(img_buf, bw->qkv.id, bw->out.id, out_buf,
					      bw->bias.id, bw->attn_cos.id, bw->scale.id,
					      (unsigned)bw->heads, windows,
					      (unsigned)h, (unsigned)w, (unsigned)across,
					      pad, flags) != 0)
			return fail_xmx(rc, "xmx_rec_window_block_wide");
		return 0;
	}

	return record_window_attn(rc, bw, img_buf, img_half, !img_half, out_buf, h, w,
				  out_narrow_e4m3, pooled_buf, head_buf);
}

/* Global bottleneck block (ViT softmax over H6*W6 tokens, 32 heads, C=1024). */
static int record_global_block(struct rec_ctx *rc, const struct nr_block_weights *bw,
			       int in16, int out16, int h, int w)
{
	struct nr_rt *rt = rc->f->rt;
	unsigned tokens = (unsigned)(h * w);
	unsigned rows = ((tokens + 31u) / 32u) * 32u;
	if (rows < 32u) rows = 32u;
	unsigned C = (unsigned)bw->channels;
	unsigned heads = (unsigned)bw->heads;

	int ffn16 = sc2(rc, "global.io16", (uint64_t)tokens * C);
	if (record_ffn(rc, bw, in16, in16, 1, ffn16, tokens, 1)) return -1;

	int attn_in16 = ffn16;
	if (rows != tokens) {
		attn_in16 = sc2(rc, "pad_rows16", (uint64_t)rows * C);
		if (rec_unary(rc, XMX_OP_PAD_END | 0x9000u, ffn16, ffn16, attn_in16, ffn16,
			      rows * C, C, 1.0f, 0, 1u, tokens, rows, 0))
			return -1;
	}

	int q16 = sc2(rc, "q16", (uint64_t)heads * rows * 32u);
	int k16 = sc2(rc, "k16", (uint64_t)heads * rows * 32u);
	int v16 = sc2(rc, "v16", (uint64_t)heads * rows * 32u);
	if (rt->qkv_epilogue) {
		touch_ids(rc, attn_in16, bw->qkv.id, q16, k16, v16, bw->scale.id);
		if (xmx_rec_gemm_qkv(attn_in16, bw->qkv.id, q16, k16, v16, bw->scale.id,
				     rows, C, heads, rows, 1u) != 0)
			return fail_xmx(rc, "xmx_rec_gemm_qkv (global)");
	} else {
		int qkv32 = sc4(rc, "qkv32", (uint64_t)rows * 3u * C);
		if (rec_gemm(rc, attn_in16, bw->qkv.id, qkv32, rows, 3u * C, C, 1,
			     0, 0, 0, 0, 0, 0, 0, 0, 0, 0))
			return -1;
		if (rec_row(rc, XMX_ROW_COSINE_PUBLISH | 0xa1000u,
			    qkv32, qkv32, q16, bw->scale.id,
			    heads * rows, rows, heads, 1u, 0, 0.0f))
			return -1;
		if (rec_row(rc, XMX_ROW_COSINE_PUBLISH | 0xe1000u,
			    qkv32, qkv32, k16, qkv32,
			    heads * rows, rows, heads, 0u, 0, 0.0f))
			return -1;
		if (rec_unary(rc, XMX_OP_SPLIT_HEADS | 0x1100u, qkv32, qkv32, v16, qkv32,
			      heads * rows * 32u, C, 1.0f, heads, rows, 2u, 0, 0))
			return -1;
	}

	int merged16 = sc2(rc, "context16", (uint64_t)rows * C);
	if (rt->fuse_global_attention) {
		if (nr_rt_ensure_global_attention(rt, rc->err, rc->err_cap) != 0) {
			rc->failed = 1;
			return -1;
		}
		touch_ids(rc, q16, k16, v16, merged16, -1, -1);
		if (xmx_rec_global_attention(q16, k16, v16, merged16, rows, tokens, heads) != 0)
			return fail_xmx(rc, "xmx_rec_global_attention");
	} else {
		int scores32 = sc4(rc, "scores", (uint64_t)heads * rows * rows);
		int probs16 = sc2(rc, "probs16", (uint64_t)heads * rows * rows);
		int recip32 = sc4(rc, "reciprocal", (uint64_t)heads * rows);
		int ctx32 = sc4(rc, "global.value", (uint64_t)heads * rows * 32u);
		if (rec_gemm(rc, q16, k16, scores32, rows, rows, 32u, heads,
			     rows * 32u, rows * 32u, rows * rows, 1u, 0, 0, 0, 0, 0, 0))
			return -1;
		if (rec_row(rc, XMX_ROW_VIT_SOFTMAX | 0x1000u, scores32, scores32, probs16, recip32,
			    heads * rows, tokens, 0, 0, rows, 0.0f))
			return -1;
		if (rec_gemm(rc, probs16, v16, ctx32, rows, 32u, rows, heads,
			     rows * rows, rows * 32u, rows * 32u, 0u, 0, 0, 0, 0, 0, 0))
			return -1;
		if (rec_unary(rc, XMX_OP_MERGE_HEADS | 0x21100u, ctx32, ctx32, merged16, recip32,
			      rows * C, C, 1.0f, heads, rows, 0, 0, 0))
			return -1;
	}

	return emit_gemm_residual(rc, merged16, bw->out.id, out16, ffn16, bw->attn_cos.id,
				  tokens, C, C, XMX_EPI_E4M3, 1, 1, NULL);
}

/* Downsample transition: raw float32 src -> optional pad_end -> 2x2 pool -> weight0 -> next_cur (E4M3 half). */
static int record_downsample(struct rec_ctx *rc, const struct nr_edge_weights *edge,
			     int src_raw32, int dst16,
			     int src_h, int src_w, int src_c,
			     int dst_h, int dst_w, int dst_c)
{
	int in_h = dst_h * 2;
	int in_w = dst_w * 2;
	int pool_src = src_raw32;
	if (in_h != src_h || in_w != src_w) {
		pool_src = sc4(rc, "transition.padded", (uint64_t)in_h * in_w * src_c);
		if (rec_unary(rc, XMX_OP_PAD_END, src_raw32, src_raw32, pool_src, src_raw32,
			      (unsigned)(in_h * in_w * src_c), (unsigned)src_c, 1.0f,
			      0, (unsigned)src_h, (unsigned)src_w, (unsigned)in_w, 0))
			return -1;
	}
	int pooled16 = sc2(rc, "transition.pooled16", (uint64_t)dst_h * dst_w * src_c);
	if (rec_unary(rc, XMX_OP_POOL2 | 0x1100u, pool_src, pool_src, pooled16, pool_src,
		      (unsigned)(dst_h * dst_w * src_c), (unsigned)src_c, 1.0f,
		      0, 0, (unsigned)in_w, 0, 0))
		return -1;
	return rec_gemm(rc, pooled16, edge->weight0.id, dst16,
			(unsigned)(dst_h * dst_w), (unsigned)dst_c, (unsigned)src_c, 1,
			0, 0, 0, 0x1100u, 0, 0, 0, 0, 0, 0);
}

/* Upsample transition: cur -> weight0 -> upsample_add with skip -> dst16 (+ optional dst_raw32 for C=32). */
static int record_upsample_merge(struct rec_ctx *rc, const struct nr_edge_weights *edge,
				 int src16, int skip16, int dst16, int dst_raw32,
				 int src_h, int src_w, int src_c,
				 int dst_h, int dst_w, int dst_c)
{
	int proj32 = sc4(rc, "transition.projected", (uint64_t)src_h * src_w * dst_c);
	if (rec_gemm(rc, src16, edge->weight0.id, proj32,
		     (unsigned)(src_h * src_w), (unsigned)dst_c, (unsigned)src_c, 1,
		     0, 0, 0, 0u, 0, 0, 0, 0, 0, 0))
		return -1;

	unsigned n = (unsigned)(dst_h * dst_w * dst_c);
	if (dst_raw32 >= 0) {
		if (rc->f->rt->fuse_transition) {
			return rec_unary2(rc, XMX_OP_UPSAMPLE_ADD | 0x10000u,
					  proj32, skip16, dst_raw32, edge->sine.id, dst16,
					  n, (unsigned)dst_c, 1.0f, 0, (unsigned)dst_w, (unsigned)src_w, 0, 0);
		}
		int up = sc4(rc, "transition.upsampled", n);
		int sc = sc4(rc, "transition.scaled", n);
		if (rec_unary(rc, XMX_OP_UPSAMPLE2, proj32, proj32, up, proj32,
			      n, (unsigned)dst_c, 1.0f, 0, (unsigned)dst_w, (unsigned)src_w, 0, 0))
			return -1;
		if (rec_unary(rc, XMX_OP_SCALE_CHANNEL | 0x8000u, skip16, skip16, sc, edge->sine.id,
			      n, (unsigned)dst_c, 1.0f, 0, 0, 0, 0, 0))
			return -1;
		if (rec_unary(rc, XMX_OP_ADD, up, sc, dst_raw32, up, n, (unsigned)dst_c, 1.0f, 0, 0, 0, 0, 0))
			return -1;
		return rec_unary(rc, XMX_OP_E4M3_HALF, dst_raw32, dst_raw32, dst16, dst_raw32,
				 n, 0, 1.0f, 0, 0, 0, 0, 0);
	}

	if (rc->f->rt->fuse_transition) {
		return rec_unary(rc, XMX_OP_UPSAMPLE_ADD | 0x11100u,
				 proj32, skip16, dst16, edge->sine.id,
				 n, (unsigned)dst_c, 1.0f, 0, (unsigned)dst_w, (unsigned)src_w, 0, 0);
	}
	int up = sc4(rc, "transition.upsampled", n);
	int sc = sc4(rc, "transition.scaled", n);
	if (rec_unary(rc, XMX_OP_UPSAMPLE2, proj32, proj32, up, proj32,
		      n, (unsigned)dst_c, 1.0f, 0, (unsigned)dst_w, (unsigned)src_w, 0, 0))
		return -1;
	if (rec_unary(rc, XMX_OP_SCALE_CHANNEL | 0x8000u, skip16, skip16, sc, edge->sine.id,
		      n, (unsigned)dst_c, 1.0f, 0, 0, 0, 0, 0))
		return -1;
	return rec_unary(rc, XMX_OP_ADD | 0x1100u, up, sc, dst16, up,
			 n, (unsigned)dst_c, 1.0f, 0, 0, 0, 0, 0);
}

static int record_whole_frame(struct nr_resident_frame *f, int dry, char *err, size_t err_cap)
{
	struct nr_rt *rt = f->rt;
	const struct nr_device_weights *dw = &f->weights;
	const struct nr_topology *topo = &dw->topo;
	struct rec_ctx rc_obj = { f, err, err_cap, 0 };
	struct rec_ctx *rc = &rc_obj;

	if (xmx_begin() != 0) {
		set_err(err, err_cap, "xmx_begin: %s", xmx_error());
		return -1;
	}
	f->arena.discovering = dry ? 1 : 0;

	int H = f->height, W = f->width;
	int cur = f->cur_a;
	int next_cur = f->cur_b;

	/* Optional float32 -> float16 feature conversion */
	if (!rt->input_fp16) {
		if (rec_unary(rc, XMX_OP_TO_HALF, f->features, f->features, f->features16, f->features,
			      (unsigned)(H * W * 16), 16u, 1.0f, 0, 0, 0, 0, 0))
			goto fail;
	}

	/* 1. Stem block (block 0 at level 0: H x W x 32) -> writes skip0 and pools to level 1 (cur). */
	{
		const struct nr_block_weights *b0 = &dw->blocks[topo->stem];
		int ffn0 = sc4(rc, "ffn", (uint64_t)(H * W) * 32u);
		if (rt->fuse_stem_ffn && rt->fuse_ffn && ((unsigned)(H * W) % 16u == 0u)) {
			if (nr_rt_ensure_ffn(rt, err, err_cap) != 0) goto fail;
			touch_ids(rc, f->features16, dw->adapter.id, b0->expand.id, b0->branch.id,
				  ffn0, b0->ffn_cos.id);
			if (xmx_rec_ffn_stem(f->features16, dw->adapter.id, b0->expand.id, b0->branch.id,
					     ffn0, b0->ffn_cos.id, (unsigned)(H * W), 0u) != 0) {
				set_err(err, err_cap, "xmx_rec_ffn_stem: %s", xmx_error());
				goto fail;
			}
		} else {
			int stem_raw = sc4(rc, "transition.upsampled", (uint64_t)(H * W) * 32u);
			int stem_pub = sc2(rc, "transition.projected16", (uint64_t)(H * W) * 32u);
			if (rt->fuse_glue) {
				if (rec_gemm_dual(rc, f->features16, dw->adapter.id, stem_raw, stem_pub,
						  (unsigned)(H * W), 32u, 16u))
					goto fail;
			} else {
				if (rec_gemm(rc, f->features16, dw->adapter.id, stem_raw,
					     (unsigned)(H * W), 32u, 16u, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0))
					goto fail;
				if (rec_unary(rc, XMX_OP_E4M3_HALF, stem_raw, stem_raw, stem_pub, stem_raw,
					      (unsigned)(H * W * 32), 0, 1.0f, 0, 0, 0, 0, 0))
					goto fail;
			}
			if (record_ffn(rc, b0, stem_pub, stem_raw, 0, ffn0, (unsigned)(H * W), 0))
				goto fail;
		}
		if (record_window_block_attn(rc, b0, ffn0, 0, f->skip0, H, W, 1, cur, -1))
			goto fail;
	}

	/* 2. Encoder stages 0..3 (level s+1 -> skip[s] -> level s+2). */
	for (int s = 0; s < 4; s++) {
		int L = s + 1;
		int lh = f->level_h[L], lw = f->level_w[L], lc = f->level_c[L];
		unsigned pixels = (unsigned)(lh * lw);
		for (int i = 0; i < topo->encoder[s].count; i++) {
			const struct nr_block_weights *bw = &dw->blocks[topo->encoder[s].blocks[i]];
			next_cur = (cur == f->cur_a) ? f->cur_b : f->cur_a;
			if (lc == 32) {
				int ffn = sc4(rc, "ffn", (uint64_t)pixels * 32u);
				if (record_ffn(rc, bw, cur, cur, 1, ffn, pixels, 0)) goto fail;
				if (record_window_block_attn(rc, bw, ffn, 0, next_cur, lh, lw, 1, -1, -1))
					goto fail;
			} else {
				int ffn = sc2(rc, "ffn", (uint64_t)pixels * (unsigned)lc);
				if (record_ffn(rc, bw, cur, cur, 1, ffn, pixels, 1)) goto fail;
				if (record_window_block_attn(rc, bw, ffn, 1, next_cur, lh, lw, 1, -1, -1))
					goto fail;
			}
			cur = next_cur;
		}
		/* Transition block (attention writes raw float32 -> E4M3 skip + downsample). */
		int tidx = topo->encoder[s].transition;
		const struct nr_block_weights *tbw = &dw->blocks[tidx];
		const struct nr_edge_weights *te = &dw->down_edges[tidx];
		if (lc == 32) {
			int ffn = sc4(rc, "ffn", (uint64_t)pixels * 32u);
			if (record_ffn(rc, tbw, cur, cur, 1, ffn, pixels, 0)) goto fail;
			if (record_window_block_attn(rc, tbw, ffn, 0, f->raw_a, lh, lw, 0, -1, -1))
				goto fail;
		} else {
			int ffn = sc2(rc, "ffn", (uint64_t)pixels * (unsigned)lc);
			if (record_ffn(rc, tbw, cur, cur, 1, ffn, pixels, 1)) goto fail;
			if (record_window_block_attn(rc, tbw, ffn, 1, f->raw_a, lh, lw, 0, -1, -1))
				goto fail;
		}
		if (rec_unary(rc, XMX_OP_E4M3_HALF, f->raw_a, f->raw_a, f->enc_skips[s], f->raw_a,
			      pixels * (unsigned)lc, 0, 1.0f, 0, 0, 0, 0, 0))
			goto fail;
		next_cur = (cur == f->cur_a) ? f->cur_b : f->cur_a;
		if (record_downsample(rc, te, f->raw_a, next_cur, lh, lw, lc,
				      f->level_h[L + 1], f->level_w[L + 1], f->level_c[L + 1]))
			goto fail;
		cur = next_cur;
	}

	/* 3. Split encoder (level 5: H5 x W5 x 512) + bottleneck downsample to level 6. */
	{
		int lh = f->level_h[5], lw = f->level_w[5], lc = f->level_c[5];
		unsigned pixels = (unsigned)(lh * lw);
		for (int i = 0; i < topo->split_encoder_count; i++) {
			const struct nr_block_weights *bw = &dw->blocks[topo->split_encoder[i]];
			int is_last = (i + 1 == topo->split_encoder_count);
			int ffn = sc2(rc, "ffn", (uint64_t)pixels * (unsigned)lc);
			if (record_ffn(rc, bw, cur, cur, 1, ffn, pixels, 1)) goto fail;
			if (is_last) {
				if (record_window_attn(rc, bw, ffn, 1, 0, f->raw_a, lh, lw, 0, -1, -1))
					goto fail;
				if (rec_unary(rc, XMX_OP_E4M3_HALF, f->raw_a, f->raw_a, f->split_skip, f->raw_a,
					      pixels * (unsigned)lc, 0, 1.0f, 0, 0, 0, 0, 0))
					goto fail;
				next_cur = (cur == f->cur_a) ? f->cur_b : f->cur_a;
				if (record_downsample(rc, &dw->bottleneck, f->raw_a, next_cur,
						      lh, lw, lc, f->level_h[6], f->level_w[6], f->level_c[6]))
					goto fail;
				cur = next_cur;
			} else {
				next_cur = (cur == f->cur_a) ? f->cur_b : f->cur_a;
				if (record_window_attn(rc, bw, ffn, 1, 0, next_cur, lh, lw, 1, -1, -1))
					goto fail;
				cur = next_cur;
			}
		}
	}

	/* 4. Bottleneck (level 6: H6 x W6 x 1024 global attention). */
	{
		int lh = f->level_h[6], lw = f->level_w[6];
		for (int i = 0; i < NR_BOTTLENECK_DEPTH; i++) {
			const struct nr_block_weights *bw = &dw->blocks[topo->bottleneck[i]];
			next_cur = (cur == f->cur_a) ? f->cur_b : f->cur_a;
			if (record_global_block(rc, bw, cur, next_cur, lh, lw)) goto fail;
			cur = next_cur;
		}
	}

	/* 5. Decoder input merge (level 6 -> level 5 + split_skip). */
	next_cur = (cur == f->cur_a) ? f->cur_b : f->cur_a;
	if (record_upsample_merge(rc, &dw->decoder_input, cur, f->split_skip, next_cur, -1,
				  f->level_h[6], f->level_w[6], f->level_c[6],
				  f->level_h[5], f->level_w[5], f->level_c[5]))
		goto fail;
	cur = next_cur;

	/* 6. Split decoder (level 5: H5 x W5 x 512). */
	{
		int lh = f->level_h[5], lw = f->level_w[5], lc = f->level_c[5];
		unsigned pixels = (unsigned)(lh * lw);
		for (int i = 0; i < topo->split_decoder_count; i++) {
			const struct nr_block_weights *bw = &dw->blocks[topo->split_decoder[i]];
			int ffn = sc2(rc, "ffn", (uint64_t)pixels * (unsigned)lc);
			if (record_ffn(rc, bw, cur, cur, 1, ffn, pixels, 1)) goto fail;
			next_cur = (cur == f->cur_a) ? f->cur_b : f->cur_a;
			if (record_window_attn(rc, bw, ffn, 1, 0, next_cur, lh, lw, 1, -1, -1))
				goto fail;
			cur = next_cur;
		}
	}

	/* 7. Decoder stages 0..3 (level 5->4, 4->3, 3->2, 2->1). */
	for (int s = 0; s < 4; s++) {
		int up_idx = topo->decoder[s].upsample;
		int skip_s = topo->decoder[s].skip_level; /* 3, 2, 1, 0 -> level 4, 3, 2, 1 */
		int dst_L = skip_s + 1;
		int src_L = dst_L + 1;
		const struct nr_edge_weights *ue = &dw->up_edges[up_idx];
		int lh = f->level_h[dst_L], lw = f->level_w[dst_L], lc = f->level_c[dst_L];
		unsigned pixels = (unsigned)(lh * lw);

		next_cur = (cur == f->cur_a) ? f->cur_b : f->cur_a;
		int dst_raw = (lc == 32) ? f->raw_a : -1;
		if (record_upsample_merge(rc, ue, cur, f->enc_skips[skip_s], next_cur, dst_raw,
					  f->level_h[src_L], f->level_w[src_L], f->level_c[src_L],
					  lh, lw, lc))
			goto fail;
		cur = next_cur;

		/* First decoder block (`upsample`) + `regular` blocks */
		const int total_in_stage = 1 + topo->decoder[s].count;
		for (int i = 0; i < total_in_stage; i++) {
			int bidx = (i == 0) ? up_idx : topo->decoder[s].blocks[i - 1];
			const struct nr_block_weights *bw = &dw->blocks[bidx];
			next_cur = (cur == f->cur_a) ? f->cur_b : f->cur_a;
			if (lc == 32) {
				int ffn = sc4(rc, "ffn", (uint64_t)pixels * 32u);
				int sk_buf = (i == 0) ? f->raw_a : cur;
				int sk_half = (i == 0) ? 0 : 1;
				if (record_ffn(rc, bw, cur, sk_buf, sk_half, ffn, pixels, 0)) goto fail;
				if (record_window_block_attn(rc, bw, ffn, 0, next_cur, lh, lw, 1, -1, -1))
					goto fail;
			} else {
				int ffn = sc2(rc, "ffn", (uint64_t)pixels * (unsigned)lc);
				if (record_ffn(rc, bw, cur, cur, 1, ffn, pixels, 1)) goto fail;
				if (record_window_block_attn(rc, bw, ffn, 1, next_cur, lh, lw, 1, -1, -1))
					goto fail;
			}
			cur = next_cur;
		}
	}

	/* 8. Final merge + head block (block 70/30 at level 0: H x W x 32 -> head4 or head). */
	{
		const struct nr_block_weights *hb = &dw->blocks[topo->head];
		int ffn = sc4(rc, "ffn", (uint64_t)(H * W) * 32u);
		int target_head = rt->compact_head ? f->head4 : f->head;
		if (rt->fuse_merge_ffn && rt->fuse_ffn && ((unsigned)(H * W) % 16u == 0u)) {
			if (nr_rt_ensure_ffn(rt, err, err_cap) != 0) goto fail;
			touch_ids(rc, cur, f->skip0, dw->merge_sincos.id, hb->expand.id, hb->branch.id,
				  hb->ffn_cos.id);
			touch_ids(rc, ffn, -1, -1, -1, -1, -1);
			if (xmx_rec_ffn_merge(cur, f->skip0, dw->merge_sincos.id,
					      hb->expand.id, hb->branch.id, ffn, hb->ffn_cos.id,
					      (unsigned)H, (unsigned)W, (unsigned)f->level_w[1], 0u) != 0) {
				set_err(err, err_cap, "xmx_rec_ffn_merge: %s", xmx_error());
				goto fail;
			}
		} else {
			int merged_raw = sc4(rc, "transition.upsampled", (uint64_t)(H * W) * 32u);
			int merged_pub = sc2(rc, "transition.projected16", (uint64_t)(H * W) * 32u);
			if (rt->fuse_glue) {
				if (rec_unary2(rc, XMX_OP_UPSAMPLE_MERGE | 0x18000u,
					       cur, f->skip0, merged_raw, dw->merge_sincos.id, merged_pub,
					       (unsigned)(H * W * 32), 32u, 1.0f, 0,
					       (unsigned)W, (unsigned)f->level_w[1], 0, 0))
					goto fail;
			} else {
				int sc = sc4(rc, "transition.scaled", (uint64_t)(H * W) * 32u);
				if (rec_unary(rc, XMX_OP_UPSAMPLE2 | 0x8000u, cur, cur, sc, cur,
					      (unsigned)(H * W * 32), 32u, 1.0f, 0,
					      (unsigned)W, (unsigned)f->level_w[1], 0, 0))
					goto fail;
				if (rec_unary(rc, XMX_OP_SCALE_CHANNEL, sc, sc, sc, dw->merge_sin.id,
					      (unsigned)(H * W * 32), 32u, 1.0f, 0, 0, 0, 0, 0))
					goto fail;
				if (rec_unary(rc, XMX_OP_RESIDUAL | 0x10000u, sc, f->skip0, merged_raw,
					      dw->merge_cos.id, (unsigned)(H * W * 32), 32u, 1.0f,
					      0, 0, 0, 0, 0))
					goto fail;
				if (rec_unary(rc, XMX_OP_E4M3_HALF, merged_raw, merged_raw, merged_pub,
					      merged_raw, (unsigned)(H * W * 32), 0, 1.0f, 0, 0, 0, 0, 0))
					goto fail;
			}
			if (record_ffn(rc, hb, merged_pub, merged_raw, 0, ffn, (unsigned)(H * W), 0))
				goto fail;
		}
		if (record_window_block_attn(rc, hb, ffn, 0, target_head, H, W, 0, -1, dw->head.id))
			goto fail;
	}

	if (dry) {
		f->arena.discovering = 0;
		xmx_abort();
		return 0;
	}
	return 0;

fail:
	f->arena.discovering = 0;
	xmx_abort();
	return -1;
}

/* ---- ResidentFrame lifecycle ---- */

static int load_all_weights(struct nr_resident_frame *f, const struct nr_safetensors *st,
			    char *err, size_t err_cap)
{
	struct nr_device_weights *dw = &f->weights;
	const struct nr_topology *topo = &dw->topo;
	if (!nr_device_weights_block(dw, st, topo->stem, 1, NR_BLOCK_WINDOW, err, err_cap))
		return -1;
	for (int s = 0; s < 4; s++) {
		int heads = topo->encoder[s].heads;
		for (int i = 0; i < topo->encoder[s].count; i++) {
			if (!nr_device_weights_block(dw, st, topo->encoder[s].blocks[i],
						     heads, NR_BLOCK_WINDOW, err, err_cap))
				return -1;
		}
		int tidx = topo->encoder[s].transition;
		if (!nr_device_weights_block(dw, st, tidx, heads, NR_BLOCK_WINDOW, err, err_cap))
			return -1;
		if (!nr_device_weights_edge(dw, st, tidx, 0, err, err_cap))
			return -1;
	}
	for (int i = 0; i < topo->split_encoder_count; i++) {
		if (!nr_device_weights_block(dw, st, topo->split_encoder[i],
					     16, NR_BLOCK_SPLIT, err, err_cap))
			return -1;
	}
	for (int i = 0; i < NR_BOTTLENECK_DEPTH; i++) {
		if (!nr_device_weights_block(dw, st, topo->bottleneck[i],
					     32, NR_BLOCK_GLOBAL, err, err_cap))
			return -1;
	}
	for (int i = 0; i < topo->split_decoder_count; i++) {
		if (!nr_device_weights_block(dw, st, topo->split_decoder[i],
					     16, NR_BLOCK_SPLIT, err, err_cap))
			return -1;
	}
	for (int s = 0; s < 4; s++) {
		int u = topo->decoder[s].upsample;
		int heads = topo->decoder[s].heads;
		if (!nr_device_weights_edge(dw, st, u, 1, err, err_cap))
			return -1;
		if (!nr_device_weights_block(dw, st, u, heads, NR_BLOCK_WINDOW, err, err_cap))
			return -1;
		for (int i = 0; i < topo->decoder[s].count; i++) {
			if (!nr_device_weights_block(dw, st, topo->decoder[s].blocks[i],
						     heads, NR_BLOCK_WINDOW, err, err_cap))
				return -1;
		}
	}
	if (!nr_device_weights_block(dw, st, topo->head, 1, NR_BLOCK_WINDOW, err, err_cap))
		return -1;
	return 0;
}

/* The capabilities a frame's device weights are made under: the runtime's switches. */
static void frame_weight_caps(struct nr_weight_caps *caps, const struct nr_rt *rt)
{
	nr_weight_caps_from_runtime(caps, rt->fuse_branched_ffn);
	caps->e4m3_weights = rt->e4m3_weights;
	caps->weights_by_column = rt->weights_by_column;
}

/* `moved`: device weights made before, under this runtime's capabilities, which the frame takes
 * over in place of an upload of its own (nr_resident_frame_resize); freed here if the frame
 * cannot be made. */
static int frame_init(struct nr_resident_frame *f, struct nr_rt *rt,
		      const struct nr_safetensors *st, int height, int width,
		      int device_image_io, struct nr_device_weights *moved,
		      char *err, size_t err_cap)
{
	if (!f || !rt || !st || height <= 0 || width <= 0 || height % 16 != 0 || width % 16 != 0) {
		set_err(err, err_cap, "invalid ResidentFrame dimensions (%dx%d)", width, height);
		if (moved) nr_device_weights_free(moved);
		return -1;
	}
	memset(f, 0, sizeof *f);
	f->rt = rt;
	f->height = height;
	f->width = width;
	f->device_image_io = device_image_io ? 1 : 0;
	f->features = f->features16 = f->head = f->head4 = -1;
	f->skip0 = f->split_skip = f->cur_a = f->cur_b = f->raw_a = f->pub_a = -1;
	for (int i = 0; i < 4; i++) f->enc_skips[i] = -1;
	f->captured_graph = -1;
	arena_init(&f->arena, rt->use_scratch_arena);

	f->weights_uploaded = moved == NULL;
	if (moved) {
		f->weights = *moved;
	} else {
		struct nr_weight_caps caps;
		frame_weight_caps(&caps, rt);
		if (nr_device_weights_init(&f->weights, st, &caps, err, err_cap) != 0) goto fail;
		if (load_all_weights(f, st, err, err_cap) != 0) goto fail;
	}

	/* Compute level extents */
	int h = height, w = width;
	for (int L = 0; L < 5; L++) {
		f->level_h[L] = h >> L;
		f->level_w[L] = w >> L;
		f->level_c[L] = (L <= 1) ? 32 : (32 << (L - 1));
	}
	int ph4 = ((f->level_h[4] + 7) / 8) * 8;
	int pw4 = ((f->level_w[4] + 7) / 8) * 8;
	f->level_h[5] = ph4 / 2;
	f->level_w[5] = pw4 / 2;
	f->level_c[5] = 512;
	int ph5 = ((f->level_h[5] + 7) / 8) * 8;
	int pw5 = ((f->level_w[5] + 7) / 8) * 8;
	f->level_h[6] = ph5 / 2;
	f->level_w[6] = pw5 / 2;
	f->level_c[6] = 1024;

	int io_write = f->device_image_io ? XMX_BUF_DEVICE : XMX_BUF_HOST_WRITE;
	int io_read = f->device_image_io ? XMX_BUF_DEVICE : XMX_BUF_HOST_READ;
	f->features = xmx_buf_create_kind((uint64_t)height * width * 16u * 4u, io_write);
	f->features16 = xmx_buf_create_kind((uint64_t)height * width * 16u * 2u, io_write);
	f->head = xmx_buf_create_kind((uint64_t)height * width * 16u * 4u, io_read);
	f->head4 = xmx_buf_create_kind((uint64_t)height * width * 4u * 4u, io_read);
	f->skip0 = xmx_buf_create_kind((uint64_t)height * width * 32u * 2u, XMX_BUF_GRAPH);

	uint64_t max_elems = (uint64_t)height * width * 32u;
	for (int L = 1; L < 7; L++) {
		uint64_t e = (uint64_t)f->level_h[L] * f->level_w[L] * f->level_c[L];
		if (e > max_elems) max_elems = e;
	}
	for (int s = 0; s < 4; s++) {
		uint64_t se = (uint64_t)f->level_h[s + 1] * f->level_w[s + 1] * f->level_c[s + 1];
		f->enc_skips[s] = xmx_buf_create_kind(se * 2u, XMX_BUF_GRAPH);
	}
	f->split_skip = xmx_buf_create_kind((uint64_t)f->level_h[5] * f->level_w[5] * 512u * 2u,
					    XMX_BUF_GRAPH);
	f->cur_a = xmx_buf_create_kind(max_elems * 2u, XMX_BUF_GRAPH);
	f->cur_b = xmx_buf_create_kind(max_elems * 2u, XMX_BUF_GRAPH);
	f->raw_a = xmx_buf_create_kind(max_elems * 4u, XMX_BUF_GRAPH);
	f->pub_a = xmx_buf_create_kind(max_elems * 2u, XMX_BUF_GRAPH);

	if (f->features < 0 || f->features16 < 0 || f->head < 0 || f->head4 < 0 ||
	    f->skip0 < 0 || f->enc_skips[0] < 0 || f->enc_skips[1] < 0 ||
	    f->enc_skips[2] < 0 || f->enc_skips[3] < 0 || f->split_skip < 0 ||
	    f->cur_a < 0 || f->cur_b < 0 || f->raw_a < 0 || f->pub_a < 0) {
		set_err(err, err_cap, "frame buffer allocation failed: %s", xmx_error());
		goto fail;
	}

	if (f->arena.enabled) {
		if (record_whole_frame(f, 1, err, err_cap) != 0) goto fail;
		if (arena_seal(&f->arena, err, err_cap) != 0) goto fail;
		f->arena_key = nr_rt_scratch_key(rt);
	}
	return 0;

fail:
	nr_resident_frame_free(f);
	return -1;
}

int nr_resident_frame_init(struct nr_resident_frame *f, struct nr_rt *rt,
			   const struct nr_safetensors *st, int height, int width,
			   int device_image_io, char *err, size_t err_cap)
{
	return frame_init(f, rt, st, height, width, device_image_io, NULL, err, err_cap);
}

static void frame_release(struct nr_resident_frame *f);

int nr_resident_frame_resize(struct nr_resident_frame *f, struct nr_rt *rt,
			     const struct nr_safetensors *st, int height, int width,
			     int device_image_io, char *err, size_t err_cap)
{
	if (!f) return frame_init(f, rt, st, height, width, device_image_io, NULL, err, err_cap);
	struct nr_weight_caps caps;
	frame_weight_caps(&caps, rt);
	if (f->rt != rt || memcmp(&caps, &f->weights.caps, sizeof caps) != 0) {
		nr_resident_frame_free(f);
		return frame_init(f, rt, st, height, width, device_image_io, NULL, err, err_cap);
	}
	struct nr_device_weights kept = f->weights;
	frame_release(f);
	return frame_init(f, rt, st, height, width, device_image_io, &kept, err, err_cap);
}

int nr_resident_frame_input_buf(const struct nr_resident_frame *f)
{
	return f->rt->input_fp16 ? f->features16 : f->features;
}

int nr_resident_frame_head_buf(const struct nr_resident_frame *f)
{
	return f->rt->compact_head ? f->head4 : f->head;
}

int nr_resident_frame_capture(struct nr_resident_frame *f, char *err, size_t err_cap)
{
	if (!f || !f->rt) {
		set_err(err, err_cap, "uninitialized ResidentFrame");
		return -1;
	}
	uint64_t key = nr_rt_graph_key(f->rt);
	uint64_t skey = nr_rt_scratch_key(f->rt);
	if (f->captured_graph >= 0 && f->captured_key == key)
		return f->captured_graph;
	if (f->captured_graph >= 0) {
		xmx_graph_destroy(f->captured_graph);
		f->captured_graph = -1;
	}
	if (f->arena.enabled && (!f->arena.sealed || f->arena_key != skey)) {
		arena_free(&f->arena);
		arena_init(&f->arena, 1);
		if (record_whole_frame(f, 1, err, err_cap) != 0) return -1;
		if (arena_seal(&f->arena, err, err_cap) != 0) return -1;
		f->arena_key = skey;
	}
	if (record_whole_frame(f, 0, err, err_cap) != 0) return -1;
	int gid = xmx_graph_capture();
	if (gid < 0) {
		set_err(err, err_cap, "xmx_graph_capture: %s", xmx_error());
		return -1;
	}
	f->captured_graph = gid;
	f->captured_key = key;
	return gid;
}

int nr_resident_frame_run(struct nr_resident_frame *f, const void *features_host,
			  void *head_host, int *out_passes, char *err, size_t err_cap)
{
	if (!f || !f->rt || (!f->device_image_io && (!features_host || !head_host))) {
		set_err(err, err_cap, "invalid ResidentFrame run args");
		return -1;
	}
	if (features_host) {
		int in_buf = nr_resident_frame_input_buf(f);
		uint64_t in_bytes = (uint64_t)f->height * f->width * 16u * (f->rt->input_fp16 ? 2u : 4u);
		if (xmx_buf_upload(in_buf, features_host, 0, in_bytes) != 0) {
			set_err(err, err_cap, "xmx_buf_upload(features): %s", xmx_error());
			return -1;
		}
	}

	int passes = 0;
	if (f->rt->frame_mode == NR_FRAME_SINGLE) {
		if (record_whole_frame(f, 0, err, err_cap) != 0) return -1;
		passes = xmx_submit();
		if (passes < 0) {
			set_err(err, err_cap, "xmx_submit: %s", xmx_error());
			return -1;
		}
	} else {
		int gid = nr_resident_frame_capture(f, err, err_cap);
		if (gid < 0) return -1;
		passes = xmx_graph_run(gid);
		if (passes < 0) {
			set_err(err, err_cap, "xmx_graph_run: %s", xmx_error());
			return -1;
		}
	}
	f->last_passes = passes;
	if (out_passes) *out_passes = passes;

	if (head_host) {
		int head_buf = nr_resident_frame_head_buf(f);
		int cols = f->rt->compact_head ? 4 : 16;
		uint64_t out_bytes = (uint64_t)f->height * f->width * (uint64_t)cols * 4u;
		if (xmx_buf_download(head_buf, head_host, 0, out_bytes) != 0) {
			set_err(err, err_cap, "xmx_buf_download(head): %s", xmx_error());
			return -1;
		}
	}
	return 0;
}

static void destroy_buf(int *id)
{
	if (*id >= 0) {
		xmx_buf_destroy(*id);
		*id = -1;
	}
}

/* Everything of a frame but its device weights. */
static void frame_release(struct nr_resident_frame *f)
{
	if (f->captured_graph >= 0) {
		xmx_graph_destroy(f->captured_graph);
		f->captured_graph = -1;
	}
	arena_free(&f->arena);
	destroy_buf(&f->features);
	destroy_buf(&f->features16);
	destroy_buf(&f->head);
	destroy_buf(&f->head4);
	destroy_buf(&f->skip0);
	for (int i = 0; i < 4; i++) destroy_buf(&f->enc_skips[i]);
	destroy_buf(&f->split_skip);
	destroy_buf(&f->cur_a);
	destroy_buf(&f->cur_b);
	destroy_buf(&f->raw_a);
	destroy_buf(&f->pub_a);
}

void nr_resident_frame_free(struct nr_resident_frame *f)
{
	if (!f) return;
	frame_release(f);
	nr_device_weights_free(&f->weights);
}
