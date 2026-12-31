/*
 * xmx.h — declarations for libxmx's exported Vulkan compute runtime API.
 * Matches src/gpu/libxmx.c and src/gpu/xmxres.py.
 */
#ifndef NR_XMX_H
#define NR_XMX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Buffer memory placement kinds (xmxres.GRAPH / HOST_READ / HOST_WRITE / DEVICE). */
enum {
	XMX_BUF_GRAPH = 0,
	XMX_BUF_HOST_READ = 1,
	XMX_BUF_HOST_WRITE = 2,
	XMX_BUF_DEVICE = 3
};

/* Unary pass kinds (xmxres.py). */
enum {
	XMX_OP_E4M3 = 0,
	XMX_OP_GATE = 1,
	XMX_OP_HALF = 2,
	XMX_OP_TO_HALF = 3,
	XMX_OP_SCALE = 4,
	XMX_OP_RESIDUAL = 5,
	XMX_OP_FROM_HALF = 6,
	XMX_OP_PARTITION = 7,
	XMX_OP_REVERSE = 8,
	XMX_OP_ADD_BIAS = 9,
	XMX_OP_SPLIT_HEADS = 10,
	XMX_OP_MERGE_HEADS = 11,
	XMX_OP_POOL2 = 12,
	XMX_OP_UPSAMPLE2 = 13,
	XMX_OP_SCALE_CHANNEL = 14,
	XMX_OP_ADD = 15,
	XMX_OP_PAD_END = 16,
	XMX_OP_GATE_E4M3_HALF = 17,
	XMX_OP_E4M3_HALF = 18,
	XMX_OP_GATE_HALF = 19,
	XMX_OP_UPSAMPLE_MERGE = 20,
	XMX_OP_UPSAMPLE_ADD = 21,
	XMX_OP_POOL2_SKIP = 22
};

/* Row pass kinds (xmxres.py). */
enum {
	XMX_ROW_COSINE_PUBLISH = 0,
	XMX_ROW_SOFTMAX = 1,
	XMX_ROW_VIT_SOFTMAX = 6
};

/* GEMM epilogues (xmxres.py). */
enum {
	XMX_EPI_NONE = 0,
	XMX_EPI_E4M3 = 1,
	XMX_EPI_GATE = 2,
	XMX_EPI_GATE_E4M3 = 3,
	XMX_EPI_HALF = 4
};

#define XMX_INTEL_WINDOWS_DRIVER 5

struct xmx_frame_args {
	int first, pre[2], post[2], net;
	int a, b, wait, signal;
	unsigned long long wait_value, signal_value, stamp_offset;
	unsigned stamp_bytes;
	unsigned char stamp[64];
	int region, cut, nonfinite, change;
	unsigned cut_count, change_count;
	unsigned long long cut_elements, change_elements;
	double cut_limit;
	int temporal, history_frames, game_reset;
	int follow, share;
	unsigned share_count;
	unsigned long long share_elements;
};

struct xmx_frame_result {
	int status;
	int history, change_exact;
	int stage;
	double cut, change;
	double stamps[4];
	double first_ms, second_ms;
};

struct xmx_serve_args {
	struct xmx_frame_args frame;
	int first[2][2];
	int pre[2][2], post[2][2];
	int cut_words, parity, history_frames;
	unsigned char request[144];
	unsigned pid;
	void *process;
	const void *settings[2];
	long long stamps[2];
	const void *name;
	unsigned backlog, buffer_size;
	void *listening;
	void *log;
	char head[128], middle[192], newline[4];
	void *others[2];
	int d3d12, motion_session, resets;
	int follow, share_words;
	unsigned long long value, answered;
	int reason;
	unsigned got;
	unsigned char bytes[144];
	void *connection;
	unsigned served, error;
	struct xmx_frame_result result;
	double last_total_ms, last_prep_ms;
};

/* Diagnostics & device properties */
const char *xmx_error(void);
int xmx_device_lost(void);
const char *xmx_memory(void);
const char *xmx_device(void);
int xmx_init(const char *spv_path);
int xmx_driver(void);
int xmx_low_latency(void);
int xmx_discrete(void);
int xmx_preserve16(void);
int xmx_half_by_cast(void);
int xmx_staged_walk_y(void);
int xmx_e4m3_weights(void);
int xmx_weights_by_column(void);
int xmx_prefer_tiled(void);
int xmx_opencl_mode(void);
int xmx_opencl_image(void);
int xmx_log_to(const char *path);   /* the library's messages into a file (Windows) */
int xmx_shape_unoffered(void);
int xmx_prefer_tiled_set(unsigned on);
int xmx_fused_by_column(void);
int xmx_e4m3_magic(void);
int xmx_staged_window_packed(void);
int xmx_vec4_stores(void);
int xmx_staged_wide(void);
int xmx_has_int16(void);
int xmx_window_layout_ok(void);
int xmx_window_in_regs(void);
int xmx_window_bits16(void);
int xmx_window_slm_mode(void);
int xmx_ffn_in_regs(void);
int xmx_ffn_stem_reload(void);
int xmx_ffn_direct_epi(void);
int xmx_image_divide_f64(void);

