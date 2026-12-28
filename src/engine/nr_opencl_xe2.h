/*
 * nr_opencl_xe2.h — Optional Intel Xe2 OpenCL 3.0 backend (2D-Block-IO + SG16 DPAS)
 * for libxmx. Opt-in via XMX_OPENCL=1 (bit-exact E4M3) or XMX_OPENCL=fast (close to it and faster).
 *
 * Loads libOpenCL.so.1 (Linux) or OpenCL.dll (Windows) dynamically at runtime with no
 * build-time OpenCL SDK dependency. Uses zero-copy Vulkan external memory import
 * (DMA-BUF on Linux, OPAQUE_WIN32 NT/KMT handles on Windows) with automatic mapped
 * shadow fallback when external memory import is unavailable.
 */
#ifndef NR_OPENCL_XE2_H
#define NR_OPENCL_XE2_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__linux__) || defined(_WIN32)

int nr_cl_init(void);
int nr_cl_active(void);
int nr_cl_fast(void);
/* External memory import mode: 0 = none (shadow fallback), 1 = primary (DMA-BUF / Win32 NT),
 * 2 = secondary (Win32 KMT). */
int nr_cl_has_ext_mem(void);
const char *nr_cl_error(void);

int nr_cl_buf_create(uint64_t bytes);
#ifdef _WIN32
int nr_cl_buf_import_win32(void *handle, uint64_t bytes);
#else
int nr_cl_buf_import_fd(int fd, uint64_t bytes);
#endif
void nr_cl_buf_destroy(int cl_buf);
int nr_cl_buf_zero(int cl_buf, uint64_t bytes);
int nr_cl_buf_upload(int cl_buf, const void *src, uint64_t off, uint64_t bytes);
int nr_cl_buf_download(int cl_buf, void *dst, uint64_t off, uint64_t bytes);
int nr_cl_repack_e4m3_to_vnni(int cl_buf, uint32_t K, uint32_t N);

int nr_cl_rec_begin(void);
void nr_cl_rec_abort(void);
int nr_cl_graph_capture(int *out_passes);
int nr_cl_graph_run(int cl_graph);
int nr_cl_submit(int *out_passes);
void nr_cl_graph_destroy(int cl_graph);

int nr_cl_rec_copy(int src, int dst, uint64_t src_off, uint64_t dst_off, uint64_t bytes);
int nr_cl_rec_gemm(int a, int b, int c, int b_e4m3,
		   unsigned M, unsigned N, unsigned K, unsigned batch,
		   unsigned sa, unsigned sb, unsigned sc, unsigned bt,
		   unsigned lda, unsigned ldb, unsigned ldc,
		   unsigned oa, unsigned ob, unsigned oc);
int nr_cl_rec_gemm_residual(int a, int b, int c, int skip, int cos_buf, int b_e4m3,
			    unsigned M, unsigned N, unsigned K, unsigned flags);
int nr_cl_rec_gemm_window_residual(int a, int b, int c, int skip, int cos_buf, int b_e4m3,
				   unsigned M, unsigned N, unsigned K, unsigned flags,
				   unsigned height, unsigned width, unsigned across, unsigned pad);
int nr_cl_rec_gemm_qkv(int a, int w, int q, int k, int v, int scale, int w_e4m3,
		       unsigned M, unsigned channels, unsigned heads, unsigned tokens, unsigned vit);
int nr_cl_rec_gemm_qkv_window(int img, int w, int q, int k, int v, int scale, int w_e4m3,
			      unsigned M, unsigned channels, unsigned heads,
			      unsigned width, unsigned height, unsigned across, unsigned pad,
			      unsigned image_mode);
int nr_cl_rec_gemm_dual(int a, int b, int c, int half_copy, unsigned M, unsigned N, unsigned K);
int nr_cl_rec_unary(unsigned flags, int a, int b, int c, int d, int second,
		    unsigned n, unsigned channels, float p0, unsigned batch,
		    unsigned sa, unsigned sb, unsigned sc, unsigned k);