/* Resident runtime initialization & specialization */
int xmx_res_init(const char *gemm_spv, const char *unary_spv, const char *row_spv,
		 const char *history_spv, const char *tiled_spv, const char *staged_spv);
int xmx_staged32_init(const char *shallow, const char *deep);
int xmx_staged_wide_init(const char *path);
int xmx_rows_init(const char *path);
int xmx_window_init(const char *path, unsigned merged);
int xmx_window_block_init(const char *path);
int xmx_window_block_wide_init(const char *path64, const char *path128);
int xmx_window_block_wide_ok(void);
int xmx_global_attention_init(const char *path);
int xmx_ffn_init(const char *path);
int xmx_image_pipeline_init(const char *path);

int xmx_staged_partial(unsigned on);
int xmx_staged32(unsigned on);
unsigned xmx_staged32_calls(void);
unsigned xmx_staged_calls(void);
int xmx_specialize(unsigned mask);
unsigned xmx_specialized_count(void);
unsigned xmx_specialization(void);

/* Buffers */
int xmx_buf_create_kind(unsigned long long bytes, int kind);
int xmx_buf_create(unsigned long long bytes);
int xmx_buf_mark_e4m3(int id);
int xmx_buf_mark_by_column(int id);
int xmx_buf_host_visible(int id);
int xmx_staging_mode(void);
int xmx_buf_zero(int id);
int xmx_buf_upload(int id, const void *src, unsigned long long offset, unsigned long long bytes);
int xmx_buf_download(int id, void *dst, unsigned long long offset, unsigned long long bytes);
unsigned long long xmx_buf_total_bytes(void);
void *xmx_buf_ptr(int id);
unsigned long long xmx_buf_bytes(int id);
unsigned long long xmx_buf_address(int id);
unsigned long long xmx_buf_generation(int id);
int xmx_buf_destroy(int id);

/* Recording & submission */
int xmx_begin(void);
int xmx_abort(void);
int xmx_sync(int on);
int xmx_submit(void);
int xmx_graph_capture(void);
int xmx_graph_run(int id);
int xmx_graph_destroy(int id);

int xmx_rec_copy(int source, int target, unsigned long long bytes,
		 unsigned long long source_offset, unsigned long long target_offset);
int xmx_rec_image_pipeline(int id, const void *push, unsigned bytes,
			   unsigned gx, unsigned gy, unsigned gz);
int xmx_rec_gemm(int a, int b, int c, unsigned M, unsigned N, unsigned K, unsigned batch,
		 unsigned sa, unsigned sb, unsigned sc, unsigned bt,
		 unsigned lda, unsigned ldb, unsigned ldc,
		 unsigned oa, unsigned ob, unsigned oc);
int xmx_rec_gemm_residual(int a, int b, int c, int skip, int cosine,
			  unsigned M, unsigned N, unsigned K, unsigned flags);
int xmx_rec_gemm_window_residual(int a, int b, int c, int skip, int cosine,
				 unsigned M, unsigned N, unsigned K, unsigned flags,
				 unsigned height, unsigned width, unsigned across, unsigned pad);
int xmx_rec_gemm_window_residual_pool(int a, int b, int skip_out, int skip, int cosine,
				      int pooled, unsigned M, unsigned N, unsigned K,
				      unsigned flags, unsigned height, unsigned width,
				      unsigned across, unsigned pad);
int xmx_rec_gemm_qkv(int a, int weight, int q, int k, int v, int scale,
		     unsigned M, unsigned channels, unsigned heads, unsigned tokens, unsigned vit);
int xmx_rec_gemm_qkv_window(int image, int weight, int q, int k, int v, int scale,
			    unsigned M, unsigned channels, unsigned heads, unsigned tokens,
			    unsigned width, unsigned height, unsigned across, unsigned pad,
			    unsigned image_mode);
int xmx_rec_gemm_dual(int a, int b, int c, int half_copy, unsigned M, unsigned N, unsigned K);
int xmx_rec_unary(unsigned kind, int a, int b, int c, int d, unsigned n, unsigned channels,
		  float p0, unsigned batch, unsigned sa, unsigned sb, unsigned sc, unsigned k);