int nr_cl_rec_window_attention(int q, int k, int v, int bias, int out,
			       unsigned batches, unsigned heads, unsigned merged);
int nr_cl_rec_window_block(int image, int qkv, int proj, int target, int bias,
			   int cos_buf, int scale, int pooled,
			   unsigned windows, unsigned height, unsigned width,
			   unsigned across, unsigned pad, unsigned flags);
int nr_cl_rec_global_attention(int q, int k, int v, int merged,
			       unsigned rows, unsigned tokens, unsigned heads);
int nr_cl_rec_ffn(int a, int expand, int proj, int out, int skip, int cos_buf,
		  unsigned M, unsigned cin, unsigned hidden, unsigned groups, unsigned flags);
int nr_cl_rec_ffn_merge(int src, int skip, int sincos, int expand, int proj, int out, int cos_buf,
			unsigned height, unsigned width, unsigned src_width, unsigned flags);
int nr_cl_rec_ffn_stem(int features, int adapter, int expand, int proj, int out, int cos_buf,
		       unsigned M, unsigned flags);

#else /* !__linux__ && !_WIN32 */

static inline int nr_cl_init(void) { return 0; }
static inline int nr_cl_active(void) { return 0; }
static inline int nr_cl_fast(void) { return 0; }
static inline int nr_cl_has_ext_mem(void) { return 0; }
static inline const char *nr_cl_error(void) { return "OpenCL Xe2 backend unsupported on this OS"; }
static inline int nr_cl_buf_create(uint64_t bytes) { (void)bytes; return -1; }
static inline int nr_cl_buf_import_fd(int fd, uint64_t bytes) { (void)fd; (void)bytes; return -1; }
static inline void nr_cl_buf_destroy(int cl_buf) { (void)cl_buf; }
static inline int nr_cl_buf_zero(int cl_buf, uint64_t bytes) { (void)cl_buf; (void)bytes; return -1; }
static inline int nr_cl_buf_upload(int cl_buf, const void *src, uint64_t off, uint64_t bytes)
{ (void)cl_buf; (void)src; (void)off; (void)bytes; return -1; }
static inline int nr_cl_buf_download(int cl_buf, void *dst, uint64_t off, uint64_t bytes)
{ (void)cl_buf; (void)dst; (void)off; (void)bytes; return -1; }
static inline int nr_cl_repack_e4m3_to_vnni(int cl_buf, uint32_t K, uint32_t N)
{ (void)cl_buf; (void)K; (void)N; return -1; }
static inline int nr_cl_rec_begin(void) { return -1; }
static inline void nr_cl_rec_abort(void) {}
static inline int nr_cl_graph_capture(int *out_passes) { (void)out_passes; return -1; }
static inline int nr_cl_graph_run(int cl_graph) { (void)cl_graph; return -1; }
static inline int nr_cl_submit(int *out_passes) { (void)out_passes; return -1; }
static inline void nr_cl_graph_destroy(int cl_graph) { (void)cl_graph; }
static inline int nr_cl_rec_copy(int s, int d, uint64_t so, uint64_t doff, uint64_t b)
{ (void)s; (void)d; (void)so; (void)doff; (void)b; return -1; }
static inline int nr_cl_rec_gemm(int a, int b, int c, int be, unsigned M, unsigned N, unsigned K,
	unsigned batch, unsigned sa, unsigned sb, unsigned sc, unsigned bt,
	unsigned lda, unsigned ldb, unsigned ldc, unsigned oa, unsigned ob, unsigned oc)
{ (void)a;(void)b;(void)c;(void)be;(void)M;(void)N;(void)K;(void)batch;(void)sa;(void)sb;(void)sc;
  (void)bt;(void)lda;(void)ldb;(void)ldc;(void)oa;(void)ob;(void)oc; return -1; }