int xmx_rec_unary2(unsigned kind, int a, int b, int c, int d, int second, unsigned n,
		   unsigned channels, float p0, unsigned batch, unsigned sa, unsigned sb,
		   unsigned sc, unsigned k);
int xmx_rec_row(unsigned kind, int a, int b, int c, int d, unsigned rows, unsigned width,
		unsigned heads, unsigned scaled, unsigned stride, float cap);
int xmx_rec_window_attention(int q, int k, int v, int bias, int out,
			     unsigned batches, unsigned heads, unsigned merged);
int xmx_rec_window_block(int image, int qkv, int projection, int target, int bias,
			 int cosine, int scale, int pooled, unsigned windows, unsigned height,
			 unsigned width, unsigned across, unsigned pad, unsigned flags);
int xmx_rec_window_block_wide(int image, int qkv, int projection, int target, int bias,
			      int cosine, int scale, unsigned heads, unsigned windows,
			      unsigned height, unsigned width, unsigned across, unsigned pad,
			      unsigned flags);
int xmx_rec_global_attention(int q, int k, int v, int merged, unsigned rows,
			     unsigned tokens, unsigned heads);
int xmx_rec_ffn(int a, int expand, int projection, int out, int skip, int cosine,
		unsigned M, unsigned cin, unsigned hidden, unsigned groups, unsigned flags);
int xmx_rec_ffn_merge(int source, int skip, int sincos, int expand, int projection, int out,
		      int cosine, unsigned height, unsigned width, unsigned source_width,
		      unsigned flags);
int xmx_rec_ffn_stem(int features, int adapter, int expand, int projection, int out,
		     int cosine, unsigned M, unsigned flags);
int xmx_rec_history(int history, int motion, int out, unsigned pixels, unsigned channels,
		    unsigned height, unsigned width, unsigned absolute);

/* Profiling */
int xmx_profile(int on);
void xmx_profile_reset(void);
unsigned xmx_profile_each_count(void);
double xmx_profile_each_ms(unsigned i);
unsigned xmx_profile_each_kind(unsigned i);
double xmx_profile_ms(unsigned kind);
unsigned xmx_profile_count(unsigned kind);

/* External memory / semaphores / joined frame & serve loop */
int xmx_external_available(void);
int xmx_device_ids(void *output);
int xmx_device_luid(void *output);
int xmx_buf_import_win32(unsigned pid, unsigned long long handle,
			 unsigned long long bytes, unsigned long long allocation_size,
			 unsigned memory_type);
int xmx_buf_import_d3d12(unsigned pid, unsigned long long handle, unsigned long long bytes);
int xmx_sem_import_win32(unsigned pid, unsigned long long handle);
/* Linux: a Vulkan client's OPAQUE_FD exports, by the descriptors that came over the daemon's socket;
 * each descriptor is libxmx's from the call on, kept by the import or closed. */
int xmx_buf_import_fd(int fd, unsigned long long bytes, unsigned long long allocation_size,
		      unsigned memory_type);
int xmx_sem_import_fd(int fd);
int xmx_sem_import_d3d12(unsigned pid, unsigned long long handle);
int xmx_sem_destroy(int id);
int xmx_sem_wait(int fence, unsigned long long value, unsigned long long timeout_ns);
int xmx_sem_value(int fence, unsigned long long *value);
int xmx_external_acquire(int a, int b, int ready);
int xmx_external_release(int a, int b, int done);
int xmx_external_acquire_at(int a, int b, int fence, unsigned long long value);
int xmx_external_release_at(int a, int b, int fence, unsigned long long value,
			    unsigned long long stamp_offset, const char *stamp, unsigned stamp_bytes);
int xmx_sem_pass(int fence, unsigned long long wait, unsigned long long signal);

int xmx_batch_cut(void);
int xmx_batch_graph(int id);
int xmx_batch_submit(int wait, unsigned long long wait_value, int signal, unsigned long long signal_value);
int xmx_rec_external(int a, int b, int release, unsigned long long stamp_offset, const void *stamp,
		     unsigned stamp_bytes);
int xmx_rec_timestamp(int slot);
int xmx_timestamps(double *out, int count);

int xmx_frame_sizes(void);
int xmx_frame_second(const struct xmx_frame_args *f, int history, struct xmx_frame_result *out);
int xmx_frame_run(const struct xmx_frame_args *f, struct xmx_frame_result *out);

int xmx_serve_sizes(void);
int xmx_serve_frame(struct xmx_serve_args *s);
int xmx_serve(struct xmx_serve_args *s);

#ifdef __cplusplus
}
#endif

#endif /* NR_XMX_H */