static inline int nr_cl_rec_gemm_residual(int a, int b, int c, int sk, int co, int be,
	unsigned M, unsigned N, unsigned K, unsigned fl)
{ (void)a;(void)b;(void)c;(void)sk;(void)co;(void)be;(void)M;(void)N;(void)K;(void)fl; return -1; }
static inline int nr_cl_rec_gemm_window_residual(int a, int b, int c, int sk, int co, int be,
	unsigned M, unsigned N, unsigned K, unsigned fl, unsigned h, unsigned w, unsigned ac, unsigned p)
{ (void)a;(void)b;(void)c;(void)sk;(void)co;(void)be;(void)M;(void)N;(void)K;(void)fl;(void)h;(void)w;(void)ac;(void)p; return -1; }
static inline int nr_cl_rec_gemm_qkv(int a, int w, int q, int k, int v, int sc, int we,
	unsigned M, unsigned ch, unsigned hd, unsigned tok, unsigned vit)
{ (void)a;(void)w;(void)q;(void)k;(void)v;(void)sc;(void)we;(void)M;(void)ch;(void)hd;(void)tok;(void)vit; return -1; }
static inline int nr_cl_rec_gemm_qkv_window(int img, int w, int q, int k, int v, int sc, int we,
	unsigned M, unsigned ch, unsigned hd, unsigned wd, unsigned ht, unsigned ac, unsigned p, unsigned im)
{ (void)img;(void)w;(void)q;(void)k;(void)v;(void)sc;(void)we;(void)M;(void)ch;(void)hd;(void)wd;(void)ht;(void)ac;(void)p;(void)im; return -1; }
static inline int nr_cl_rec_gemm_dual(int a, int b, int c, int hc, unsigned M, unsigned N, unsigned K)
{ (void)a;(void)b;(void)c;(void)hc;(void)M;(void)N;(void)K; return -1; }
static inline int nr_cl_rec_unary(unsigned fl, int a, int b, int c, int d, int s2,
	unsigned n, unsigned ch, float p0, unsigned ba, unsigned sa, unsigned sb, unsigned sc, unsigned k)
{ (void)fl;(void)a;(void)b;(void)c;(void)d;(void)s2;(void)n;(void)ch;(void)p0;(void)ba;(void)sa;(void)sb;(void)sc;(void)k; return -1; }
static inline int nr_cl_rec_window_attention(int q, int k, int v, int bi, int o,
	unsigned ba, unsigned hd, unsigned mg)
{ (void)q;(void)k;(void)v;(void)bi;(void)o;(void)ba;(void)hd;(void)mg; return -1; }
static inline int nr_cl_rec_window_block(int im, int qkv, int pr, int tg, int bi, int co, int sc, int pl,
	unsigned wn, unsigned h, unsigned w, unsigned ac, unsigned p, unsigned fl)
{ (void)im;(void)qkv;(void)pr;(void)tg;(void)bi;(void)co;(void)sc;(void)pl;(void)wn;(void)h;(void)w;(void)ac;(void)p;(void)fl; return -1; }
static inline int nr_cl_rec_global_attention(int q, int k, int v, int mg, unsigned r, unsigned t, unsigned h)
{ (void)q;(void)k;(void)v;(void)mg;(void)r;(void)t;(void)h; return -1; }
static inline int nr_cl_rec_ffn(int a, int ex, int pr, int o, int sk, int co,
	unsigned M, unsigned ci, unsigned hi, unsigned gr, unsigned fl)
{ (void)a;(void)ex;(void)pr;(void)o;(void)sk;(void)co;(void)M;(void)ci;(void)hi;(void)gr;(void)fl; return -1; }
static inline int nr_cl_rec_ffn_merge(int s, int sk, int sc, int ex, int pr, int o, int co,
	unsigned h, unsigned w, unsigned sw, unsigned fl)
{ (void)s;(void)sk;(void)sc;(void)ex;(void)pr;(void)o;(void)co;(void)h;(void)w;(void)sw;(void)fl; return -1; }
static inline int nr_cl_rec_ffn_stem(int f, int ad, int ex, int pr, int o, int co, unsigned M, unsigned fl)
{ (void)f;(void)ad;(void)ex;(void)pr;(void)o;(void)co;(void)M;(void)fl; return -1; }

#endif /* __linux__ */

#ifdef __cplusplus
}
#endif

#endif /* NR_OPENCL_XE2_H */
