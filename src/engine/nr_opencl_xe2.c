/*
 * nr_opencl_xe2.c — Optional Intel Xe2 OpenCL 3.0 backend (2D-Block-IO + SG16 DPAS)
 * for libxmx. Opt-in via XMX_OPENCL=1 (bit-exact E4M3) or XMX_OPENCL=fast (close to it and faster; the
 * log line and NO_E4M3 keep the name it had while it left out all of the network's rounding).
 */
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#endif

#include "nr_opencl_xe2.h"

#if defined(__linux__) || defined(_WIN32)

#ifdef _WIN32
#include <windows.h>
#include <process.h>
#define CL_API_CALL __stdcall
#else
#define _GNU_SOURCE
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#define CL_API_CALL
#endif
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nr_opencl_xe2_src.h"
#include "nr_opencl_xe2_fast_src.h"
#include "nr_opencl_xe2_xve_src.h"
#include "nr_opencl_xe2_image_src.h"

/* Minimal OpenCL 3.0 ABI declarations (no build-time OpenCL headers required). */
typedef void *cl_platform_id;
typedef void *cl_device_id;
typedef void *cl_context;
typedef void *cl_command_queue;
typedef void *cl_mem;
typedef void *cl_program;
typedef void *cl_kernel;
typedef void *cl_event;
typedef int32_t cl_int;
typedef uint32_t cl_uint;
typedef uint64_t cl_ulong;
typedef uintptr_t cl_properties;

#define CL_SUCCESS 0
#define CL_DEVICE_TYPE_GPU (1ull << 2)
#define CL_MEM_READ_WRITE (1ull << 0)
#define CL_DEVICE_NAME 0x102B
#define CL_DEVICE_EXTENSIONS 0x1030
#define CL_DRIVER_VERSION 0x102D
#define CL_PROGRAM_BUILD_LOG 0x1183
#define CL_PROGRAM_BINARY_SIZES 0x1165
#define CL_PROGRAM_BINARIES 0x1166
#define CL_QUEUE_PROPERTIES 0x1093
#define CL_QUEUE_PROFILING_ENABLE (1ull << 1)
#define CL_QUEUE_PRIORITY_KHR 0x1096
#define CL_QUEUE_PRIORITY_HIGH_KHR (1u << 0)
#define CL_QUEUE_PRIORITY_MED_KHR  (1u << 1)
#define CL_QUEUE_PRIORITY_LOW_KHR  (1u << 2)
#define CL_PROFILING_COMMAND_QUEUED 0x1280
#define CL_PROFILING_COMMAND_SUBMIT 0x1281
#define CL_PROFILING_COMMAND_START 0x1282
#define CL_PROFILING_COMMAND_END 0x1283
#define CL_DEVICE_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR 0x204F
#define CL_MEM_DEVICE_HANDLE_LIST_KHR 0x2051
#define CL_MEM_DEVICE_HANDLE_LIST_END_KHR 0
#define CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_WIN32_KHR 0x2061
#define CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_WIN32_KMT_KHR 0x2062
#define CL_EXTERNAL_MEMORY_HANDLE_DMA_BUF_KHR 0x2067

typedef cl_int (CL_API_CALL *pfn_clGetPlatformIDs)(cl_uint, cl_platform_id *, cl_uint *);
typedef cl_int (CL_API_CALL *pfn_clGetDeviceIDs)(cl_platform_id, cl_ulong, cl_uint, cl_device_id *, cl_uint *);
typedef cl_int (CL_API_CALL *pfn_clGetDeviceInfo)(cl_device_id, cl_uint, size_t, void *, size_t *);
typedef cl_context (CL_API_CALL *pfn_clCreateContext)(const cl_properties *, cl_uint, const cl_device_id *,
						      void (CL_API_CALL *)(const char *, const void *, size_t, void *),
						      void *, cl_int *);
typedef cl_command_queue (CL_API_CALL *pfn_clCreateCommandQueueWithProperties)(cl_context, cl_device_id,
									       const cl_properties *, cl_int *);
typedef cl_program (CL_API_CALL *pfn_clCreateProgramWithSource)(cl_context, cl_uint, const char **,
								const size_t *, cl_int *);
typedef cl_program (CL_API_CALL *pfn_clCreateProgramWithBinary)(cl_context, cl_uint, const cl_device_id *,
								const size_t *, const unsigned char **,
								cl_int *, cl_int *);
typedef cl_int (CL_API_CALL *pfn_clBuildProgram)(cl_program, cl_uint, const cl_device_id *, const char *,
						 void (CL_API_CALL *)(cl_program, void *), void *);
typedef cl_int (CL_API_CALL *pfn_clGetProgramBuildInfo)(cl_program, cl_device_id, cl_uint, size_t, void *,
							size_t *);
typedef cl_int (CL_API_CALL *pfn_clGetProgramInfo)(cl_program, cl_uint, size_t, void *, size_t *);
typedef cl_int (CL_API_CALL *pfn_clReleaseProgram)(cl_program);
typedef cl_kernel (CL_API_CALL *pfn_clCreateKernel)(cl_program, const char *, cl_int *);
typedef cl_kernel (CL_API_CALL *pfn_clCloneKernel)(cl_kernel, cl_int *);
typedef cl_int (CL_API_CALL *pfn_clReleaseKernel)(cl_kernel);
typedef cl_int (CL_API_CALL *pfn_clSetKernelArg)(cl_kernel, cl_uint, size_t, const void *);
typedef cl_mem (CL_API_CALL *pfn_clCreateBuffer)(cl_context, cl_ulong, size_t, void *, cl_int *);
typedef cl_mem (CL_API_CALL *pfn_clCreateBufferWithProperties)(cl_context, const cl_properties *, cl_ulong,
							       size_t, void *, cl_int *);
typedef cl_int (CL_API_CALL *pfn_clRetainMemObject)(cl_mem);
typedef cl_int (CL_API_CALL *pfn_clReleaseMemObject)(cl_mem);
typedef cl_int (CL_API_CALL *pfn_clEnqueueWriteBuffer)(cl_command_queue, cl_mem, cl_uint, size_t, size_t,
						       const void *, cl_uint, const cl_event *, cl_event *);
typedef cl_int (CL_API_CALL *pfn_clEnqueueReadBuffer)(cl_command_queue, cl_mem, cl_uint, size_t, size_t,
						      void *, cl_uint, const cl_event *, cl_event *);
typedef cl_int (CL_API_CALL *pfn_clEnqueueFillBuffer)(cl_command_queue, cl_mem, const void *, size_t, size_t,
						      size_t, cl_uint, const cl_event *, cl_event *);
typedef cl_int (CL_API_CALL *pfn_clEnqueueCopyBuffer)(cl_command_queue, cl_mem, cl_mem, size_t, size_t, size_t,
						      cl_uint, const cl_event *, cl_event *);
typedef cl_int (CL_API_CALL *pfn_clEnqueueNDRangeKernel)(cl_command_queue, cl_kernel, cl_uint, const size_t *,
							 const size_t *, const size_t *, cl_uint,
							 const cl_event *, cl_event *);
typedef cl_int (CL_API_CALL *pfn_clEnqueueMarkerWithWaitList)(cl_command_queue, cl_uint, const cl_event *, cl_event *);
typedef cl_int (CL_API_CALL *pfn_clFinish)(cl_command_queue);
typedef cl_int (CL_API_CALL *pfn_clGetEventProfilingInfo)(cl_event, cl_uint, size_t, void *, size_t *);
typedef cl_int (CL_API_CALL *pfn_clReleaseEvent)(cl_event);

enum {
	K_GEMM_FP16 = 0,
	K_GEMM_RES_FP16,
	K_GEMM_RES_REV_FP16,
	K_GEMM_E4M3,
	K_GEMM_E4M3_64X32,
	K_GEMM_E4M3_REV,
	K_SPLITK_REDUCE,
	K_QKV_VIT_E4M3,
	K_QKV_VIT_E4M3_64X32,
	K_QKV_WIN_FP16,
	K_QKV_WIN_E4M3,
	K_FFN_C32,
	K_FFN_STEM,
	K_FFN_MERGE,
	K_FFN_BRANCHED,
	K_FFN_SPLIT_C512,
	K_FFN_MIX_C64,
	K_FFN_MIX_C128,
	K_FFN_MIX_C256,
	K_WB_REG,
	K_WB_POOL,
	K_WB_HEAD,
	K_MEGA_STEM_POOL,
	K_MEGA_MERGE_HEAD,
	K_MEGA_FFN_WB,
	K_MEGA_FFN_WB_POOL,
	K_MEGA_FFN_WB_DOWN,
	K_MEGA_UP_FFN_WB,
	K_WB_C64,
	K_WB_C128,
	K_WB_C256,
	K_WB_C64_POOL,
	K_WB_C128_POOL,
	K_WATTN,
	K_WATTN_8B,
	K_GATTN,
	K_GATTN_8B,
	K_UNARY_E4M3_V4,
	K_UNARY_POOL2_V4,
	K_UNARY_PUB_POOL2_V4,
	K_UNARY_UPSAMPLE_ADD_V4,
	K_UNARY_PAD_END_V4,
	K_UNARY_OP,
	K_PACK_BIAS_H16,
	K_PACK_W_I8_BLK,
	K_PACK_ROWS_I8_SHORT,
	K_PACK_ROWS_I8_LONG,
	K_GEMM_I8_B32X64,
	K_GEMM_I8_B32X64_QUP,
	K_GEMM_I8_B32X32_BLK,
	K_GEMM_I8_B16X64_BLK,
	K_GEMM_I8_REV_B32X64,
	K_QKV_VIT_I8_B32X64,
	K_QKV_VIT_I8_8B,
	K_QKV_WIN_I8_B32X64,
	K_QKV_WIN_I8_8B,
	K_FFN_BRANCHED_C256_I8,
	K_FFN_SPLIT_C512_I8,
	K_XVE_SCALE_W,
	K_XVE_PACK_BIAS,
	K_XVE_STEM_POOL,
	K_XVE_MERGE_HEAD,
	K_XVE_FFN_WB,
	K_XVE_FFN_WB_POOL,
	K_XVE_UP_FFN_WB,
	K_XVE_FFN_MIX_C64,
	K_XVE_FFN_MIX_C128,
	K_XVE_WB_C64,
	K_XVE_WB_C128,
	K_XVE_WB_C64_POOL,
	K_XVE_WB_C128_POOL,
	K_XVE_FFN_WB_DOWN,
	K_XVE_PROJ_UP_FFN_WB,
	K_XVE_UP_FFN_MIX_C64,
	K_XVE_UP_FFN_MIX_C128,
	K_XVE_FFN_MIX_C256,
	K_XVE_UP_FFN_MIX_C256,
	K_XVE_WB_C256,
	K_XVE_MEGA_C64,
	K_XVE_MEGA_C128,
	K_XVE_MEGA_C256,
	K_XVE_MEGA_C64_POOL,
	K_XVE_MEGA_C128_POOL,
	K_XVE_UP_MEGA_C64,
	K_XVE_UP_MEGA_C128,
	K_XVE_UP_MEGA_C256,
	K_XVE_GATTN_8B,
	K_IMG_PREPROCESS,
	K_IMG_COMPOSE,
	K_IMG_STATS,
	K_IMG_HISTORY,
	K_WRITE_STAMP,
	K_COUNT
};

static const char *const KERNEL_NAMES[K_COUNT] = {
	"gemm_fp16", "gemm_residual_fp16", "gemm_residual_rev_fp16",
	"gemm_e4m3", "gemm_e4m3_64x32", "gemm_e4m3_rev", "splitk_reduce",
	"gemm_qkv_vit_e4m3", "gemm_qkv_vit_e4m3_64x32", "gemm_qkv_win_fp16", "gemm_qkv_win_e4m3",
	"ffn_fused_c32", "ffn_fused_stem", "ffn_fused_merge", "ffn_fused_branched", "ffn_split_c512",
	"ffn_mix_c64", "ffn_mix_c128", "ffn_mix_c256",
	"window_block_c32_reg", "window_block_c32_pool", "window_block_c32_head",
	"mega_stem_window_pool", "mega_merge_window_head", "mega_ffn_window_c32",
	"mega_ffn_window_c32_pool", "mega_ffn_window_c32_down",
	"mega_upsample_ffn_window_c32",
	"window_block_c64", "window_block_c128", "window_block_c256", "window_block_c64_pool", "window_block_c128_pool",
	"window_attention", "window_attention_8b", "global_attention", "global_attention_8b",
	"unary_e4m3_half_v4", "unary_pool2_v4", "unary_publish_pool2_v4", "unary_upsample_add_v4", "unary_pad_end_v4",
	"unary_op",
	"pack_bias_h16",
	"pack_weights_i8_blk", "pack_rows_i8_short", "pack_rows_i8_long",
	"gemm_i8_b32x64", "gemm_i8_b32x64_qup", "gemm_i8_b32x32_blk", "gemm_i8_b16x64_blk",
	"gemm_i8_rev_b32x64", "qkv_vit_i8_b32x64", "qkv_vit_i8_8b", "qkv_win_i8_b32x64", "qkv_win_i8_8b",
	"ffn_branched_c256_i8", "ffn_split_c512_i8",
	"xve_scale_weights", "xve_pack_bias",
	"xve_stem_window_pool", "xve_merge_window_head", "xve_ffn_window_c32",
	"xve_ffn_window_c32_pool", "xve_upsample_ffn_window_c32",
	"xve_ffn_mix_c64", "xve_ffn_mix_c128",
	"xve_window_c64", "xve_window_c128", "xve_window_c64_pool", "xve_window_c128_pool",
	"xve_ffn_window_c32_down", "xve_project_up_ffn_window_c32", "xve_up_ffn_mix_c64", "xve_up_ffn_mix_c128",
	"xve_ffn_mix_c256", "xve_up_ffn_mix_c256", "xve_window_c256",
	"xve_mega_c64", "xve_mega_c128", "xve_mega_c256",
	"xve_mega_c64_pool", "xve_mega_c128_pool",
	"xve_up_mega_c64", "xve_up_mega_c128", "xve_up_mega_c256",
	"xve_global_attention_8b",
	"cl_image_preprocess", "cl_image_compose", "cl_image_stats", "cl_image_history", "cl_write_stamp",
};

#define MAX_CL_BUFS 8192
#define MAX_CL_GRAPHS 128
#define MAX_CL_SCRATCH 9
#define MAX_CL_OUTGROWN 32
#define MAX_CL_NODES 2048

struct cl_node {
	int is_copy; /* 0 = kernel, 1 = buffer copy, 2 = timestamp marker */
	int kid;     /* for is_copy == 2: timestamp slot (0..7) */
	char tag[40];
	cl_kernel kern; /* cloned kernel with all args pre-bound */
	cl_uint dim;
	size_t gws[3];
	size_t lws[3];
	cl_mem c_src, c_dst;
	size_t c_so, c_do, c_sz;
};

struct cl_graph {
	int live;
	int count;
	struct cl_node *nodes;
	cl_mem held[MAX_CL_SCRATCH + MAX_CL_OUTGROWN]; /* the scratch its nodes use */
	int n_held;
};

struct cl_arg {
	int is_buf;
	int buf_id;
	size_t size;
	union {
		int32_t i32;
		uint32_t u32;
		uint64_t u64;
		float f32;
	} v;
};

#define MAX_CL_ARGS 24
struct cl_rec_meta {
	int nargs;
	int copy_src_id, copy_dst_id;
	struct cl_arg args[MAX_CL_ARGS];
};

static struct {
	int initialized;
	int active;
	int no_e4m3;
	int ext_mem_mode; /* 0 = shadow fallback, 1 = DMA-BUF/Win32-NT, 2 = Win32-KMT */
	cl_properties ext_mem_prop;
	int profile;
	int prof_runs;
#ifdef _WIN32
	HMODULE dl;
#else
	void *dl;
#endif
	cl_device_id dev;
	cl_context ctx;
	cl_command_queue q;
	cl_program prog_256;
	cl_program prog_auto;
	cl_program prog_xve;   /* xe2_fast_xve.cl; NULL where the driver refused it */
	cl_program prog_img;   /* xe2_image.cl; NULL when XMX_CL_IMAGE=0 or unavailable */
	int img_active;
	cl_event ts_ev[8];
	cl_ulong ts_ns[8];
	unsigned ts_valid_mask;
	cl_event mark_ev[2];
	double last_mark_ms;
	cl_kernel kerns[K_COUNT];
	int dummy_buf;
	int splitk_buf;
	uint64_t splitk_cap;
	int i8_x_buf, i8_sx_buf, i8_y_buf, i8_sy_buf;
	uint64_t i8_x_cap, i8_sx_cap, i8_y_cap, i8_sy_cap;
	int xve_img_buf;
	uint64_t xve_img_cap;
	int xve_alt_buf[3];
	uint64_t xve_alt_cap[3];
	int outgrown[MAX_CL_OUTGROWN];  /* scratch that nodes recorded earlier may still use */
	int n_outgrown;
	cl_mem bufs[MAX_CL_BUFS];
	uint64_t buf_sz[MAX_CL_BUFS];
	unsigned char buf_live[MAX_CL_BUFS];
	int bias_h16[MAX_CL_BUFS];
	int w_i8_blk[MAX_CL_BUFS];
	int w_i8_sc[MAX_CL_BUFS];
	int xve_w2[MAX_CL_BUFS];
	int xve_qkv[MAX_CL_BUFS];
	int xve_bias[MAX_CL_BUFS];
	struct cl_graph graphs[MAX_CL_GRAPHS];
	int recording;
	int rec_n;
	struct cl_node rec_nodes[MAX_CL_NODES];
	struct cl_rec_meta rec_meta[MAX_CL_NODES];
	char dev_name[128];
	char drv_ver[128];
	char err[512];

	pfn_clGetPlatformIDs GetPlatformIDs;
	pfn_clGetDeviceIDs GetDeviceIDs;
	pfn_clGetDeviceInfo GetDeviceInfo;
	pfn_clCreateContext CreateContext;
	pfn_clCreateCommandQueueWithProperties CreateCommandQueueWithProperties;
	pfn_clCreateProgramWithSource CreateProgramWithSource;
	pfn_clCreateProgramWithBinary CreateProgramWithBinary;
	pfn_clBuildProgram BuildProgram;
	pfn_clGetProgramBuildInfo GetProgramBuildInfo;
	pfn_clGetProgramInfo GetProgramInfo;
	pfn_clReleaseProgram ReleaseProgram;
	pfn_clCreateKernel CreateKernel;
	pfn_clCloneKernel CloneKernel;
	pfn_clReleaseKernel ReleaseKernel;
	pfn_clSetKernelArg SetKernelArg;
	pfn_clCreateBuffer CreateBuffer;
	pfn_clCreateBufferWithProperties CreateBufferWithProperties;
	pfn_clRetainMemObject RetainMemObject;
	pfn_clReleaseMemObject ReleaseMemObject;
	pfn_clEnqueueWriteBuffer EnqueueWriteBuffer;
	pfn_clEnqueueReadBuffer EnqueueReadBuffer;
	pfn_clEnqueueFillBuffer EnqueueFillBuffer;
	pfn_clEnqueueCopyBuffer EnqueueCopyBuffer;
	pfn_clEnqueueNDRangeKernel EnqueueNDRangeKernel;
	pfn_clEnqueueMarkerWithWaitList EnqueueMarkerWithWaitList;
	pfn_clFinish Finish;
	pfn_clGetEventProfilingInfo GetEventProfilingInfo;
	pfn_clReleaseEvent ReleaseEvent;
} cl;

static void cl_set_err(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(cl.err, sizeof cl.err, fmt, ap);
	va_end(ap);
}

const char *nr_cl_error(void) { return cl.err[0] ? cl.err : "unknown OpenCL error"; }
int nr_cl_active(void) { return cl.active; }
int nr_cl_img_active(void) { return cl.active && cl.img_active ? 1 : 0; }
int nr_cl_fast(void) { return cl.active && cl.no_e4m3 ? 1 : 0; }
int nr_cl_has_ext_mem(void) { return cl.ext_mem_mode; }

/* ---- Helpers to construct cl_arg lists ---- */
static inline struct cl_arg A_BUF(int id) { struct cl_arg a = {1, id, 0, {0}}; return a; }
static inline struct cl_arg A_I32(int32_t v) { struct cl_arg a = {0, -1, 4, {0}}; a.v.i32 = v; return a; }
static inline struct cl_arg A_U32(uint32_t v) { struct cl_arg a = {0, -1, 4, {0}}; a.v.u32 = v; return a; }
static inline struct cl_arg A_U64(uint64_t v) { struct cl_arg a = {0, -1, 8, {0}}; a.v.u64 = v; return a; }
static inline struct cl_arg A_F32(float v) { struct cl_arg a = {0, -1, 4, {0}}; a.v.f32 = v; return a; }

/* Keep this list aligned with NR_GRF_256 in opencl/xe2_kernels.cl.
 * Measured per-kernel GRF preference on Intel Xe2: kernels that fit cleanly in 128-GRF
 * with higher thread occupancy use prog_auto; wide-tile GEMM/FFN kernels use 256-GRF. */
static int kernel_uses_256_grf(int kid)
{
	switch (kid) {
	case K_GEMM_FP16:
	case K_GEMM_E4M3:
	case K_GEMM_E4M3_64X32:
	case K_GEMM_E4M3_REV:
	case K_QKV_VIT_E4M3_64X32:
	case K_QKV_WIN_E4M3:
	case K_FFN_C32:
	case K_FFN_MERGE:
	case K_FFN_BRANCHED:
	case K_FFN_SPLIT_C512:
	case K_FFN_MIX_C128:
	case K_WB_C256:
	case K_GEMM_I8_B32X64:
	case K_GEMM_I8_B32X64_QUP:
	case K_GEMM_I8_B32X32_BLK:
	case K_GEMM_I8_B16X64_BLK:
	case K_GEMM_I8_REV_B32X64:
	case K_QKV_VIT_I8_B32X64:
	case K_QKV_VIT_I8_8B:
	case K_QKV_WIN_I8_B32X64:
	case K_QKV_WIN_I8_8B:
	case K_FFN_BRANCHED_C256_I8:
	case K_FFN_SPLIT_C512_I8:
		return 1;
	default:
		return 0;
	}
}

static int kernel_img(int kid)
{
	return kid >= K_IMG_PREPROCESS && kid <= K_WRITE_STAMP;
}

static int kernel_xve(int kid)
{
	return kid >= K_XVE_SCALE_W && kid <= K_XVE_GATTN_8B;
}

static int kernel_fast_only(int kid)
{
	if (kernel_xve(kid)) return 1;
	switch (kid) {
	case K_WATTN_8B:
	case K_GATTN_8B:
	case K_PACK_BIAS_H16:
	case K_PACK_W_I8_BLK:
	case K_PACK_ROWS_I8_SHORT:
	case K_PACK_ROWS_I8_LONG:
	case K_GEMM_I8_B32X64:
	case K_GEMM_I8_B32X64_QUP:
	case K_GEMM_I8_B32X32_BLK:
	case K_GEMM_I8_B16X64_BLK:
	case K_GEMM_I8_REV_B32X64:
	case K_QKV_VIT_I8_B32X64:
	case K_QKV_VIT_I8_8B:
	case K_QKV_WIN_I8_B32X64:
	case K_QKV_WIN_I8_8B:
	case K_FFN_BRANCHED_C256_I8:
	case K_FFN_SPLIT_C512_I8:
		return 1;
	default:
		return 0;
	}
}

static uint64_t fnv1a64(const void *data, size_t len, uint64_t seed)
{
	const unsigned char *p = (const unsigned char *)data;
	uint64_t h = seed;
	for (size_t i = 0; i < len; ++i) {
		h ^= (uint64_t)p[i];
		h *= 1099511628211ull;
	}
	return h;
}

static cl_program build_or_load_program(const char *const *srcs, cl_uint nsrcs, const char *opts,
					const char *tag, int *cache_hit)
{
	*cache_hit = 0;
	uint64_t h = 14695981039346656037ull;
	size_t lens[2] = {0, 0};
	for (cl_uint i = 0; i < nsrcs; ++i) {
		lens[i] = strlen(srcs[i]);
		h = fnv1a64(srcs[i], lens[i], h);
	}
	h = fnv1a64(opts, strlen(opts), h);
	h = fnv1a64(cl.dev_name, strlen(cl.dev_name), h);
	h = fnv1a64(cl.drv_ver, strlen(cl.drv_ver), h);

	char cache_path[512];
#ifdef _WIN32
	char tmp_dir[MAX_PATH];
	DWORD ntmp = GetTempPathA((DWORD)sizeof tmp_dir, tmp_dir);
	if (ntmp == 0 || ntmp >= sizeof tmp_dir) snprintf(tmp_dir, sizeof tmp_dir, ".");
	snprintf(cache_path, sizeof cache_path, "%snr_xe2_cl_%s_%016llx.bin",
		 tmp_dir, tag, (unsigned long long)h);
#else
	snprintf(cache_path, sizeof cache_path, "/tmp/nr_xe2_cl_%u_%s_%016llx.bin",
		 (unsigned)getuid(), tag, (unsigned long long)h);
#endif

	/* 1. Try disk binary cache first (<30 ms warm start). */
	FILE *fp = fopen(cache_path, "rb");
	if (fp) {
		if (fseek(fp, 0, SEEK_END) == 0) {
			long fsz = ftell(fp);
			if (fsz > 0 && fsz < 64 * 1024 * 1024 && fseek(fp, 0, SEEK_SET) == 0) {
				unsigned char *bin = (unsigned char *)malloc((size_t)fsz);
				if (bin && fread(bin, 1, (size_t)fsz, fp) == (size_t)fsz) {
					size_t bsz = (size_t)fsz;
					const unsigned char *bptr = bin;
					cl_int bstat = 0, err = 0;
					cl_program p = cl.CreateProgramWithBinary(
						cl.ctx, 1, &cl.dev, &bsz, &bptr, &bstat, &err);
					if (p && err == CL_SUCCESS && bstat == CL_SUCCESS &&
					    cl.BuildProgram(p, 1, &cl.dev, opts, NULL, NULL) == CL_SUCCESS) {
						free(bin);
						fclose(fp);
						*cache_hit = 1;
						return p;
					}
					if (p) cl.ReleaseProgram(p);
				}
				free(bin);
			}
		}
		fclose(fp);
	}

	/* 2. Compile from embedded OpenCL C source. */
	cl_int err = 0;
	cl_program p = cl.CreateProgramWithSource(cl.ctx, nsrcs, (const char **)srcs, lens, &err);
	if (!p || err != CL_SUCCESS) {
		cl_set_err("clCreateProgramWithSource failed (%d)", err);
		return NULL;
	}
	err = cl.BuildProgram(p, 1, &cl.dev, opts, NULL, NULL);
	if (err != CL_SUCCESS) {
		size_t lsz = 0;
		cl.GetProgramBuildInfo(p, cl.dev, CL_PROGRAM_BUILD_LOG, 0, NULL, &lsz);
		char log[400] = {0};
		if (lsz > 0) {
			size_t take = lsz < sizeof(log) - 1 ? lsz : sizeof(log) - 1;
			char *full = (char *)malloc(lsz + 1);
			if (full) {
				cl.GetProgramBuildInfo(p, cl.dev, CL_PROGRAM_BUILD_LOG, lsz, full, NULL);
				memcpy(log, full, take);
				log[take] = 0;
				free(full);
			}
		}
		cl.ReleaseProgram(p);
		cl_set_err("clBuildProgram(%s) failed (%d): %s", tag, err, log);
		return NULL;
	}

	/* 3. Save compiled ISA binary atomically to cache. */
	size_t bin_sz = 0;
	if (cl.GetProgramInfo(p, CL_PROGRAM_BINARY_SIZES, sizeof bin_sz, &bin_sz, NULL) == CL_SUCCESS &&
	    bin_sz > 0 && bin_sz < 64 * 1024 * 1024) {
		unsigned char *bin = (unsigned char *)malloc(bin_sz);
		if (bin) {
			unsigned char *ptrs[1] = { bin };
			if (cl.GetProgramInfo(p, CL_PROGRAM_BINARIES, sizeof ptrs, ptrs, NULL) == CL_SUCCESS) {
				char tmp_path[560];
#ifdef _WIN32
				snprintf(tmp_path, sizeof tmp_path, "%s.%d.tmp", cache_path, _getpid());
#else
				snprintf(tmp_path, sizeof tmp_path, "%s.%d.tmp", cache_path, (int)getpid());
#endif
				FILE *wf = fopen(tmp_path, "wb");
				if (wf) {
					if (fwrite(bin, 1, bin_sz, wf) == bin_sz) {
						fclose(wf);
#ifdef _WIN32
						if (!MoveFileExA(tmp_path, cache_path, MOVEFILE_REPLACE_EXISTING))
							DeleteFileA(tmp_path);
#else
						if (rename(tmp_path, cache_path) != 0) unlink(tmp_path);
#endif
					} else {
						fclose(wf);
#ifdef _WIN32
						DeleteFileA(tmp_path);
#else
						unlink(tmp_path);
#endif
					}
				}
			}
			free(bin);
		}
	}
	return p;
}

/* A path timed on Windows alone is on there and waits elsewhere for its variable set to 1, until it
 * has been timed there too: the same source has come out faster on one system and slower on the other.
 * Set to 0, it is off anywhere. */
static int on_where_timed(const char *name)
{
	const char *set = getenv(name);
#ifdef _WIN32
	return !(set && !strcmp(set, "0"));
#else
	return set && !strcmp(set, "1");
#endif
}

int nr_cl_init(void)
{
	if (cl.initialized) return cl.active ? 1 : 0;
	cl.initialized = 1;
	cl.dummy_buf = -1;
	cl.splitk_buf = -1;
	cl.i8_x_buf = cl.i8_sx_buf = cl.i8_y_buf = cl.i8_sy_buf = cl.xve_img_buf = -1;
	cl.xve_alt_buf[0] = cl.xve_alt_buf[1] = cl.xve_alt_buf[2] = -1;
	for (int i = 0; i < MAX_CL_BUFS; ++i) {
		cl.bias_h16[i] = -1;
		cl.w_i8_blk[i] = -1;
		cl.w_i8_sc[i] = -1;
		cl.xve_w2[i] = cl.xve_qkv[i] = cl.xve_bias[i] = -1;
	}

	const char *env = getenv("XMX_OPENCL");
	if (!env || !*env || !strcmp(env, "0")) return 0;
	if (!strcmp(env, "fast") || !strcmp(env, "no-e4m3")) cl.no_e4m3 = 1;
	const char *penv = getenv("XMX_CL_PROFILE");
	if (penv && *penv && strcmp(penv, "0") != 0) cl.profile = atoi(penv) > 0 ? atoi(penv) : 1;
	const char *noext_env = getenv("XMX_OPENCL_NO_EXTMEM");
	int disable_extmem = (noext_env && *noext_env && strcmp(noext_env, "0") != 0);

#ifdef _WIN32
	cl.dl = LoadLibraryA("OpenCL.dll");
	if (!cl.dl) {
		fprintf(stderr, "libxmx: XMX_OPENCL requested but OpenCL.dll not found; using Vulkan\n");
		return 0;
	}
#define LOAD_SYM_OPT(field, name) do { \
	FARPROC _sym = GetProcAddress(cl.dl, name); \
	if (_sym) memcpy(&cl.field, &_sym, sizeof cl.field); \
} while (0)
#else
	cl.dl = dlopen("libOpenCL.so.1", RTLD_LAZY);
	if (!cl.dl) {
		fprintf(stderr, "libxmx: XMX_OPENCL requested but libOpenCL.so.1 not found; using Vulkan\n");
		return 0;
	}
#define LOAD_SYM_OPT(field, name) do { \
	void *_sym = dlsym(cl.dl, name); \
	if (_sym) memcpy(&cl.field, &_sym, sizeof cl.field); \
} while (0)
#endif

#define LOAD_SYM(field, name) do { \
	LOAD_SYM_OPT(field, name); \
	if (!cl.field) { \
		fprintf(stderr, "libxmx: OpenCL runtime missing %s; using Vulkan\n", name); \
		return 0; \
	} \
} while (0)
	LOAD_SYM(GetPlatformIDs, "clGetPlatformIDs");
	LOAD_SYM(GetDeviceIDs, "clGetDeviceIDs");
	LOAD_SYM(GetDeviceInfo, "clGetDeviceInfo");
	LOAD_SYM(CreateContext, "clCreateContext");
	LOAD_SYM(CreateCommandQueueWithProperties, "clCreateCommandQueueWithProperties");
	LOAD_SYM(CreateProgramWithSource, "clCreateProgramWithSource");
	LOAD_SYM(CreateProgramWithBinary, "clCreateProgramWithBinary");
	LOAD_SYM(BuildProgram, "clBuildProgram");
	LOAD_SYM(GetProgramBuildInfo, "clGetProgramBuildInfo");
	LOAD_SYM(GetProgramInfo, "clGetProgramInfo");
	LOAD_SYM(ReleaseProgram, "clReleaseProgram");
	LOAD_SYM(CreateKernel, "clCreateKernel");
	LOAD_SYM(CloneKernel, "clCloneKernel");
	LOAD_SYM(ReleaseKernel, "clReleaseKernel");
	LOAD_SYM(SetKernelArg, "clSetKernelArg");
	LOAD_SYM(CreateBuffer, "clCreateBuffer");
	LOAD_SYM_OPT(CreateBufferWithProperties, "clCreateBufferWithProperties");
	LOAD_SYM(RetainMemObject, "clRetainMemObject");
	LOAD_SYM(ReleaseMemObject, "clReleaseMemObject");
	LOAD_SYM(EnqueueWriteBuffer, "clEnqueueWriteBuffer");
	LOAD_SYM(EnqueueReadBuffer, "clEnqueueReadBuffer");
	LOAD_SYM(EnqueueFillBuffer, "clEnqueueFillBuffer");
	LOAD_SYM(EnqueueCopyBuffer, "clEnqueueCopyBuffer");
	LOAD_SYM(EnqueueNDRangeKernel, "clEnqueueNDRangeKernel");
	LOAD_SYM_OPT(EnqueueMarkerWithWaitList, "clEnqueueMarkerWithWaitList");
	LOAD_SYM(Finish, "clFinish");
	LOAD_SYM(GetEventProfilingInfo, "clGetEventProfilingInfo");
	LOAD_SYM(ReleaseEvent, "clReleaseEvent");
#undef LOAD_SYM
#undef LOAD_SYM_OPT

	cl_platform_id plats[16];
	cl_uint np = 0;
	if (cl.GetPlatformIDs(16, plats, &np) != CL_SUCCESS || np == 0) {
		fprintf(stderr, "libxmx: no OpenCL platforms; using Vulkan\n");
		return 0;
	}

	cl_device_id chosen = NULL;
	int chosen_ext_mode = 0;
	cl_properties chosen_ext_prop = 0;
	for (cl_uint pi = 0; pi < np && !chosen; ++pi) {
		cl_device_id devs[16];
		cl_uint nd = 0;
		if (cl.GetDeviceIDs(plats[pi], CL_DEVICE_TYPE_GPU, 16, devs, &nd) != CL_SUCCESS)
			continue;
		for (cl_uint di = 0; di < nd; ++di) {
			size_t esz = 0;
			if (cl.GetDeviceInfo(devs[di], CL_DEVICE_EXTENSIONS, 0, NULL, &esz) != CL_SUCCESS || !esz)
				continue;
			char *exts = (char *)calloc(esz + 1, 1);
			if (!exts) continue;
			cl.GetDeviceInfo(devs[di], CL_DEVICE_EXTENSIONS, esz, exts, NULL);
			int core_ok = strstr(exts, "cl_intel_subgroup_2d_block_io") != NULL &&
				      strstr(exts, "cl_intel_subgroup_matrix_multiply_accumulate") != NULL;
			int has_khr_ext = strstr(exts, "cl_khr_external_memory") != NULL &&
					  cl.CreateBufferWithProperties != NULL && !disable_extmem;
#ifdef _WIN32
			int has_win32_ext = strstr(exts, "cl_khr_external_memory_win32") != NULL;
#endif
			free(exts);
			if (!core_ok) continue;
			chosen = devs[di];
			if (has_khr_ext) {
#ifdef _WIN32
				cl_uint htypes[16];
				size_t hsz = 0;
				int found_nt = 0, found_kmt = 0;
				if (cl.GetDeviceInfo(devs[di], CL_DEVICE_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR,
						     sizeof htypes, htypes, &hsz) == CL_SUCCESS &&
				    hsz >= sizeof(cl_uint)) {
					size_t nh = hsz / sizeof(cl_uint);
					for (size_t hi = 0; hi < nh; ++hi) {
						if (htypes[hi] == CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_WIN32_KHR)
							found_nt = 1;
						else if (htypes[hi] == CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_WIN32_KMT_KHR)
							found_kmt = 1;
					}
				} else if (has_win32_ext) {
					found_nt = 1;
				}
				if (found_nt) {
					chosen_ext_mode = 1;
					chosen_ext_prop = CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_WIN32_KHR;
				} else if (found_kmt) {
					chosen_ext_mode = 2;
					chosen_ext_prop = CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_WIN32_KMT_KHR;
				}
#else
				chosen_ext_mode = 1;
				chosen_ext_prop = CL_EXTERNAL_MEMORY_HANDLE_DMA_BUF_KHR;
#endif
			}
			break;
		}
	}
	if (!chosen) {
		fprintf(stderr, "libxmx: no OpenCL GPU with Xe2 2D-Block-IO + DPAS; using Vulkan\n");
		return 0;
	}
	cl.dev = chosen;
	cl.ext_mem_mode = chosen_ext_mode;
	cl.ext_mem_prop = chosen_ext_prop;
	cl.GetDeviceInfo(cl.dev, CL_DEVICE_NAME, sizeof cl.dev_name - 1, cl.dev_name, NULL);
	cl.GetDeviceInfo(cl.dev, CL_DRIVER_VERSION, sizeof cl.drv_ver - 1, cl.drv_ver, NULL);

	cl_int err = 0;
	cl.ctx = cl.CreateContext(NULL, 1, &cl.dev, NULL, NULL, &err);
	if (!cl.ctx || err != CL_SUCCESS) {
		fprintf(stderr, "libxmx: clCreateContext failed (%d); using Vulkan\n", err);
		return 0;
	}
	int want_img = on_where_timed("XMX_CL_IMAGE") && cl.EnqueueMarkerWithWaitList != NULL;
	int dev_fp64 = 0;
	if (want_img) {
		size_t esz2 = 0;
		if (cl.GetDeviceInfo(cl.dev, CL_DEVICE_EXTENSIONS, 0, NULL, &esz2) == CL_SUCCESS && esz2 > 0) {
			char *ebuf2 = (char *)malloc(esz2 + 1);
			if (ebuf2) {
				if (cl.GetDeviceInfo(cl.dev, CL_DEVICE_EXTENSIONS, esz2, ebuf2, NULL) == CL_SUCCESS) {
					ebuf2[esz2] = '\0';
					dev_fp64 = strstr(ebuf2, "cl_khr_fp64") != NULL;
				}
				free(ebuf2);
			}
		}
		if (!dev_fp64) want_img = 0;
	}
	cl_properties qprops[5];
	int nqp = 0;
	if (cl.profile || want_img) {
		qprops[nqp++] = CL_QUEUE_PROPERTIES;
		qprops[nqp++] = CL_QUEUE_PROFILING_ENABLE;
	}
	const char *prio_env = getenv("XMX_QUEUE_PRIORITY");
	const char *prio_name = NULL;
	cl_properties prio_val = 0;
	if (prio_env && *prio_env) {
		if (!strcmp(prio_env, "high") || !strcmp(prio_env, "realtime")) {
			prio_val = CL_QUEUE_PRIORITY_HIGH_KHR;
			prio_name = "high";
		} else if (!strcmp(prio_env, "medium")) {
			prio_val = CL_QUEUE_PRIORITY_MED_KHR;
			prio_name = "medium";
		} else if (!strcmp(prio_env, "low")) {
			prio_val = CL_QUEUE_PRIORITY_LOW_KHR;
			prio_name = "low";
		}
	}
	int have_prio_ext = 0;
	if (prio_name) {
		size_t esz = 0;
		if (cl.GetDeviceInfo(cl.dev, CL_DEVICE_EXTENSIONS, 0, NULL, &esz) == CL_SUCCESS && esz > 0) {
			char *ebuf = (char *)malloc(esz + 1);
			if (ebuf) {
				if (cl.GetDeviceInfo(cl.dev, CL_DEVICE_EXTENSIONS, esz, ebuf, NULL) == CL_SUCCESS) {
					ebuf[esz] = '\0';
					have_prio_ext = strstr(ebuf, "cl_khr_priority_hints") != NULL;
				}
				free(ebuf);
			}
		}
	}
	if (prio_name && have_prio_ext) {
		int saved_nqp = nqp;
		qprops[nqp++] = CL_QUEUE_PRIORITY_KHR;
		qprops[nqp++] = prio_val;
		qprops[nqp] = 0;
		cl.q = cl.CreateCommandQueueWithProperties(cl.ctx, cl.dev, qprops, &err);
		if (cl.q && err == CL_SUCCESS) {
			fprintf(stderr, "libxmx: OpenCL queue priority=%s\n", prio_name);
		} else {
			fprintf(stderr, "libxmx: OpenCL queue priority=%s rejected (%d); using default priority\n",
				prio_name, err);
			nqp = saved_nqp;
			qprops[nqp] = 0;
			cl.q = cl.CreateCommandQueueWithProperties(cl.ctx, cl.dev, nqp ? qprops : NULL, &err);
		}
	} else {
		qprops[nqp] = 0;
		cl.q = cl.CreateCommandQueueWithProperties(cl.ctx, cl.dev, nqp ? qprops : NULL, &err);
	}
	if (!cl.q || err != CL_SUCCESS) {
		fprintf(stderr, "libxmx: clCreateCommandQueueWithProperties failed (%d); using Vulkan\n", err);
		return 0;
	}

	const char *opts_256 = cl.no_e4m3 ? "-cl-intel-256-GRF-per-thread -DNR_GRF_256=1 -DNO_E4M3=1"
					  : "-cl-intel-256-GRF-per-thread -DNR_GRF_256=1";
	const char *opts_auto = cl.no_e4m3 ? "-cl-intel-enable-auto-large-GRF-mode -DNO_E4M3=1"
					   : "-cl-intel-enable-auto-large-GRF-mode";
	const char *opts_256_m8 = cl.no_e4m3 ? "-cl-intel-256-GRF-per-thread -DNR_GRF_256=1 -DNO_E4M3=1 -DNR_HAS_M8K32=1"
					     : "-cl-intel-256-GRF-per-thread -DNR_GRF_256=1 -DNR_HAS_M8K32=1";
	const char *opts_auto_m8 = cl.no_e4m3 ? "-cl-intel-enable-auto-large-GRF-mode -DNO_E4M3=1 -DNR_HAS_M8K32=1"
					      : "-cl-intel-enable-auto-large-GRF-mode -DNR_HAS_M8K32=1";
	int hit_256 = 0, hit_auto = 0;
	const char *const srcs[2] = { NR_OPENCL_XE2_SRC, NR_OPENCL_XE2_FAST_SRC };
	cl_uint nsrcs = cl.no_e4m3 ? 2u : 1u;
	/* The same kernels with inline vISA in their stores and rounding; the plain ones where the driver
	 * refuses it. */
	int visa = on_where_timed("XMX_CL_VISA");
	if (visa) {
		cl.prog_256 = build_or_load_program(srcs, nsrcs, opts_256_m8, cl.no_e4m3 ? "256fm" : "256m", &hit_256);
		cl.prog_auto = build_or_load_program(srcs, nsrcs, opts_auto_m8, cl.no_e4m3 ? "autofm" : "autom", &hit_auto);
		visa = cl.prog_256 && cl.prog_auto;
	}
	if (!cl.prog_256)
		cl.prog_256 = build_or_load_program(srcs, nsrcs, opts_256, cl.no_e4m3 ? "256f" : "256", &hit_256);
	if (!cl.prog_auto)
		cl.prog_auto = build_or_load_program(srcs, nsrcs, opts_auto, cl.no_e4m3 ? "autof" : "auto", &hit_auto);
	if (!cl.prog_256 || !cl.prog_auto) {
		fprintf(stderr, "libxmx: OpenCL Xe2 build failed (%s); using Vulkan\n", nr_cl_error());
		return 0;
	}

	/* Inline vISA is the driver's to accept: without this program the older fast kernels stay. */
	int want_xve = on_where_timed("XMX_CL_FAST_XVE");
	int hit_xve = 1;
	if (cl.no_e4m3 && want_xve) {
		const char *const xve_src[1] = { NR_OPENCL_XE2_XVE_SRC };
		cl.prog_xve = build_or_load_program(xve_src, 1, "-cl-intel-128-GRF-per-thread", "xvef", &hit_xve);
		if (!cl.prog_xve)
			fprintf(stderr, "libxmx: the driver refused the vector-engine kernels (%s); "
				"the other fast kernels stay\n", nr_cl_error());
	}

	int hit_img = 1;
	if (want_img) {
		const char *const img_src[1] = { NR_OPENCL_XE2_IMAGE_SRC };
		cl.prog_img = build_or_load_program(img_src, 1, "-cl-intel-enable-auto-large-GRF-mode", "img", &hit_img);
		if (!cl.prog_img) {
			fprintf(stderr, "libxmx: OpenCL image pipeline build failed (%s); keeping Vulkan image passes\n",
				nr_cl_error());
			want_img = 0;
			hit_img = 1;
		}
	}

	int img_ok = want_img;
	for (int i = 0; i < K_COUNT; ++i) {
		if (kernel_img(i)) {
			if (!want_img) { cl.kerns[i] = NULL; continue; }
			cl.kerns[i] = cl.CreateKernel(cl.prog_img, KERNEL_NAMES[i], &err);
			if (!cl.kerns[i] || err != CL_SUCCESS) {
				fprintf(stderr, "libxmx: clCreateKernel(%s) failed (%d); keeping Vulkan image passes\n",
					KERNEL_NAMES[i], err);
				img_ok = 0;
				cl.kerns[i] = NULL;
			}
			continue;
		}
		if ((!cl.no_e4m3 && kernel_fast_only(i)) || (kernel_xve(i) && !cl.prog_xve)) {
			cl.kerns[i] = NULL;
			continue;
		}
		cl_program prog = kernel_xve(i) ? cl.prog_xve
				: (kernel_uses_256_grf(i) ? cl.prog_256 : cl.prog_auto);
		cl.kerns[i] = cl.CreateKernel(prog, KERNEL_NAMES[i], &err);
		if (!cl.kerns[i] || err != CL_SUCCESS) {
			fprintf(stderr, "libxmx: clCreateKernel(%s) failed (%d); using Vulkan\n",
				KERNEL_NAMES[i], err);
			return 0;
		}
	}
	cl.img_active = img_ok;

	cl.dummy_buf = nr_cl_buf_create(64);
	if (cl.dummy_buf < 0) {
		fprintf(stderr, "libxmx: OpenCL dummy buf alloc failed; using Vulkan\n");
		return 0;
	}
	cl.active = 1;
	const char *interop_tag =
#ifdef _WIN32
		(cl.ext_mem_mode == 1) ? "win32-nt"
		: (cl.ext_mem_mode == 2 ? "win32-kmt" : "host-shadow");
#else
		(cl.ext_mem_mode == 1) ? "dma-buf" : "host-shadow";
#endif
	fprintf(stderr, "libxmx: OpenCL Xe2 backend active (%s, %s, interop=%s, cache=%s%s%s%s)\n",
		cl.dev_name, cl.no_e4m3 ? "fast/no-e4m3" : "exact/e4m3",
		interop_tag, (hit_256 && hit_auto && hit_xve && hit_img) ? "hit" : "compiled",
		!cl.no_e4m3 ? "" : (cl.prog_xve ? ", xve=on" : ", xve=off"),
		cl.img_active ? ", img=on" : "", visa ? "" : ", visa=off");
	return 1;
}

static int alloc_buf_slot(void)
{
	for (int i = 0; i < MAX_CL_BUFS; ++i)
		if (!cl.buf_live[i]) return i;
	cl_set_err("out of OpenCL buffer slots");
	return -1;
}

int nr_cl_buf_create(uint64_t bytes)
{
	int id = alloc_buf_slot();
	if (id < 0) return -1;
	uint64_t sz = bytes < 64u ? 64u : bytes;
	cl_int err = 0;
	cl_mem m = cl.CreateBuffer(cl.ctx, CL_MEM_READ_WRITE, (size_t)sz, NULL, &err);
	if (!m || err != CL_SUCCESS) {
		cl_set_err("clCreateBuffer(%llu) failed (%d)", (unsigned long long)sz, err);
		return -1;
	}
	cl.bufs[id] = m;
	cl.buf_sz[id] = sz;
	cl.buf_live[id] = 1;
	return id;
}

#ifdef _WIN32
int nr_cl_buf_import_win32(void *handle, uint64_t bytes)
{
	if (!cl.CreateBufferWithProperties || !cl.ext_mem_mode || !handle) {
		cl_set_err("Win32 external memory import unavailable");
		return -1;
	}
	int id = alloc_buf_slot();
	if (id < 0) return -1;
	uint64_t sz = bytes < 64u ? 64u : bytes;
	cl_int err = 0;
	cl_properties props_simple[3] = {
		cl.ext_mem_prop, (cl_properties)(uintptr_t)handle, 0
	};
	cl_mem m = cl.CreateBufferWithProperties(cl.ctx, props_simple, CL_MEM_READ_WRITE,
						 (size_t)sz, NULL, &err);
	if (!m || err != CL_SUCCESS) {
		cl_properties props_dev[6] = {
			cl.ext_mem_prop, (cl_properties)(uintptr_t)handle,
			CL_MEM_DEVICE_HANDLE_LIST_KHR, (cl_properties)(uintptr_t)cl.dev,
			CL_MEM_DEVICE_HANDLE_LIST_END_KHR, 0
		};
		err = 0;
		m = cl.CreateBufferWithProperties(cl.ctx, props_dev, CL_MEM_READ_WRITE,
						  (size_t)sz, NULL, &err);
	}
	if (!m || err != CL_SUCCESS) {
		cl_set_err("clCreateBufferWithProperties(WIN32, %llu) failed (%d)",
			   (unsigned long long)sz, err);
		return -1;
	}
	cl.bufs[id] = m;
	cl.buf_sz[id] = sz;
	cl.buf_live[id] = 1;
	return id;
}
#else
int nr_cl_buf_import_fd(int fd, uint64_t bytes)
{
	if (!cl.CreateBufferWithProperties || !cl.ext_mem_mode || fd < 0) {
		cl_set_err("DMA-BUF external memory import unavailable");
		return -1;
	}
	int id = alloc_buf_slot();
	if (id < 0) return -1;
	uint64_t sz = bytes < 64u ? 64u : bytes;
	cl_properties props[3] = {
		CL_EXTERNAL_MEMORY_HANDLE_DMA_BUF_KHR, (cl_properties)(intptr_t)fd, 0
	};
	cl_int err = 0;
	cl_mem m = cl.CreateBufferWithProperties(cl.ctx, props, CL_MEM_READ_WRITE, (size_t)sz, NULL, &err);
	if (!m || err != CL_SUCCESS) {
		cl_set_err("clCreateBufferWithProperties(DMA_BUF, %llu) failed (%d)",
			   (unsigned long long)sz, err);
		return -1;
	}
	cl.bufs[id] = m;
	cl.buf_sz[id] = sz;
	cl.buf_live[id] = 1;
	return id;
}
#endif

static void drop_one_buf(int *slot)
{
	int h = *slot;
	if (h >= 0) {
		*slot = -1;
		if (h < MAX_CL_BUFS && cl.buf_live[h]) {
			cl.ReleaseMemObject(cl.bufs[h]);
			cl.bufs[h] = NULL;
			cl.buf_sz[h] = 0;
			cl.buf_live[h] = 0;
		}
	}
}

static void drop_cached_buf_views(int cl_buf)
{
	if (cl_buf < 0 || cl_buf >= MAX_CL_BUFS) return;
	drop_one_buf(&cl.bias_h16[cl_buf]);
	drop_one_buf(&cl.w_i8_blk[cl_buf]);
	drop_one_buf(&cl.w_i8_sc[cl_buf]);
	drop_one_buf(&cl.xve_w2[cl_buf]);
	drop_one_buf(&cl.xve_qkv[cl_buf]);
	drop_one_buf(&cl.xve_bias[cl_buf]);
}

void nr_cl_buf_destroy(int cl_buf)
{
	if (cl_buf < 0 || cl_buf >= MAX_CL_BUFS || !cl.buf_live[cl_buf]) return;
	drop_cached_buf_views(cl_buf);
	cl.ReleaseMemObject(cl.bufs[cl_buf]);
	cl.bufs[cl_buf] = NULL;
	cl.buf_sz[cl_buf] = 0;
	cl.buf_live[cl_buf] = 0;
}

int nr_cl_buf_zero(int cl_buf, uint64_t bytes)
{
	if (cl_buf < 0 || cl_buf >= MAX_CL_BUFS || !cl.buf_live[cl_buf]) {
		cl_set_err("nr_cl_buf_zero: invalid buffer");
		return -1;
	}
	drop_cached_buf_views(cl_buf);
	uint64_t sz = bytes ? bytes : cl.buf_sz[cl_buf];
	uint8_t zero = 0;
	cl_int err = cl.EnqueueFillBuffer(cl.q, cl.bufs[cl_buf], &zero, 1, 0, (size_t)sz, 0, NULL, NULL);
	if (err == CL_SUCCESS) err = cl.Finish(cl.q);
	if (err != CL_SUCCESS) {
		cl_set_err("clEnqueueFillBuffer failed (%d)", err);
		return -1;
	}
	return 0;
}

int nr_cl_buf_upload(int cl_buf, const void *src, uint64_t off, uint64_t bytes)
{
	if (cl_buf < 0 || cl_buf >= MAX_CL_BUFS || !cl.buf_live[cl_buf]) {
		cl_set_err("nr_cl_buf_upload: invalid buffer");
		return -1;
	}
	drop_cached_buf_views(cl_buf);
	if (!bytes) return 0;
	cl_int err = cl.EnqueueWriteBuffer(cl.q, cl.bufs[cl_buf], 1, (size_t)off, (size_t)bytes,
					   src, 0, NULL, NULL);
	if (err != CL_SUCCESS) {
		cl_set_err("clEnqueueWriteBuffer failed (%d)", err);
		return -1;
	}
	return 0;
}

int nr_cl_buf_upload_async(int cl_buf, const void *src, uint64_t off, uint64_t bytes)
{
	if (cl_buf < 0 || cl_buf >= MAX_CL_BUFS || !cl.buf_live[cl_buf]) {
		cl_set_err("nr_cl_buf_upload_async: invalid buffer");
		return -1;
	}
	drop_cached_buf_views(cl_buf);
	if (!bytes) return 0;
	cl_int err = cl.EnqueueWriteBuffer(cl.q, cl.bufs[cl_buf], 0, (size_t)off, (size_t)bytes,
					   src, 0, NULL, NULL);
	if (err != CL_SUCCESS) {
		cl_set_err("clEnqueueWriteBuffer(async) failed (%d)", err);
		return -1;
	}
	return 0;
}

int nr_cl_buf_download(int cl_buf, void *dst, uint64_t off, uint64_t bytes)
{
	if (cl_buf < 0 || cl_buf >= MAX_CL_BUFS || !cl.buf_live[cl_buf]) {
		cl_set_err("nr_cl_buf_download: invalid buffer");
		return -1;
	}
	if (!bytes) return 0;
	cl_int err = cl.EnqueueReadBuffer(cl.q, cl.bufs[cl_buf], 1, (size_t)off, (size_t)bytes,
					  dst, 0, NULL, NULL);
	if (err != CL_SUCCESS) {
		cl_set_err("clEnqueueReadBuffer failed (%d)", err);
		return -1;
	}
	return 0;
}

int nr_cl_buf_download_async(int cl_buf, void *dst, uint64_t off, uint64_t bytes)
{
	if (cl_buf < 0 || cl_buf >= MAX_CL_BUFS || !cl.buf_live[cl_buf]) {
		cl_set_err("nr_cl_buf_download_async: invalid buffer");
		return -1;
	}
	if (!bytes) return 0;
	cl_int err = cl.EnqueueReadBuffer(cl.q, cl.bufs[cl_buf], 0, (size_t)off, (size_t)bytes,
					  dst, 0, NULL, NULL);
	if (err != CL_SUCCESS) {
		cl_set_err("clEnqueueReadBuffer(async) failed (%d)", err);
		return -1;
	}
	return 0;
}

/* Convert Vulkan-swizzled [0,2,1,3] E4M3 weight buffer (K x N bytes) into OpenCL Pre-VNNI
 * uint16 layout ((K/2) x N x 2 bytes, where lo = w[2k, n], hi = w[2k+1, n]). */
int nr_cl_repack_e4m3_to_vnni(int cl_buf, uint32_t K, uint32_t N)
{
	if ((K & 1u) != 0u || (N & 3u) != 0u) {
		cl_set_err("repack E4M3 requires even K and N%%4==0 (got %ux%u)", K, N);
		return -1;
	}
	size_t nbytes = (size_t)K * (size_t)N;
	uint8_t *raw = (uint8_t *)malloc(nbytes);
	uint16_t *vnni = (uint16_t *)malloc(nbytes);
	if (!raw || !vnni) {
		free(raw); free(vnni);
		cl_set_err("out of memory repacking E4M3 weights");
		return -1;
	}
	if (nr_cl_buf_download(cl_buf, raw, 0, nbytes) != 0) {
		free(raw); free(vnni);
		return -1;
	}
	/* Undo [0,2,1,3] swizzle in-place: swap indices 1 and 2 of each 4-byte group. */
	for (size_t i = 0; i < nbytes; i += 4) {
		uint8_t tmp = raw[i + 1];
		raw[i + 1] = raw[i + 2];
		raw[i + 2] = tmp;
	}
	/* Pack K pairs along rows into uint16 Pre-VNNI layout. */
	uint32_t kh = K >> 1;
	for (uint32_t kp = 0; kp < kh; ++kp) {
		const uint8_t *r0 = raw + (size_t)(kp * 2u) * (size_t)N;
		const uint8_t *r1 = r0 + (size_t)N;
		uint16_t *dst = vnni + (size_t)kp * (size_t)N;
		for (uint32_t n = 0; n < N; ++n)
			dst[n] = (uint16_t)r0[n] | (uint16_t)((uint16_t)r1[n] << 8);
	}
	int rc = nr_cl_buf_upload(cl_buf, vnni, 0, nbytes);
	free(raw);
	free(vnni);
	return rc;
}

/* Scratch shared by every graph. A kernel argument holds no reference to its buffer, so scratch that is
 * outgrown stays until the recording ends, and a captured graph holds what it uses itself (hold_scratch). */
static int ensure_scratch_buf(int *slot, uint64_t *cap, uint64_t bytes)
{
	if (*slot >= 0 && *cap >= bytes) return *slot;
	if (*slot >= 0 && cl.n_outgrown == MAX_CL_OUTGROWN) {
		cl_set_err("too much outgrown OpenCL scratch");
		return -1;
	}
	int fresh = nr_cl_buf_create(bytes);
	if (fresh < 0) return -1;
	if (*slot >= 0) cl.outgrown[cl.n_outgrown++] = *slot;
	*slot = fresh;
	*cap = bytes;
	return fresh;
}

static void drop_outgrown(void)
{
	while (cl.n_outgrown) nr_cl_buf_destroy(cl.outgrown[--cl.n_outgrown]);
}

static int is_scratch(int id)
{
	const int now[MAX_CL_SCRATCH] = { cl.splitk_buf, cl.i8_x_buf, cl.i8_sx_buf, cl.i8_y_buf, cl.i8_sy_buf,
					  cl.xve_img_buf, cl.xve_alt_buf[0], cl.xve_alt_buf[1], cl.xve_alt_buf[2] };
	if (id < 0) return 0;
	for (int i = 0; i < MAX_CL_SCRATCH; ++i)
		if (id == now[i]) return 1;
	for (int i = 0; i < cl.n_outgrown; ++i)
		if (id == cl.outgrown[i]) return 1;
	return 0;
}

static void hold_scratch(struct cl_graph *g)
{
	for (int i = 0; i < cl.rec_n; ++i) {
		const struct cl_rec_meta *mt = &cl.rec_meta[i];
		for (int k = 0; !cl.rec_nodes[i].is_copy && k < mt->nargs; ++k) {
			if (!mt->args[k].is_buf || !is_scratch(mt->args[k].buf_id)) continue;
			cl_mem m = cl.bufs[mt->args[k].buf_id];
			int h = 0;
			while (h < g->n_held && g->held[h] != m) ++h;
			if (h < g->n_held || cl.RetainMemObject(m) != CL_SUCCESS) continue;
			g->held[g->n_held++] = m;
		}
	}
}

static int ensure_splitk(uint64_t bytes)
{
	return ensure_scratch_buf(&cl.splitk_buf, &cl.splitk_cap, bytes);
}

static void clear_rec_nodes(void)
{
	for (int i = 0; i < cl.rec_n; ++i)
		if (!cl.rec_nodes[i].is_copy && cl.rec_nodes[i].kern)
			cl.ReleaseKernel(cl.rec_nodes[i].kern);
	cl.rec_n = 0;
}

int nr_cl_rec_begin(void)
{
	clear_rec_nodes();
	drop_outgrown();
	cl.recording = 1;
	return 0;
}

void nr_cl_rec_abort(void)
{
	clear_rec_nodes();
	drop_outgrown();
	cl.recording = 0;
}

static int rec_dispatch(int kid, cl_uint dim, size_t g0, size_t g1, size_t g2,
			size_t l0, size_t l1, size_t l2, int nargs, const struct cl_arg *args)
{
	if (!cl.recording) { cl_set_err("OpenCL not recording"); return -1; }
	if (cl.rec_n >= MAX_CL_NODES) { cl_set_err("OpenCL graph node limit exceeded"); return -1; }
	if (!cl.kerns[kid]) { cl_set_err("OpenCL kernel %s unavailable in current mode", KERNEL_NAMES[kid]); return -1; }
	cl_int err = 0;
	cl_kernel ck = cl.CloneKernel(cl.kerns[kid], &err);
	if (!ck || err != CL_SUCCESS) {
		cl_set_err("clCloneKernel(%s) failed (%d)", KERNEL_NAMES[kid], err);
		return -1;
	}
	for (int i = 0; i < nargs; ++i) {
		if (args[i].is_buf) {
			int bid = args[i].buf_id >= 0 ? args[i].buf_id : cl.dummy_buf;
			if (bid < 0 || bid >= MAX_CL_BUFS || !cl.buf_live[bid]) {
				cl.ReleaseKernel(ck);
				cl_set_err("OpenCL dispatch %s arg %d invalid buf %d", KERNEL_NAMES[kid], i, bid);
				return -1;
			}
			cl_mem m = cl.bufs[bid];
			err = cl.SetKernelArg(ck, (cl_uint)i, sizeof(cl_mem), &m);
		} else {
			err = cl.SetKernelArg(ck, (cl_uint)i, args[i].size, &args[i].v);
		}
		if (err != CL_SUCCESS) {
			cl.ReleaseKernel(ck);
			cl_set_err("clSetKernelArg(%s, %d) failed (%d)", KERNEL_NAMES[kid], i, err);
			return -1;
		}
	}
	int slot = cl.rec_n++;
	struct cl_node *nd = &cl.rec_nodes[slot];
	memset(nd, 0, sizeof *nd);
	nd->is_copy = 0;
	nd->kid = kid;
	nd->kern = ck;
	nd->dim = dim;
	nd->gws[0] = g0; nd->gws[1] = g1; nd->gws[2] = g2;
	nd->lws[0] = l0; nd->lws[1] = l1; nd->lws[2] = l2;
	struct cl_rec_meta *mt = &cl.rec_meta[slot];
	mt->nargs = nargs <= MAX_CL_ARGS ? nargs : MAX_CL_ARGS;
	mt->copy_src_id = mt->copy_dst_id = -1;
	if (mt->nargs > 0) memcpy(mt->args, args, (size_t)mt->nargs * sizeof args[0]);
	if (cl.profile) {
		if (kid == K_UNARY_OP && nargs >= 13)
			snprintf(nd->tag, sizeof nd->tag, "kind=%u n=%u c=%u",
				 args[12].v.u32 & 0xFFu, args[5].v.u32, args[6].v.u32);
		else if (kid <= K_GEMM_E4M3_REV && nargs >= 8) {
			int m_i = (kid == K_GEMM_FP16) ? 3 : 5;
			snprintf(nd->tag, sizeof nd->tag, "%dx%dx%d",
				 args[m_i].v.i32, args[m_i + 1].v.i32, args[m_i + 2].v.i32);
		} else if (kid >= K_QKV_VIT_E4M3 && kid <= K_QKV_WIN_E4M3 && nargs >= 8) {
			snprintf(nd->tag, sizeof nd->tag, "M=%d C=%d", args[6].v.i32, args[7].v.i32);
		} else if (kid == K_FFN_BRANCHED && nargs >= 8) {
			snprintf(nd->tag, sizeof nd->tag, "M=%d C=%d H=%d G=%d",
				 args[4].v.i32, args[5].v.i32, args[6].v.i32, args[7].v.i32);
		} else {
			snprintf(nd->tag, sizeof nd->tag, "g=%zux%zux%zu", g0, g1, g2);
		}
	}
	return 0;
}

int nr_cl_rec_copy(int src, int dst, uint64_t src_off, uint64_t dst_off, uint64_t bytes)
{
	if (!cl.recording) { cl_set_err("OpenCL not recording"); return -1; }
	if (cl.rec_n >= MAX_CL_NODES) { cl_set_err("OpenCL graph node limit exceeded"); return -1; }
	if (src < 0 || src >= MAX_CL_BUFS || !cl.buf_live[src] ||
	    dst < 0 || dst >= MAX_CL_BUFS || !cl.buf_live[dst]) {
		cl_set_err("nr_cl_rec_copy: invalid buffer");
		return -1;
	}
	int slot = cl.rec_n++;
	struct cl_node *nd = &cl.rec_nodes[slot];
	memset(nd, 0, sizeof *nd);
	nd->is_copy = 1;
	nd->c_src = cl.bufs[src];
	nd->c_dst = cl.bufs[dst];
	nd->c_so = (size_t)src_off;
	nd->c_do = (size_t)dst_off;
	nd->c_sz = (size_t)bytes;
	struct cl_rec_meta *mt = &cl.rec_meta[slot];
	mt->nargs = 0;
	mt->copy_src_id = src;
	mt->copy_dst_id = dst;
	return 0;
}

static int enqueue_nodes(const struct cl_node *nodes, int count, cl_event *evs, int prof)
{
	for (int i = 0; i < count; ++i) {
		cl_int err;
		cl_event *ep = (prof && evs) ? &evs[i] : NULL;
		if (nodes[i].is_copy == 2) {
			int slot = nodes[i].kid;
			if (slot >= 0 && slot < 8 && cl.EnqueueMarkerWithWaitList) {
				if (cl.ts_ev[slot]) { cl.ReleaseEvent(cl.ts_ev[slot]); cl.ts_ev[slot] = NULL; }
				err = cl.EnqueueMarkerWithWaitList(cl.q, 0, NULL, &cl.ts_ev[slot]);
			} else {
				err = CL_SUCCESS;
			}
		} else if (nodes[i].is_copy == 1) {
			err = cl.EnqueueCopyBuffer(cl.q, nodes[i].c_src, nodes[i].c_dst,
						   nodes[i].c_so, nodes[i].c_do, nodes[i].c_sz,
						   0, NULL, ep);
		} else {
			err = cl.EnqueueNDRangeKernel(cl.q, nodes[i].kern, nodes[i].dim, NULL,
						      nodes[i].gws, nodes[i].lws, 0, NULL, ep);
		}
		if (err != CL_SUCCESS) {
			if (prof && evs)
				for (int j = 0; j < i; ++j)
					if (evs[j]) cl.ReleaseEvent(evs[j]);
			cl_set_err("OpenCL enqueue failed at node %d (%d)", i, err);
			return -1;
		}
	}
	return count;
}

int nr_cl_finish(void)
{
	cl_int err = cl.Finish(cl.q);
	for (int s = 0; s < 8; ++s) {
		if (!cl.ts_ev[s]) continue;
		if (err == CL_SUCCESS) {
			cl_ulong te = 0;
			if (cl.GetEventProfilingInfo(cl.ts_ev[s], CL_PROFILING_COMMAND_END, sizeof te, &te, NULL) == CL_SUCCESS) {
				cl.ts_ns[s] = te;
				cl.ts_valid_mask |= (1u << s);
			}
		}
		cl.ReleaseEvent(cl.ts_ev[s]);
		cl.ts_ev[s] = NULL;
	}
	if (cl.mark_ev[0] && cl.mark_ev[1] && err == CL_SUCCESS) {
		cl_ulong t0 = 0, t1 = 0;
		if (cl.GetEventProfilingInfo(cl.mark_ev[0], CL_PROFILING_COMMAND_END, sizeof t0, &t0, NULL) == CL_SUCCESS &&
		    cl.GetEventProfilingInfo(cl.mark_ev[1], CL_PROFILING_COMMAND_END, sizeof t1, &t1, NULL) == CL_SUCCESS &&
		    t1 >= t0) {
			cl.last_mark_ms = (double)(t1 - t0) * 1e-6;
		}
	}
	if (cl.mark_ev[0]) { cl.ReleaseEvent(cl.mark_ev[0]); cl.mark_ev[0] = NULL; }
	if (cl.mark_ev[1]) { cl.ReleaseEvent(cl.mark_ev[1]); cl.mark_ev[1] = NULL; }
	if (err != CL_SUCCESS) {
		cl_set_err("clFinish failed (%d)", err);
		return -1;
	}
	return 0;
}

static int run_nodes(const struct cl_node *nodes, int count)
{
	cl_event evs[MAX_CL_NODES];
	int prof = cl.profile && count > 0 && count <= MAX_CL_NODES;
	if (prof) memset(evs, 0, (size_t)count * sizeof evs[0]);
	if (enqueue_nodes(nodes, count, evs, prof) < 0) return -1;
	if (nr_cl_finish() < 0) {
		if (prof)
			for (int j = 0; j < count; ++j)
				if (evs[j]) cl.ReleaseEvent(evs[j]);
		return -1;
	}
	if (prof) {
		cl.prof_runs++;
		double by_k[K_COUNT + 1] = {0};
		int hits[K_COUNT + 1] = {0};
		double sum_ms = 0.0, gap_ms = 0.0;
		cl_ulong prev_end = 0, first_start = 0, last_end = 0;
		int dump = (cl.prof_runs == cl.profile);
		for (int i = 0; i < count; ++i) {
			cl_ulong s = 0, e = 0;
			if (evs[i]) {
				cl.GetEventProfilingInfo(evs[i], CL_PROFILING_COMMAND_START, sizeof s, &s, NULL);
				cl.GetEventProfilingInfo(evs[i], CL_PROFILING_COMMAND_END, sizeof e, &e, NULL);
				cl.ReleaseEvent(evs[i]);
			}
			double ms = (e >= s) ? (double)(e - s) * 1e-6 : 0.0;
			int k = nodes[i].is_copy ? K_COUNT : nodes[i].kid;
			if (nodes[i].is_copy == 2) continue;
			by_k[k] += ms;
			hits[k]++;
			sum_ms += ms;
			if (i == 0) first_start = s;
			if (prev_end && s > prev_end) gap_ms += (double)(s - prev_end) * 1e-6;
			prev_end = e;
			last_end = e;
			if (dump && ms >= 0.12) {
				fprintf(stderr, "  [%3d] %-24s %-22s %6.3f ms\n", i,
					nodes[i].is_copy ? "copy" : KERNEL_NAMES[nodes[i].kid],
					nodes[i].tag, ms);
			}
		}
		if (dump) {
			double span_ms = (last_end >= first_start) ? (double)(last_end - first_start) * 1e-6 : 0.0;
			fprintf(stderr, "[xmx_cl_profile] run=%d nodes=%d sum=%.3f ms gaps=%.3f ms span=%.3f ms\n",
				cl.prof_runs, count, sum_ms, gap_ms, span_ms);
			for (int k = 0; k <= K_COUNT; ++k) {
				if (!hits[k]) continue;
				fprintf(stderr, "  %-24s %3d calls  %7.3f ms (%4.1f%%)\n",
					(k == K_COUNT) ? "copy" : KERNEL_NAMES[k],
					hits[k], by_k[k], sum_ms > 0.0 ? 100.0 * by_k[k] / sum_ms : 0.0);
			}
		}
	}
	return count;
}

static int arg_is_write_only(int kid, int idx)
{
	switch (kid) {
	case K_GEMM_FP16:
	case K_GEMM_RES_FP16:
	case K_GEMM_RES_REV_FP16:
	case K_GEMM_E4M3:
	case K_GEMM_E4M3_64X32:
	case K_GEMM_E4M3_REV:
		return idx == 2;
	case K_SPLITK_REDUCE:
		return idx == 1;
	case K_QKV_VIT_E4M3:
	case K_QKV_VIT_E4M3_64X32:
	case K_QKV_WIN_FP16:
	case K_QKV_WIN_E4M3:
		return idx == 2 || idx == 3 || idx == 4;
	case K_FFN_C32:
	case K_FFN_STEM:
		return idx == 5;
	case K_FFN_MERGE:
		return idx == 6;
	case K_FFN_BRANCHED:
	case K_FFN_SPLIT_C512:
		return idx == 3;
	case K_FFN_MIX_C64:
	case K_FFN_MIX_C128:
	case K_FFN_MIX_C256:
		return idx == 4;
	case K_WB_REG:
	case K_WB_HEAD:
	case K_WB_C64:
	case K_WB_C128:
	case K_WB_C256:
		return idx == 3;
	case K_WB_POOL:
	case K_WB_C64_POOL:
	case K_WB_C128_POOL:
		return idx == 3 || idx == 7;
	case K_MEGA_STEM_POOL:
	case K_MEGA_FFN_WB_POOL:
	case K_MEGA_FFN_WB_DOWN:
		return idx == 7 || idx == 11;
	case K_MEGA_MERGE_HEAD:
	case K_MEGA_UP_FFN_WB:
		return idx == 8;
	case K_MEGA_FFN_WB:
		return idx == 7;
	case K_WATTN:
		return idx == 4;
	case K_GATTN:
		return idx == 3;
	case K_UNARY_E4M3_V4:
	case K_UNARY_POOL2_V4:
	case K_UNARY_PAD_END_V4:
		return idx == 1;
	case K_UNARY_PUB_POOL2_V4:
		return idx == 1 || idx == 2;
	case K_UNARY_UPSAMPLE_ADD_V4:
		return idx == 3 || idx == 4;
	case K_UNARY_OP:
		return idx == 2 || idx == 4;
	case K_XVE_FFN_MIX_C64:
	case K_XVE_FFN_MIX_C128:
	case K_XVE_FFN_MIX_C256:
		return idx == 4;
	case K_XVE_WB_C64:
	case K_XVE_WB_C128:
	case K_XVE_WB_C256:
		return idx == 3;
	case K_XVE_WB_C64_POOL:
	case K_XVE_WB_C128_POOL:
		return idx == 3 || idx == 7;
	case K_XVE_STEM_POOL:
	case K_XVE_FFN_WB_POOL:
	case K_XVE_FFN_WB_DOWN:
	case K_XVE_MEGA_C64_POOL:
	case K_XVE_MEGA_C128_POOL:
		return idx == 7 || idx == 11;
	case K_XVE_FFN_WB:
	case K_XVE_MEGA_C64:
	case K_XVE_MEGA_C128:
	case K_XVE_MEGA_C256:
		return idx == 7;
	case K_XVE_MERGE_HEAD:
	case K_XVE_UP_FFN_WB:
	case K_XVE_PROJ_UP_FFN_WB:
		return idx == 8;
	case K_XVE_UP_MEGA_C64:
	case K_XVE_UP_MEGA_C128:
	case K_XVE_UP_MEGA_C256:
		return idx == 10;
	case K_XVE_UP_FFN_MIX_C64:
	case K_XVE_UP_FFN_MIX_C128:
	case K_XVE_UP_FFN_MIX_C256:
		return idx == 7;
	case K_XVE_GATTN_8B:
	case K_GATTN_8B:
		return idx == 4;
	case K_WATTN_8B:
		return idx == 5;
	case K_PACK_ROWS_I8_SHORT:
	case K_PACK_ROWS_I8_LONG:
		return idx == 1 || idx == 2;
	case K_GEMM_I8_B32X64:
	case K_GEMM_I8_B32X32_BLK:
	case K_GEMM_I8_B16X64_BLK:
	case K_GEMM_I8_REV_B32X64:
		return idx == 4;
	case K_GEMM_I8_B32X64_QUP:
		return idx == 4 || idx == 5;
	case K_QKV_VIT_I8_B32X64:
	case K_QKV_VIT_I8_8B:
	case K_QKV_WIN_I8_B32X64:
	case K_QKV_WIN_I8_8B:
		return idx == 4 || idx == 5 || idx == 6;
	case K_FFN_BRANCHED_C256_I8:
		return idx == 5;
	case K_FFN_SPLIT_C512_I8:
		return idx == 4;
	default:
		return 0;
	}
}

/* Return 1 if `buf_id` is never read again in rec_nodes[start..rec_n-1] before being overwritten. */
static int buf_dead_after(int start, int buf_id)
{
	if (buf_id < 0) return 0;
	for (int j = start; j < cl.rec_n; ++j) {
		const struct cl_node *nd = &cl.rec_nodes[j];
		const struct cl_rec_meta *mt = &cl.rec_meta[j];
		if (nd->is_copy) {
			if (mt->copy_src_id == buf_id) return 0;
			if (mt->copy_dst_id == buf_id) return 1;
			continue;
		}
		int killed = 0;
		for (int a = 0; a < mt->nargs; ++a) {
			if (!mt->args[a].is_buf || mt->args[a].buf_id != buf_id) continue;
			if (!arg_is_write_only(nd->kid, a)) return 0;
			killed = 1;
		}
		if (killed) return 1;
	}
	return 1;
}

static cl_kernel clone_with_args(int kid, int nargs, const struct cl_arg *args)
{
	if (!cl.kerns[kid]) return NULL;
	cl_int err = 0;
	cl_kernel ck = cl.CloneKernel(cl.kerns[kid], &err);
	if (!ck || err != CL_SUCCESS) return NULL;
	for (int i = 0; i < nargs; ++i) {
		if (args[i].is_buf) {
			int bid = args[i].buf_id >= 0 ? args[i].buf_id : cl.dummy_buf;
			if (bid < 0 || bid >= MAX_CL_BUFS || !cl.buf_live[bid]) {
				cl.ReleaseKernel(ck);
				return NULL;
			}
			cl_mem m = cl.bufs[bid];
			err = cl.SetKernelArg(ck, (cl_uint)i, sizeof(cl_mem), &m);
		} else {
			err = cl.SetKernelArg(ck, (cl_uint)i, args[i].size, &args[i].v);
		}
		if (err != CL_SUCCESS) {
			cl.ReleaseKernel(ck);
			return NULL;
		}
	}
	return ck;
}

/* A buffer derived from `src` by one pass over n elements, kept in *slot until `src` changes. */
static int derive_buf(int *slot, int kid, uint64_t bytes, uint32_t n, int nargs, struct cl_arg *args)
{
	if (*slot >= 0) return *slot;
	int dst = nr_cl_buf_create(bytes);
	if (dst < 0) return -1;
	args[1] = A_BUF(dst);
	cl_kernel ck = clone_with_args(kid, nargs, args);
	size_t lws = 256u, gws = ((size_t)n + 255u) / 256u * 256u;
	cl_int err = -1;
	if (ck) {
		err = cl.EnqueueNDRangeKernel(cl.q, ck, 1, NULL, &gws, &lws, 0, NULL, NULL);
		cl.ReleaseKernel(ck);
		if (err == CL_SUCCESS) err = cl.Finish(cl.q);
	}
	if (err != CL_SUCCESS) { nr_cl_buf_destroy(dst); return -1; }
	*slot = dst;
	return dst;
}

/* W2 with the gate's constant factor in it. */
static int ensure_xve_w2(int w)
{
	uint32_t n = (uint32_t)(cl.buf_sz[w] / 2u);
	struct cl_arg a[] = { A_BUF(w), A_BUF(-1), A_U32(n), A_U32(1), A_U32(0), A_F32(0.89453125f) };
	return derive_buf(&cl.xve_w2[w], K_XVE_SCALE_W, (uint64_t)n * 2u, n, 6, a);
}

/* W_qkv, C rows of 3 C columns, with the V columns over 8. */
static int ensure_xve_qkv(int w, uint32_t C)
{
	uint32_t n = 3u * C * C;
	if (cl.buf_sz[w] < (uint64_t)n * 2u) return -1;
	struct cl_arg a[] = { A_BUF(w), A_BUF(-1), A_U32(n), A_U32(3u * C), A_U32(2u * C), A_F32(0.125f) };
	return derive_buf(&cl.xve_qkv[w], K_XVE_SCALE_W, (uint64_t)n * 2u, n, 6, a);
}

/* The recorded node carries the bias as pack_bias_h16 left it; this one starts from the float original. */
static int ensure_xve_bias(int packed)
{
	int src = -1;
	for (int i = 0; i < MAX_CL_BUFS && src < 0; ++i)
		if (cl.bias_h16[i] == packed) src = i;
	if (src < 0) return -1;
	uint32_t n = (uint32_t)(cl.buf_sz[src] / 4u);
	struct cl_arg a[] = { A_BUF(src), A_BUF(-1), A_U32(n) };
	return derive_buf(&cl.xve_bias[src], K_XVE_PACK_BIAS, (uint64_t)n * 2u, n, 3, a);
}

static void emit_fused_node(int *out_n, struct cl_node merged, int nargs, const struct cl_arg *fa)
{
	int slot = (*out_n)++;
	cl.rec_nodes[slot] = merged;
	struct cl_rec_meta *mt = &cl.rec_meta[slot];
	mt->nargs = nargs <= MAX_CL_ARGS ? nargs : MAX_CL_ARGS;
	mt->copy_src_id = mt->copy_dst_id = -1;
	if (mt->nargs > 0) memcpy(mt->args, fa, (size_t)mt->nargs * sizeof fa[0]);
}

/* Multi-pass peephole graph fusion: eliminates dead intermediate DRAM round-trips across
 * C=32 (FFN+WB, Stem+Pool, Merge+Head, Upsample+FFN+WB, FFN+WB+Pool), C=64/128 (FFN+Mix,
 * Wide WindowBlock + Pool), and C=256/512 (Publish+Pool2). */
static void fuse_c32_graph(void)
{
	const char *disable = getenv("XMX_CL_NO_MEGA");
	if (disable && *disable && strcmp(disable, "0") != 0) return;

	/* Pass 1: Core block fusions (FFN+WB, FFN+Mix, QKV+Attn+Proj). */
	int out_n = 0;
	for (int i = 0; i < cl.rec_n; ++i) {
		int fused = 0;
		if (i + 1 < cl.rec_n && !cl.rec_nodes[i].is_copy && !cl.rec_nodes[i + 1].is_copy) {
			const struct cl_node *n0 = &cl.rec_nodes[i];
			const struct cl_node *n1 = &cl.rec_nodes[i + 1];
			const struct cl_rec_meta *m0 = &cl.rec_meta[i];
			const struct cl_rec_meta *m1 = &cl.rec_meta[i + 1];

			/* The fused stem reads and writes complete unshifted 8x8 windows. */
			if (n0->kid == K_FFN_STEM && n1->kid == K_WB_POOL &&
			    m0->nargs == 7 && m1->nargs == 14 &&
			    m0->args[5].buf_id == m1->args[0].buf_id &&
			    m0->args[6].v.i32 == m1->args[9].v.i32 * m1->args[10].v.i32 &&
			    m1->args[12].v.i32 == 0 && m1->args[13].v.i32 == 0 &&
			    (m1->args[9].v.i32 & 7) == 0 && (m1->args[10].v.i32 & 7) == 0 &&
			    m1->args[11].v.i32 == m1->args[10].v.i32 / 8 &&
			    m1->args[8].v.i32 == m0->args[6].v.i32 / 64 &&
			    buf_dead_after(i + 2, m0->args[5].buf_id)) {
				struct cl_arg fa[16] = {
					m0->args[0], m0->args[1], m0->args[2], m0->args[3], m0->args[4],
					m1->args[1], m1->args[2], m1->args[3], m1->args[4], m1->args[5],
					m1->args[6], m1->args[7],
					m1->args[8], m1->args[9], m1->args[10], m1->args[11],
				};
				cl_kernel ck = clone_with_args(K_MEGA_STEM_POOL, 16, fa);
				if (ck) {
					cl.ReleaseKernel(n0->kern);
					cl.ReleaseKernel(n1->kern);
					struct cl_node merged = *n1;
					merged.kid = K_MEGA_STEM_POOL;
					merged.kern = ck;
					if (cl.profile)
						snprintf(merged.tag, sizeof merged.tag, "%dx%d stem+pool",
							 m1->args[9].v.i32, m1->args[10].v.i32);
					emit_fused_node(&out_n, merged, 16, fa);
					i++;
					fused = 1;
				}
			} else if (n0->kid == K_FFN_MERGE && n1->kid == K_WB_HEAD &&
				   m0->nargs == 10 && m1->nargs == 15 &&
				   m0->args[6].buf_id == m1->args[0].buf_id &&
				   m0->args[7].v.i32 == m1->args[9].v.i32 &&
				   m0->args[8].v.i32 == m1->args[10].v.i32 &&
				   buf_dead_after(i + 2, m0->args[6].buf_id)) {
				struct cl_arg fa[21] = {
					m0->args[0], m0->args[1], m0->args[2], m0->args[3], m0->args[4],
					m0->args[5],
					m1->args[1], m1->args[2], m1->args[3], m1->args[4], m1->args[5],
					m1->args[6], m1->args[7],
					m1->args[8], m1->args[9], m1->args[10], m0->args[9],
					m1->args[11], m1->args[12], m1->args[13], m1->args[14],
				};
				cl_kernel ck = clone_with_args(K_MEGA_MERGE_HEAD, 21, fa);
				if (ck) {
					cl.ReleaseKernel(n0->kern);
					cl.ReleaseKernel(n1->kern);
					struct cl_node merged = *n1;
					merged.kid = K_MEGA_MERGE_HEAD;
					merged.kern = ck;
					if (cl.profile)
						snprintf(merged.tag, sizeof merged.tag, "%dx%d merge+head",
							 m1->args[9].v.i32, m1->args[10].v.i32);
					emit_fused_node(&out_n, merged, 21, fa);
					i++;
					fused = 1;
				}
			} else if (n0->kid == K_FFN_C32 && n1->kid == K_WB_REG &&
				   m0->nargs == 8 && m1->nargs == 14 &&
				   m0->args[5].buf_id == m1->args[0].buf_id &&
				   m0->args[6].v.i32 == m1->args[8].v.i32 * m1->args[9].v.i32 &&
				   buf_dead_after(i + 2, m0->args[5].buf_id)) {
				struct cl_arg fa[19] = {
					m0->args[0], m0->args[1], m0->args[2], m0->args[3], m0->args[4],
					m1->args[1], m1->args[2], m1->args[3], m1->args[4], m1->args[5],
					m1->args[6],
					m1->args[7], m1->args[8], m1->args[9], m1->args[10], m1->args[11],
					m1->args[12], m0->args[7], m1->args[13],
				};
				cl_kernel ck = clone_with_args(K_MEGA_FFN_WB, 19, fa);
				if (ck) {
					cl.ReleaseKernel(n0->kern);
					cl.ReleaseKernel(n1->kern);
					struct cl_node merged = *n1;
					merged.kid = K_MEGA_FFN_WB;
					merged.kern = ck;
					if (cl.profile)
						snprintf(merged.tag, sizeof merged.tag, "%dx%d ffn+wb",
							 m1->args[8].v.i32, m1->args[9].v.i32);
					emit_fused_node(&out_n, merged, 19, fa);
					i++;
					fused = 1;
				}
			} else if (n0->kid == K_FFN_BRANCHED && n1->kid == K_GEMM_RES_FP16 &&
				   m0->nargs == 8 && m1->nargs == 10 &&
				   m0->args[3].buf_id == m1->args[0].buf_id &&
				   m0->args[0].buf_id == m1->args[3].buf_id &&
				   m0->args[4].v.i32 == m1->args[5].v.i32 &&
				   m0->args[5].v.i32 == m1->args[6].v.i32 &&
				   m0->args[5].v.i32 == m1->args[7].v.i32 &&
				   m0->args[6].v.i32 == 128 &&
				   (m1->args[8].v.u32 & 0x60000u) == 0x60000u &&
				   buf_dead_after(i + 2, m0->args[3].buf_id)) {
				int C = m0->args[5].v.i32;
				int G = m0->args[7].v.i32;
				int M = m0->args[4].v.i32;
				int mkid = (C == 64 && G == 2) ? K_FFN_MIX_C64
					 : ((C == 128 && G == 4) ? K_FFN_MIX_C128 : -1);
				int w2 = m0->args[2].buf_id;
				if (C == 256 && G == 8 && cl.prog_xve && ((m1->args[8].v.u32 >> 8) & 0xFu) <= 1u &&
				    (w2 = ensure_xve_w2(w2)) >= 0) mkid = K_XVE_FFN_MIX_C256;
				else if (C == 256 && G == 8 && !cl.no_e4m3) mkid = K_FFN_MIX_C256;
				if (mkid >= 0) {
					struct cl_arg fa[8] = {
						m0->args[0], m0->args[1], A_BUF(w2), m1->args[1],
						m1->args[2], m1->args[4], m0->args[4], m1->args[8],
					};
					cl_kernel ck = clone_with_args(mkid, 8, fa);
					if (ck) {
						cl.ReleaseKernel(n0->kern);
						cl.ReleaseKernel(n1->kern);
						struct cl_node merged;
						memset(&merged, 0, sizeof merged);
						merged.is_copy = 0;
						merged.kid = mkid;
						merged.kern = ck;
						merged.dim = 1;
						/* Match STRIPS in DEFINE_FFN_MIX_REG: C128 shares weights across two strips, as the C256 kernel does. */
						size_t rows = (C == 64) ? 8u : 16u;
						size_t lws0 = (size_t)G * 16u;
						size_t groups = ((size_t)M + rows - 1u) / rows;
						merged.gws[0] = groups * lws0;
						merged.gws[1] = 1; merged.gws[2] = 1;
						merged.lws[0] = lws0;
						merged.lws[1] = 1; merged.lws[2] = 1;
						if (cl.profile)
							snprintf(merged.tag, sizeof merged.tag, "M=%d C=%d ffn+mix", M, C);
						emit_fused_node(&out_n, merged, 8, fa);
						i++;
						fused = 1;
					}
				}
			}
		}
		if (!fused && i + 2 < cl.rec_n &&
		    !cl.rec_nodes[i].is_copy && !cl.rec_nodes[i + 1].is_copy && !cl.rec_nodes[i + 2].is_copy) {
			const struct cl_node *n0 = &cl.rec_nodes[i];
			const struct cl_node *n1 = &cl.rec_nodes[i + 1];
			const struct cl_node *n2 = &cl.rec_nodes[i + 2];
			const struct cl_rec_meta *m0 = &cl.rec_meta[i];
			const struct cl_rec_meta *m1 = &cl.rec_meta[i + 1];
			const struct cl_rec_meta *m2 = &cl.rec_meta[i + 2];
			if (n0->kid == K_QKV_WIN_FP16 && n1->kid == K_WATTN && n2->kid == K_GEMM_RES_REV_FP16 &&
			    m0->nargs == 15 && m1->nargs == 9 && m2->nargs == 15) {
				int C = m0->args[7].v.i32;
				int heads = m0->args[8].v.i32;
				int M = m0->args[6].v.i32;
				int num_win = M / 64;
				int wide_kid = (C == 64 && heads == 2) ? K_WB_C64
					     : ((C == 128 && heads == 4) ? K_WB_C128
					     : ((C == 256 && heads == 8 && cl.prog_xve) ? K_XVE_WB_C256
					     : ((C == 256 && heads == 8 && !cl.no_e4m3) ? K_WB_C256 : -1)));
				if (wide_kid >= 0 && (M % 64) == 0 &&
				    m0->args[2].buf_id == m1->args[0].buf_id &&
				    m0->args[3].buf_id == m1->args[1].buf_id &&
				    m0->args[4].buf_id == m1->args[2].buf_id &&
				    m1->args[4].buf_id == m2->args[0].buf_id &&
				    m1->args[5].v.i32 == num_win * heads &&
				    m1->args[6].v.i32 == heads &&
				    m1->args[7].v.i32 == 1 && m1->args[8].v.i32 == 1 &&
				    m0->args[0].buf_id == m2->args[3].buf_id &&
				    (m2->args[8].v.u32 & 0x40000u) != 0u &&
				    m2->args[5].v.i32 == M && m2->args[6].v.i32 == C && m2->args[7].v.i32 == C &&
				    m0->args[9].v.i32 == m2->args[9].v.i32 &&
				    m0->args[10].v.i32 == m2->args[10].v.i32 &&
				    m0->args[11].v.i32 == m2->args[11].v.i32 &&
				    m0->args[12].v.i32 == m2->args[12].v.i32 &&
				    m0->args[13].v.i32 == m2->args[13].v.i32 &&
				    buf_dead_after(i + 3, m0->args[2].buf_id) &&
				    buf_dead_after(i + 3, m0->args[3].buf_id) &&
				    buf_dead_after(i + 3, m0->args[4].buf_id) &&
				    buf_dead_after(i + 3, m1->args[4].buf_id)) {
					struct cl_arg fa[14] = {
						m0->args[0], m0->args[1], m2->args[1], m2->args[2],
						m1->args[3], m2->args[4], m0->args[5],
						A_I32(num_win),
						m0->args[9], m0->args[10], m0->args[11], m0->args[12],
						m0->args[13], m2->args[8],
					};
					int fits = 1;
					if (wide_kid == K_XVE_WB_C256) {
						int qkv = ensure_xve_qkv(fa[1].buf_id, 256), bias = ensure_xve_bias(fa[4].buf_id);
						fits = qkv >= 0 && bias >= 0 && ((fa[13].v.u32 >> 8) & 0xFu) <= 1u;
						fa[1] = A_BUF(qkv); fa[4] = A_BUF(bias);
					}
					cl_kernel ck = fits ? clone_with_args(wide_kid, 14, fa) : NULL;
					if (ck) {
						cl.ReleaseKernel(n0->kern);
						cl.ReleaseKernel(n1->kern);
						cl.ReleaseKernel(n2->kern);
						struct cl_node merged;
						memset(&merged, 0, sizeof merged);
						merged.is_copy = 0;
						merged.kid = wide_kid;
						merged.kern = ck;
						merged.dim = 1;
						size_t lws0 = (size_t)heads * ((wide_kid == K_XVE_WB_C256 || wide_kid == K_WB_C256) ? 64u : 128u);
						merged.gws[0] = (size_t)num_win * lws0;
						merged.gws[1] = 1; merged.gws[2] = 1;
						merged.lws[0] = lws0;
						merged.lws[1] = 1; merged.lws[2] = 1;
						if (cl.profile)
							snprintf(merged.tag, sizeof merged.tag, "%dx%d C=%d",
								 m0->args[9].v.i32, m0->args[10].v.i32, C);
						emit_fused_node(&out_n, merged, 14, fa);
						i += 2;
						fused = 1;
					}
				}
			}
		}
		if (!fused) {
			if (out_n != i) {
				cl.rec_nodes[out_n] = cl.rec_nodes[i];
				cl.rec_meta[out_n] = cl.rec_meta[i];
			}
			out_n++;
		}
	}
	cl.rec_n = out_n;

	/* Pass 2: Absorb adjacent transition glue (Skip+Pool2 into WindowBlocks, Upsample+Add into C=32 Mega,
	 * and remaining E4M3+Pool2 pairs into unary_publish_pool2_v4). */
	out_n = 0;
	for (int i = 0; i < cl.rec_n; ++i) {
		int fused = 0;
		if (i + 2 < cl.rec_n &&
		    !cl.rec_nodes[i].is_copy && !cl.rec_nodes[i + 1].is_copy && !cl.rec_nodes[i + 2].is_copy) {
			const struct cl_node *n0 = &cl.rec_nodes[i];
			const struct cl_node *n1 = &cl.rec_nodes[i + 1];
			const struct cl_node *n2 = &cl.rec_nodes[i + 2];
			const struct cl_rec_meta *m0 = &cl.rec_meta[i];
			const struct cl_rec_meta *m1 = &cl.rec_meta[i + 1];
			const struct cl_rec_meta *m2 = &cl.rec_meta[i + 2];

			if (n0->kid == K_MEGA_FFN_WB && n1->kid == K_UNARY_E4M3_V4 && n2->kid == K_UNARY_POOL2_V4 &&
			    m0->nargs == 19 && m1->nargs == 3 && m2->nargs == 7 &&
			    (m0->args[18].v.u32 & 0x1F00u) == 0u &&
			    (m0->args[12].v.i32 & 1) == 0 && (m0->args[13].v.i32 & 1) == 0 &&
			    (m0->args[15].v.i32 & 1) == 0 && (m0->args[16].v.i32 & 1) == 0 &&
			    m0->args[7].buf_id == m1->args[0].buf_id &&
			    m0->args[7].buf_id == m2->args[0].buf_id &&
			    m1->args[2].v.u32 == (uint32_t)(m0->args[12].v.i32 * m0->args[13].v.i32 * 8) &&
			    m2->args[2].v.u32 == (uint32_t)(m0->args[12].v.i32 / 2) &&
			    m2->args[3].v.u32 == (uint32_t)(m0->args[13].v.i32 / 2) &&
			    m2->args[4].v.u32 == (uint32_t)m0->args[13].v.i32 &&
			    m2->args[5].v.u32 == 8u && m2->args[6].v.u32 == 0u &&
			    buf_dead_after(i + 3, m0->args[7].buf_id)) {
				struct cl_arg fa[19] = {
					m0->args[0], m0->args[1], m0->args[2], m0->args[3], m0->args[4],
					m0->args[5], m0->args[6], m1->args[1],
					m0->args[8], m0->args[9], m0->args[10], m2->args[1],
					m0->args[11], m0->args[12], m0->args[13], m0->args[14],
					m0->args[15], m0->args[16], m0->args[17],
				};
				cl_kernel ck = clone_with_args(K_MEGA_FFN_WB_POOL, 19, fa);
				if (ck) {
					cl.ReleaseKernel(n0->kern);
					cl.ReleaseKernel(n1->kern);
					cl.ReleaseKernel(n2->kern);
					struct cl_node merged = *n0;
					merged.kid = K_MEGA_FFN_WB_POOL;
					merged.kern = ck;
					if (cl.profile)
						snprintf(merged.tag, sizeof merged.tag, "%dx%d ffn+wb+pool",
							 m0->args[12].v.i32, m0->args[13].v.i32);
					emit_fused_node(&out_n, merged, 19, fa);
					i += 2;
					fused = 1;
				}
			} else if ((n0->kid == K_WB_C64 || n0->kid == K_WB_C128) &&
				   n1->kid == K_UNARY_E4M3_V4 && n2->kid == K_UNARY_POOL2_V4 &&
				   m0->nargs == 14 && m1->nargs == 3 && m2->nargs == 7) {
				int C = (n0->kid == K_WB_C64) ? 64 : 128;
				int H = m0->args[8].v.i32, W = m0->args[9].v.i32;
				int pkid = (n0->kid == K_WB_C64) ? K_WB_C64_POOL : K_WB_C128_POOL;
				if ((m0->args[13].v.u32 & 0x1F00u) == 0u &&
				    (H & 1) == 0 && (W & 1) == 0 &&
				    (m0->args[11].v.i32 & 1) == 0 && (m0->args[12].v.i32 & 1) == 0 &&
				    m0->args[3].buf_id == m1->args[0].buf_id &&
				    m0->args[3].buf_id == m2->args[0].buf_id &&
				    m1->args[2].v.u32 == (uint32_t)(H * W * (C / 4)) &&
				    m2->args[2].v.u32 == (uint32_t)(H / 2) &&
				    m2->args[3].v.u32 == (uint32_t)(W / 2) &&
				    m2->args[4].v.u32 == (uint32_t)W &&
				    m2->args[5].v.u32 == (uint32_t)(C / 4) && m2->args[6].v.u32 == 0u &&
				    buf_dead_after(i + 3, m0->args[3].buf_id)) {
					struct cl_arg fa[14] = {
						m0->args[0], m0->args[1], m0->args[2], m1->args[1],
						m0->args[4], m0->args[5], m0->args[6], m2->args[1],
						m0->args[7], m0->args[8], m0->args[9], m0->args[10],
						m0->args[11], m0->args[12],
					};
					cl_kernel ck = clone_with_args(pkid, 14, fa);
					if (ck) {
						cl.ReleaseKernel(n0->kern);
						cl.ReleaseKernel(n1->kern);
						cl.ReleaseKernel(n2->kern);
						struct cl_node merged = *n0;
						merged.kid = pkid;
						merged.kern = ck;
						if (cl.profile)
							snprintf(merged.tag, sizeof merged.tag, "%dx%d C=%d+pool", H, W, C);
						emit_fused_node(&out_n, merged, 14, fa);
						i += 2;
						fused = 1;
					}
				}
			}
		}
		if (!fused && i + 1 < cl.rec_n && !cl.rec_nodes[i].is_copy && !cl.rec_nodes[i + 1].is_copy) {
			const struct cl_node *n0 = &cl.rec_nodes[i];
			const struct cl_node *n1 = &cl.rec_nodes[i + 1];
			const struct cl_rec_meta *m0 = &cl.rec_meta[i];
			const struct cl_rec_meta *m1 = &cl.rec_meta[i + 1];

			if (n0->kid == K_UNARY_UPSAMPLE_ADD_V4 && n1->kid == K_MEGA_FFN_WB &&
			    m0->nargs == 11 && m1->nargs == 19 &&
			    m0->args[8].v.u32 == 8u && m0->args[10].v.i32 == 1 &&
			    (m0->args[9].v.u32 & 0x1F00u) == 0u &&
			    /* Four source pixels cover the window only for even x origins and widths. */
			    (m1->args[16].v.i32 & 1) == 0 && (m0->args[6].v.u32 & 1u) == 0u &&
			    m0->args[7].v.u32 >= m0->args[6].v.u32 / 2u &&
			    m1->args[17].v.i32 == 0 &&
			    m0->args[4].buf_id == m1->args[0].buf_id &&
			    m0->args[3].buf_id == m1->args[3].buf_id &&
			    m0->args[5].v.u32 == (uint32_t)m1->args[12].v.i32 &&
			    m0->args[6].v.u32 == (uint32_t)m1->args[13].v.i32 &&
			    m1->args[7].buf_id != m0->args[0].buf_id &&
			    m1->args[7].buf_id != m0->args[1].buf_id &&
			    (m1->args[7].buf_id == m0->args[4].buf_id ||
			     buf_dead_after(i + 2, m0->args[4].buf_id)) &&
			    (m1->args[7].buf_id == m0->args[3].buf_id ||
			     buf_dead_after(i + 2, m0->args[3].buf_id))) {
				struct cl_arg fa[21] = {
					m0->args[0], m0->args[1], m0->args[2],
					m1->args[1], m1->args[2], m1->args[4],
					m1->args[5], m1->args[6], m1->args[7],
					m1->args[8], m1->args[9], m1->args[10],
					m1->args[11], m1->args[12], m1->args[13],
					A_I32((int32_t)m0->args[7].v.u32),
					m1->args[14], m1->args[15], m1->args[16],
					m0->args[9], m1->args[18],
				};
				cl_kernel ck = clone_with_args(K_MEGA_UP_FFN_WB, 21, fa);
				if (ck) {
					cl.ReleaseKernel(n0->kern);
					cl.ReleaseKernel(n1->kern);
					struct cl_node merged = *n1;
					merged.kid = K_MEGA_UP_FFN_WB;
					merged.kern = ck;
					if (cl.profile)
						snprintf(merged.tag, sizeof merged.tag, "%dx%d up+ffn+wb",
							 m1->args[12].v.i32, m1->args[13].v.i32);
					emit_fused_node(&out_n, merged, 21, fa);
					i++;
					fused = 1;
				}
			} else if (n0->kid == K_UNARY_E4M3_V4 && n1->kid == K_UNARY_POOL2_V4 &&
				   m0->nargs == 3 && m1->nargs == 7 &&
				   m0->args[0].buf_id == m1->args[0].buf_id &&
				   m1->args[6].v.u32 == 0u &&
				   m1->args[4].v.u32 == m1->args[3].v.u32 * 2u &&
				   m0->args[2].v.u32 == m1->args[2].v.u32 * 2u * m1->args[4].v.u32 * m1->args[5].v.u32) {
				struct cl_arg fa[7] = {
					m0->args[0], m0->args[1], m1->args[1],
					m1->args[2], m1->args[3], m1->args[4], m1->args[5],
				};
				cl_kernel ck = clone_with_args(K_UNARY_PUB_POOL2_V4, 7, fa);
				if (ck) {
					cl.ReleaseKernel(n0->kern);
					cl.ReleaseKernel(n1->kern);
					struct cl_node merged = *n1;
					merged.kid = K_UNARY_PUB_POOL2_V4;
					merged.kern = ck;
					if (cl.profile)
						snprintf(merged.tag, sizeof merged.tag, "%ux%u pub+pool2",
							 m1->args[2].v.u32, m1->args[3].v.u32);
					emit_fused_node(&out_n, merged, 7, fa);
					i++;
					fused = 1;
				}
			}
		}
		if (!fused) {
			if (out_n != i) {
				cl.rec_nodes[out_n] = cl.rec_nodes[i];
				cl.rec_meta[out_n] = cl.rec_meta[i];
			}
			out_n++;
		}
	}
	cl.rec_n = out_n;
}

static int ensure_w_i8_blk(int w_buf, int N, int K, int packed_e4m3, int groups,
			   int *out_w, int *out_sc)
{
	if (w_buf < 0 || w_buf >= MAX_CL_BUFS || !cl.buf_live[w_buf]) return -1;
	if (cl.w_i8_blk[w_buf] >= 0 && cl.w_i8_sc[w_buf] >= 0) {
		*out_w = cl.w_i8_blk[w_buf];
		*out_sc = cl.w_i8_sc[w_buf];
		return 0;
	}
	size_t need = (size_t)groups * (size_t)N * (size_t)K * (size_t)(packed_e4m3 ? 1u : 2u);
	if (cl.buf_sz[w_buf] < need) return -1;
	int w = nr_cl_buf_create((uint64_t)groups * (uint64_t)N * (uint64_t)K);
	int sc = nr_cl_buf_create((uint64_t)groups * (uint64_t)N * 4ull);
	if (w < 0 || sc < 0) {
		if (w >= 0) nr_cl_buf_destroy(w);
		if (sc >= 0) nr_cl_buf_destroy(sc);
		return -1;
	}
	struct cl_arg aw[] = {
		A_BUF(w_buf), A_BUF(w), A_BUF(sc),
		A_I32(N), A_I32(K), A_I32(packed_e4m3),
	};
	cl_kernel ck = clone_with_args(K_PACK_W_I8_BLK, 6, aw);
	if (!ck) { nr_cl_buf_destroy(w); nr_cl_buf_destroy(sc); return -1; }
	size_t gws[2] = { (size_t)((N + 63) / 64) * 64u, (size_t)groups };
	size_t lws[2] = { 64u, 1u };
	cl_int err = cl.EnqueueNDRangeKernel(cl.q, ck, 2, NULL, gws, lws, 0, NULL, NULL);
	cl.ReleaseKernel(ck);
	if (err == CL_SUCCESS) err = cl.Finish(cl.q);
	if (err != CL_SUCCESS) {
		nr_cl_buf_destroy(w); nr_cl_buf_destroy(sc);
		return -1;
	}
	cl.w_i8_blk[w_buf] = w;
	cl.w_i8_sc[w_buf] = sc;
	*out_w = w;
	*out_sc = sc;
	return 0;
}

static void choose_i8_b32x64_wg(int M, int N, int SK, int *sg_m, int *sg_n)
{
	int tn = (N + 63) / 64;
	int tm = (M + 31) / 32;
	if (SK >= 2) {
		*sg_n = (tn >= 2) ? 2 : 1;
		*sg_m = (tm >= 2) ? 2 : 1;
	} else {
		*sg_n = (tn >= 4) ? 4 : ((tn >= 2) ? 2 : 1);
		*sg_m = (tm >= 2) ? 2 : 1;
	}
}

static int make_pack_rows_node(int src_buf, int dst_x, int dst_sx, int M, int K,
			       struct cl_node *out_nd, int *out_nargs, struct cl_arg *out_args)
{
	memset(out_nd, 0, sizeof *out_nd);
	out_nd->dim = 1;
	if (K <= 512) {
		struct cl_arg ax[5] = { A_BUF(src_buf), A_BUF(dst_x), A_BUF(dst_sx), A_I32(M), A_I32(K) };
		cl_kernel ck = clone_with_args(K_PACK_ROWS_I8_SHORT, 5, ax);
		if (!ck) return -1;
		out_nd->kid = K_PACK_ROWS_I8_SHORT;
		out_nd->kern = ck;
		out_nd->lws[0] = 128u;
		out_nd->gws[0] = (size_t)((M + 7) / 8) * 128u;
		out_nd->gws[1] = out_nd->gws[2] = 1u;
		out_nd->lws[1] = out_nd->lws[2] = 1u;
		*out_nargs = 5;
		memcpy(out_args, ax, sizeof ax);
	} else {
		struct cl_arg ax[3] = { A_BUF(src_buf), A_BUF(dst_x), A_BUF(dst_sx) };
		cl_kernel ck = clone_with_args(K_PACK_ROWS_I8_LONG, 3, ax);
		if (!ck) return -1;
		size_t lws = (size_t)(K / 256) * 16u;
		out_nd->kid = K_PACK_ROWS_I8_LONG;
		out_nd->kern = ck;
		out_nd->lws[0] = lws;
		out_nd->gws[0] = (size_t)M * lws;
		out_nd->gws[1] = out_nd->gws[2] = 1u;
		out_nd->lws[1] = out_nd->lws[2] = 1u;
		*out_nargs = 3;
		memcpy(out_args, ax, sizeof ax);
	}
	if (cl.profile) snprintf(out_nd->tag, sizeof out_nd->tag, "pack %dx%d", M, K);
	return 0;
}

/* Fast-mode Pass 3: rewrite large C=256/512/1024 projections to Blocked-B 32x64 W8A8 INT8 DPAS,
 * and fuse Bottleneck FFN_up -> FFN_down with per-64-col INT8 hidden activations (zero K=4096 pack!). */
static void optimize_fast_int8_graph(void)
{
	if (!cl.no_e4m3 || cl.rec_n < 40) return;
	const char *env_mask = getenv("XMX_CL_FAST_I8_MASK");
	int mask = (env_mask && *env_mask) ? atoi(env_mask) : 255; /* bits: 1=C1024, 2=C256_mix, 4=C256_qkv, 8=C512_mix, 16=C512_qkv, 32=FFN256, 64=FFN512, 128=QKV8B */
	if (mask <= 0) return;

	/* Pass A: determine max scratch sizes needed across rewritten nodes. */
	uint64_t max_x = 0, max_sx = 0, max_y = 0, max_sy = 0;
	for (int i = 0; i < cl.rec_n; ++i) {
		if (cl.rec_nodes[i].is_copy) continue;
		int id = cl.rec_nodes[i].kid;
		const struct cl_arg *a = cl.rec_meta[i].args;
		if (id == K_FFN_BRANCHED && a[5].v.i32 == 256 && a[6].v.i32 == 128 && a[7].v.i32 == 8) {
			uint64_t rows = (uint64_t)a[4].v.i32;
			if (rows * 256ull > max_x) max_x = rows * 256ull;
			if ((rows + 32ull) * 4ull > max_sx) max_sx = (rows + 32ull) * 4ull;
			continue;
		}
		int is_q = (id == K_QKV_VIT_E4M3 || id == K_QKV_VIT_E4M3_64X32 ||
			    id == K_QKV_WIN_FP16 || id == K_QKV_WIN_E4M3);
		int is_rev = (id == K_GEMM_E4M3_REV || id == K_GEMM_RES_REV_FP16);
		int is_plain = (id == K_GEMM_E4M3 || id == K_GEMM_E4M3_64X32 || id == K_GEMM_RES_FP16);
		if (!(is_q || is_rev || is_plain)) continue;
		int M = a[is_q ? 6 : 5].v.i32;
		int K = a[7].v.i32;
		int N = is_q ? (3 * K) : a[6].v.i32;
		if (M <= 0 || K < 256 || (K & 63) != 0 || (N & 63) != 0) continue;
		int rows = (id == K_QKV_WIN_FP16 || id == K_QKV_WIN_E4M3)
			   ? (a[9].v.i32 * a[10].v.i32) : M;
		uint64_t xb = (uint64_t)rows * (uint64_t)K;
		uint64_t sxb = ((uint64_t)rows + 32ull) * 4ull;
		if (xb > max_x) max_x = xb;
		if (sxb > max_sx) max_sx = sxb;
		if (is_plain && K == 1024 && N == 4096) {
			uint64_t yb = (uint64_t)M * (uint64_t)N;
			uint64_t syb = ((uint64_t)M * (uint64_t)(N / 64) + 16ull) * 4ull;
			if (yb > max_y) max_y = yb;
			if (syb > max_sy) max_sy = syb;
		}
	}
	if (!max_x) return;
	int x_buf = ensure_scratch_buf(&cl.i8_x_buf, &cl.i8_x_cap, max_x);
	int sx_buf = ensure_scratch_buf(&cl.i8_sx_buf, &cl.i8_sx_cap, max_sx);
	if (x_buf < 0 || sx_buf < 0) return;
	int y_buf = -1, sy_buf = -1;
	if (max_y) {
		y_buf = ensure_scratch_buf(&cl.i8_y_buf, &cl.i8_y_cap, max_y);
		sy_buf = ensure_scratch_buf(&cl.i8_sy_buf, &cl.i8_sy_cap, max_sy);
	}

	struct cl_node *out_nodes = (struct cl_node *)malloc(MAX_CL_NODES * sizeof *out_nodes);
	struct cl_rec_meta *out_meta = (struct cl_rec_meta *)malloc(MAX_CL_NODES * sizeof *out_meta);
	if (!out_nodes || !out_meta) { free(out_nodes); free(out_meta); return; }
	int out_n = 0;

	for (int i = 0; i < cl.rec_n; ++i) {
		struct cl_node nd = cl.rec_nodes[i];
		struct cl_rec_meta mt = cl.rec_meta[i];
		if (nd.is_copy || out_n + 4 >= MAX_CL_NODES) {
			out_nodes[out_n] = nd;
			out_meta[out_n] = mt;
			out_n++;
			continue;
		}
		int id = nd.kid;
		const struct cl_arg *a = mt.args;

		/* Wave 2C-1: High-reuse C=256 Branched FFN (256 rows/WG per group, INT8 W1 + FP16 W2!) */
		if ((mask & 32) && id == K_FFN_BRANCHED &&
		    a[5].v.i32 == 256 && a[6].v.i32 == 128 && a[7].v.i32 == 8 && a[4].v.i32 >= 8) {
			int M = a[4].v.i32;
			int w1i, sw1;
			if (ensure_w_i8_blk(a[1].buf_id, 128, 256, 0, 8, &w1i, &sw1) == 0) {
				struct cl_node pk_nd;
				struct cl_arg pk_a[MAX_CL_ARGS];
				int pk_na = 0;
				if (make_pack_rows_node(a[0].buf_id, x_buf, sx_buf, M, 256, &pk_nd, &pk_na, pk_a) == 0) {
					struct cl_arg fa[7] = {
						A_BUF(x_buf), A_BUF(sx_buf),
						A_BUF(w1i), A_BUF(sw1), a[2], a[3], A_I32(M),
					};
					cl_kernel ck = clone_with_args(K_FFN_BRANCHED_C256_I8, 7, fa);
					if (ck) {
						cl.ReleaseKernel(nd.kern);
						struct cl_node fn;
						memset(&fn, 0, sizeof fn);
						fn.kid = K_FFN_BRANCHED_C256_I8; fn.kern = ck; fn.dim = 2;
						fn.lws[0] = 128u; fn.lws[1] = 1u; fn.lws[2] = 1u;
						fn.gws[0] = (size_t)((M + 255) / 256) * 128u;
						fn.gws[1] = 8u; fn.gws[2] = 1u;
						if (cl.profile) snprintf(fn.tag, sizeof fn.tag, "M=%d C=256 ffn i8", M);
						out_nodes[out_n] = pk_nd;
						out_meta[out_n].nargs = pk_na; out_meta[out_n].copy_src_id = out_meta[out_n].copy_dst_id = -1;
						memcpy(out_meta[out_n].args, pk_a, (size_t)pk_na * sizeof(struct cl_arg));
						out_n++;
						out_nodes[out_n] = fn;
						out_meta[out_n].nargs = 7; out_meta[out_n].copy_src_id = out_meta[out_n].copy_dst_id = -1;
						memcpy(out_meta[out_n].args, fa, sizeof fa);
						out_n++;
						continue;
					}
					cl.ReleaseKernel(pk_nd.kern);
				}
			}
		}

		/* Wave 2C-2: Fused C=512 Split FFN (2x batched gemm_fp16 -> INT8 W1 + FP16 W2, ZERO hidden16 DRAM!) */
		if ((mask & 64) && id == K_GEMM_FP16 && nd.gws[2] == 8 &&
		    a[4].v.i32 == 256 && a[5].v.i32 == 64 && a[6].v.i32 == 64 && a[7].v.i32 == 64 * 256 &&
		    a[8].v.i32 == 256 && a[9].v.i32 == 512 && a[11].v.i32 == 2048 &&
		    a[12].v.i32 == 0 && a[13].v.i32 == 0 && a[14].v.i32 == 0 && a[15].v.u32 == 0x1200u &&
		    i + 1 < cl.rec_n && !cl.rec_nodes[i + 1].is_copy &&
		    cl.rec_nodes[i + 1].kid == K_GEMM_FP16 && cl.rec_nodes[i + 1].gws[2] == 8) {
			const struct cl_arg *b = cl.rec_meta[i + 1].args;
			int M = a[3].v.i32;
			if (M >= 8 && b[0].buf_id == a[2].buf_id && b[3].v.i32 == M &&
			    b[4].v.i32 == 64 && b[5].v.i32 == 256 && b[6].v.i32 == 256 && b[7].v.i32 == 256 * 64 &&
			    b[8].v.i32 == 64 && b[9].v.i32 == 2048 && b[11].v.i32 == 512 &&
			    b[12].v.i32 == 0 && b[13].v.i32 == 0 && b[14].v.i32 == 0 && b[15].v.u32 == 0x1100u &&
			    buf_dead_after(i + 2, a[2].buf_id)) {
				int w1i, sw1;
				if (ensure_w_i8_blk(a[1].buf_id, 256, 64, 0, 8, &w1i, &sw1) == 0) {
					struct cl_arg fa[6] = {
						a[0], A_BUF(w1i), A_BUF(sw1), b[1], b[2], A_I32(M),
					};
					cl_kernel ck = clone_with_args(K_FFN_SPLIT_C512_I8, 6, fa);
					if (ck) {
						cl.ReleaseKernel(nd.kern);
						cl.ReleaseKernel(cl.rec_nodes[i + 1].kern);
						struct cl_node fn;
						memset(&fn, 0, sizeof fn);
						fn.kid = K_FFN_SPLIT_C512_I8; fn.kern = ck; fn.dim = 2;
						fn.lws[0] = 128u; fn.lws[1] = 1u; fn.lws[2] = 1u;
						fn.gws[0] = (size_t)((M + 127) / 128) * 128u;
						fn.gws[1] = 8u; fn.gws[2] = 1u;
						if (cl.profile) snprintf(fn.tag, sizeof fn.tag, "M=%d C=512 split i8", M);
						out_nodes[out_n] = fn;
						out_meta[out_n].nargs = 6; out_meta[out_n].copy_src_id = out_meta[out_n].copy_dst_id = -1;
						memcpy(out_meta[out_n].args, fa, sizeof fa);
						out_n++;
						i++;
						continue;
					}
				}
			}
		}

		int is_win_q = (id == K_QKV_WIN_FP16 || id == K_QKV_WIN_E4M3);
		int is_vit_q = (id == K_QKV_VIT_E4M3 || id == K_QKV_VIT_E4M3_64X32);
		int is_q = is_win_q || is_vit_q;
		int is_rev = (id == K_GEMM_E4M3_REV || id == K_GEMM_RES_REV_FP16);
		int is_plain = (id == K_GEMM_E4M3 || id == K_GEMM_E4M3_64X32 || id == K_GEMM_RES_FP16);
		if (!(is_q || is_rev || is_plain)) {
			out_nodes[out_n] = nd;
			out_meta[out_n] = mt;
			out_n++;
			continue;
		}
		int M = a[is_q ? 6 : 5].v.i32;
		int K = a[7].v.i32;
		int N = is_q ? (3 * K) : a[6].v.i32;
		int bit = 0;
		if (K == 256 && (is_q || N == 256)) bit = is_q ? 4 : 2;
		else if (K == 512 && (is_q || N == 512)) bit = is_q ? 16 : 8;
		else if ((K == 1024 && (N == 1024 || N == 4096 || is_q)) || (K == 4096 && N == 1024)) bit = 1;

		if (!bit || !(mask & bit) || M < 8 || (M & 7) != 0 || (K & 63) != 0 || (N & 63) != 0) {
			out_nodes[out_n] = nd;
			out_meta[out_n] = mt;
			out_n++;
			continue;
		}

		/* Check fused FFN_up (M x 4096 x 1024, gate) -> FFN_down (M x 1024 x 4096, res) pair! */
		if (is_plain && K == 1024 && N == 4096 && y_buf >= 0 && sy_buf >= 0 &&
		    !(id == K_GEMM_E4M3 && a[10].v.i32 > 1) &&
		    ((a[8].v.u32 >> 8) & 0xFu) >= 2u && ((a[8].v.u32 >> 8) & 0xFu) <= 3u &&
		    (a[8].v.u32 & 0x20000u) == 0u &&
		    i + 1 < cl.rec_n && !cl.rec_nodes[i + 1].is_copy &&
		    (cl.rec_nodes[i + 1].kid == K_GEMM_E4M3 || cl.rec_nodes[i + 1].kid == K_GEMM_E4M3_64X32)) {
			const struct cl_node *n1 = &cl.rec_nodes[i + 1];
			const struct cl_rec_meta *m1 = &cl.rec_meta[i + 1];
			int d_split = (n1->kid == K_GEMM_E4M3 && m1->args[10].v.i32 > 1);
			int after_d = d_split ? (i + 3) : (i + 2);
			int d_ok = (m1->args[0].buf_id == a[2].buf_id &&
				    m1->args[5].v.i32 == M && m1->args[6].v.i32 == 1024 && m1->args[7].v.i32 == 4096 &&
				    (!d_split || (i + 2 < cl.rec_n && cl.rec_nodes[i + 2].kid == K_SPLITK_REDUCE)) &&
				    buf_dead_after(after_d, a[2].buf_id));
			if (d_ok) {
				int wu = -1, swu = -1, wd = -1, swd = -1;
				int up_packed = (id != K_GEMM_RES_FP16);
				if (ensure_w_i8_blk(a[1].buf_id, 4096, 1024, up_packed, 1, &wu, &swu) == 0 &&
				    ensure_w_i8_blk(m1->args[1].buf_id, 1024, 4096, 1, 1, &wd, &swd) == 0) {
					struct cl_node pk_nd;
					struct cl_arg pk_a[MAX_CL_ARGS];
					int pk_na = 0;
					if (make_pack_rows_node(a[0].buf_id, x_buf, sx_buf, M, 1024, &pk_nd, &pk_na, pk_a) == 0) {
						/* 1. FFN_up fused quantize -> (y_buf, sy_buf) */
						int sg_m, sg_n;
						choose_i8_b32x64_wg(M, 4096, 1, &sg_m, &sg_n);
						int gn = (4096 + 64 * sg_n - 1) / (64 * sg_n);
						int gm = (M + 32 * sg_m - 1) / (32 * sg_m);
						struct cl_arg au[11] = {
							A_BUF(x_buf), A_BUF(wu), A_BUF(sx_buf), A_BUF(swu),
							A_BUF(y_buf), A_BUF(sy_buf),
							A_I32(M), A_I32(4096), A_I32(1024), A_I32(sg_n), A_I32(1),
						};
						cl_kernel ku = clone_with_args(K_GEMM_I8_B32X64_QUP, 11, au);

						/* 2. Zero-spill FFN_down consuming blockwise-64 INT8 (y_buf, sy_buf):
						 *    M >= 384: b16x64 SK=1 (0.23 ms, ZERO splitk_reduce!)
						 *    M == 256: b32x32 SK=1 (0.086 ms, ZERO splitk_reduce!)
						 *    M <= 128: b32x32 SK=2 (0.051 ms + 0.004 ms reduce!) */
						const struct cl_arg *rd = d_split ? cl.rec_meta[i + 2].args : m1->args;
						int d_c = d_split ? rd[1].buf_id : rd[2].buf_id;
						int d_sk = d_split ? rd[2].buf_id : rd[3].buf_id;
						int d_co = d_split ? rd[3].buf_id : rd[4].buf_id;
						uint32_t d_fl = d_split ? rd[7].v.u32 : rd[8].v.u32;
						int use_16x64 = (M >= 384);
						int sk_new = (M <= 128) ? 2 : 1;
						int out_d = d_c;
						if (sk_new > 1) {
							out_d = ensure_splitk((uint64_t)sk_new * (uint64_t)M * 1024ull * 4ull);
							if (out_d < 0) { sk_new = 1; out_d = d_c; }
						}
						int d_kid = use_16x64 ? K_GEMM_I8_B16X64_BLK : K_GEMM_I8_B32X32_BLK;
						int d_tm = use_16x64 ? 16 : 32;
						int d_tn = use_16x64 ? 64 : 32;
						int d_sgm = use_16x64 ? 4 : ((M >= 64) ? 2 : 1);
						int d_sgn = 4;
						int d_swap = use_16x64 ? 1 : 0;
						int d_gn = (1024 + d_tn * d_sgn - 1) / (d_tn * d_sgn);
						int d_gm = (M + d_tm * d_sgm - 1) / (d_tm * d_sgm);
						struct cl_arg ad[14] = {
							A_BUF(y_buf), A_BUF(wd), A_BUF(sy_buf), A_BUF(swd),
							A_BUF(out_d), A_BUF(d_sk), A_BUF(d_co),
							A_I32(M), A_I32(1024), A_I32(4096), A_U32(d_fl),
							A_I32(d_sgn), A_I32(sk_new), A_I32(d_swap),
						};
						cl_kernel kd = clone_with_args(d_kid, 14, ad);
						struct cl_arg ar[8] = {
							A_BUF(out_d), A_BUF(d_c), A_BUF(d_sk), A_BUF(d_co),
							A_I32(M), A_I32(1024 / 4), A_I32(sk_new), A_U32(d_fl),
						};
						cl_kernel kr = (sk_new > 1 && kd != NULL) ? clone_with_args(K_SPLITK_REDUCE, 8, ar) : NULL;

						if (ku && kd && (sk_new == 1 || kr != NULL)) {
							cl.ReleaseKernel(nd.kern);
							cl.ReleaseKernel(n1->kern);
							if (d_split) cl.ReleaseKernel(cl.rec_nodes[i + 2].kern);

							/* Emit pack_rows */
							out_nodes[out_n] = pk_nd;
							out_meta[out_n].nargs = pk_na;
							out_meta[out_n].copy_src_id = out_meta[out_n].copy_dst_id = -1;
							memcpy(out_meta[out_n].args, pk_a, (size_t)pk_na * sizeof pk_a[0]);
							out_n++;

							/* Emit FFN_up_qup (swap_grid=1) */
							struct cl_node nu;
							memset(&nu, 0, sizeof nu);
							nu.kid = K_GEMM_I8_B32X64_QUP; nu.kern = ku; nu.dim = 2;
							nu.gws[0] = (size_t)gm * 16u * (size_t)sg_n; nu.gws[1] = (size_t)gn * (size_t)sg_m; nu.gws[2] = 1;
							nu.lws[0] = 16u * (size_t)sg_n; nu.lws[1] = (size_t)sg_m; nu.lws[2] = 1;
							if (cl.profile) snprintf(nu.tag, sizeof nu.tag, "%dx4096x1024 qup", M);
							out_nodes[out_n] = nu;
							out_meta[out_n].nargs = 11; out_meta[out_n].copy_src_id = out_meta[out_n].copy_dst_id = -1;
							memcpy(out_meta[out_n].args, au, sizeof au);
							out_n++;

							/* Emit zero-spill FFN_down_blk */
							struct cl_node ndn;
							memset(&ndn, 0, sizeof ndn);
							ndn.kid = d_kid; ndn.kern = kd; ndn.dim = 3;
							ndn.gws[0] = (size_t)(d_swap ? d_gm : d_gn) * 16u * (size_t)d_sgn; ndn.gws[1] = (size_t)(d_swap ? d_gn : d_gm) * (size_t)d_sgm; ndn.gws[2] = (size_t)sk_new;
							ndn.lws[0] = 16u * (size_t)d_sgn; ndn.lws[1] = (size_t)d_sgm; ndn.lws[2] = 1;
							if (cl.profile) snprintf(ndn.tag, sizeof ndn.tag, "%dx1024x4096 blk sk%d", M, sk_new);
							out_nodes[out_n] = ndn;
							out_meta[out_n].nargs = 14; out_meta[out_n].copy_src_id = out_meta[out_n].copy_dst_id = -1;
							memcpy(out_meta[out_n].args, ad, sizeof ad);
							out_n++;

							/* Emit Split-K reduce only when sk_new > 1 */
							if (sk_new > 1) {
								struct cl_node nr;
								memset(&nr, 0, sizeof nr);
								nr.kid = K_SPLITK_REDUCE; nr.kern = kr; nr.dim = 1;
								size_t total4 = (size_t)M * 256u;
								nr.lws[0] = 256u; nr.gws[0] = ((total4 + 255u) / 256u) * 256u;
								nr.gws[1] = nr.gws[2] = nr.lws[1] = nr.lws[2] = 1;
								if (cl.profile) snprintf(nr.tag, sizeof nr.tag, "%dx1024 sk%d", M, sk_new);
								out_nodes[out_n] = nr;
								out_meta[out_n].nargs = 8; out_meta[out_n].copy_src_id = out_meta[out_n].copy_dst_id = -1;
								memcpy(out_meta[out_n].args, ar, sizeof ar);
								out_n++;
							}

							i = after_d - 1;
							continue;
						}
						cl.ReleaseKernel(pk_nd.kern);
						if (ku) cl.ReleaseKernel(ku);
						if (kd) cl.ReleaseKernel(kd);
						if (kr) cl.ReleaseKernel(kr);
					}
				}
			}
		}

		/* Standalone INT8 projection (plain/residual, rev, ViT QKV, Window QKV) */
		int packed = (id != K_QKV_WIN_FP16 && id != K_GEMM_RES_FP16 && id != K_GEMM_RES_REV_FP16);
		int old_split = (id == K_GEMM_E4M3 && a[10].v.i32 > 1);
		if (old_split && !(i + 1 < cl.rec_n && cl.rec_nodes[i + 1].kid == K_SPLITK_REDUCE)) {
			out_nodes[out_n] = nd; out_meta[out_n] = mt; out_n++; continue;
		}
		int wi = -1, swi = -1;
		if (ensure_w_i8_blk(a[1].buf_id, N, K, packed, 1, &wi, &swi) != 0) {
			out_nodes[out_n] = nd; out_meta[out_n] = mt; out_n++; continue;
		}
		int pack_rows = is_win_q ? (a[9].v.i32 * a[10].v.i32) : M;
		struct cl_node pk_nd;
		struct cl_arg pk_a[MAX_CL_ARGS];
		int pk_na = 0;
		if (make_pack_rows_node(a[0].buf_id, x_buf, sx_buf, pack_rows, K, &pk_nd, &pk_na, pk_a) != 0) {
			out_nodes[out_n] = nd; out_meta[out_n] = mt; out_n++; continue;
		}

		struct cl_node main_nd, red_nd;
		memset(&main_nd, 0, sizeof main_nd);
		memset(&red_nd, 0, sizeof red_nd);
		struct cl_arg ma[MAX_CL_ARGS], ra[MAX_CL_ARGS];
		int mna = 0, rna = 0, has_red = 0, consumed_next = 0;

		if (is_vit_q) {
			int use_8b = 0;
			if ((mask & 128) && i + 1 < cl.rec_n && !cl.rec_nodes[i + 1].is_copy &&
			    cl.rec_nodes[i + 1].kid == K_GATTN) {
				const struct cl_arg *b = cl.rec_meta[i + 1].args;
				if (b[0].buf_id == a[2].buf_id && b[1].buf_id == a[3].buf_id &&
				    b[2].buf_id == a[4].buf_id && b[4].v.i32 == M && a[9].v.i32 == M &&
				    b[6].v.i32 == a[8].v.i32 && (M & 7) == 0 &&
				    buf_dead_after(i + 2, a[2].buf_id) &&
				    buf_dead_after(i + 2, a[3].buf_id) &&
				    buf_dead_after(i + 2, a[4].buf_id))
					use_8b = 1;
			}
			int sg_m, sg_n;
			choose_i8_b32x64_wg(M, N, 1, &sg_m, &sg_n);
			int gn = (N + 64 * sg_n - 1) / (64 * sg_n);
			int gm = (M + 32 * sg_m - 1) / (32 * sg_m);
			if (use_8b) {
				const struct cl_arg *b = cl.rec_meta[i + 1].args;
				struct cl_arg args[12] = {
					A_BUF(x_buf), A_BUF(wi), A_BUF(sx_buf), A_BUF(swi),
					a[2], a[3], a[4],
					A_I32(M), A_I32(K), a[8], A_I32(sg_n), A_I32(1),
				};
				struct cl_arg gargs[8] = {
					b[0], b[1], b[2], a[5], b[3], b[4], b[5], b[6],
				};
				main_nd.kern = clone_with_args(K_QKV_VIT_I8_8B, 12, args);
				main_nd.kid = K_QKV_VIT_I8_8B; main_nd.dim = 2;
				main_nd.gws[0] = (size_t)gm * 16u * (size_t)sg_n; main_nd.gws[1] = (size_t)gn * (size_t)sg_m; main_nd.gws[2] = 1;
				main_nd.lws[0] = 16u * (size_t)sg_n; main_nd.lws[1] = (size_t)sg_m; main_nd.lws[2] = 1;
				if (cl.profile) snprintf(main_nd.tag, sizeof main_nd.tag, "qkv_vit8 %dx%d", M, K);
				mna = 12; memcpy(ma, args, sizeof args);
				if (main_nd.kern) {
					red_nd = cl.rec_nodes[i + 1];
					if (cl.prog_xve && cl.kerns[K_XVE_GATTN_8B]) {
						red_nd.kern = clone_with_args(K_XVE_GATTN_8B, 8, gargs);
						red_nd.kid = K_XVE_GATTN_8B;
						red_nd.lws[0] = 64u;
						red_nd.gws[0] = (size_t)((M + 63) / 64) * 64u;
						if (cl.profile) snprintf(red_nd.tag, sizeof red_nd.tag, "xgattn8 %dx%d", M, a[8].v.i32);
					} else {
						red_nd.kern = clone_with_args(K_GATTN_8B, 8, gargs);
						red_nd.kid = K_GATTN_8B;
						if (cl.profile) snprintf(red_nd.tag, sizeof red_nd.tag, "gattn8 %dx%d", M, a[8].v.i32);
					}
					rna = 8; memcpy(ra, gargs, sizeof gargs);
					has_red = 1;
					consumed_next = 1;
				}
			} else {
				struct cl_arg args[14] = {
					A_BUF(x_buf), A_BUF(wi), A_BUF(sx_buf), A_BUF(swi),
					a[2], a[3], a[4], a[5],
					A_I32(M), A_I32(K), a[8], a[9], A_I32(sg_n), A_I32(1),
				};
				main_nd.kern = clone_with_args(K_QKV_VIT_I8_B32X64, 14, args);
				main_nd.kid = K_QKV_VIT_I8_B32X64; main_nd.dim = 2;
				main_nd.gws[0] = (size_t)gm * 16u * (size_t)sg_n; main_nd.gws[1] = (size_t)gn * (size_t)sg_m; main_nd.gws[2] = 1;
				main_nd.lws[0] = 16u * (size_t)sg_n; main_nd.lws[1] = (size_t)sg_m; main_nd.lws[2] = 1;
				if (cl.profile) snprintf(main_nd.tag, sizeof main_nd.tag, "qkv_vit %dx%d", M, K);
				mna = 14; memcpy(ma, args, sizeof args);
			}
		} else if (is_win_q) {
			int use_8b = 0;
			if ((mask & 128) && (M % 64) == 0 && i + 1 < cl.rec_n && !cl.rec_nodes[i + 1].is_copy &&
			    cl.rec_nodes[i + 1].kid == K_WATTN) {
				const struct cl_arg *b = cl.rec_meta[i + 1].args;
				if (b[0].buf_id == a[2].buf_id && b[1].buf_id == a[3].buf_id &&
				    b[2].buf_id == a[4].buf_id &&
				    b[5].v.i32 == (M / 64) * a[8].v.i32 &&
				    b[6].v.i32 == a[8].v.i32 && b[7].v.i32 == 1 && b[8].v.i32 == 1 &&
				    buf_dead_after(i + 2, a[2].buf_id) &&
				    buf_dead_after(i + 2, a[3].buf_id) &&
				    buf_dead_after(i + 2, a[4].buf_id))
					use_8b = 1;
			}
			if (use_8b) {
				const struct cl_arg *b = cl.rec_meta[i + 1].args;
				int tn = (N + 63) / 64, tm = (M + 31) / 32;
				int sg_n = (tn >= 2) ? 2 : 1;
				int sg_m = (tm >= 4) ? 4 : ((tm >= 2) ? 2 : 1);
				int gn = (tn + sg_n - 1) / sg_n;
				int gm = (tm + sg_m - 1) / sg_m;
				struct cl_arg args[17] = {
					A_BUF(x_buf), A_BUF(wi), A_BUF(sx_buf), A_BUF(swi),
					a[2], a[3], a[4],
					A_I32(M), A_I32(K), a[8], a[9], a[10], a[11], a[12], a[13],
					A_I32(sg_n), A_I32(0),
				};
				struct cl_arg wargs[8] = {
					b[0], b[1], b[2], b[3], a[5], b[4], b[5], b[6],
				};
				main_nd.kern = clone_with_args(K_QKV_WIN_I8_8B, 17, args);
				main_nd.kid = K_QKV_WIN_I8_8B; main_nd.dim = 2;
				main_nd.gws[0] = (size_t)gn * 16u * (size_t)sg_n; main_nd.gws[1] = (size_t)gm * (size_t)sg_m; main_nd.gws[2] = 1;
				main_nd.lws[0] = 16u * (size_t)sg_n; main_nd.lws[1] = (size_t)sg_m; main_nd.lws[2] = 1;
				if (cl.profile) snprintf(main_nd.tag, sizeof main_nd.tag, "qkv_win8 %dx%d", M, K);
				mna = 17; memcpy(ma, args, sizeof args);
				if (main_nd.kern) {
					red_nd = cl.rec_nodes[i + 1];
					red_nd.kern = clone_with_args(K_WATTN_8B, 8, wargs);
					red_nd.kid = K_WATTN_8B;
					if (cl.profile) snprintf(red_nd.tag, sizeof red_nd.tag, "wattn8 %dx%d", M / 64, a[8].v.i32);
					rna = 8; memcpy(ra, wargs, sizeof wargs);
					has_red = 1;
					consumed_next = 1;
				}
			} else {
				int sg_m, sg_n;
				choose_i8_b32x64_wg(M, N, 1, &sg_m, &sg_n);
				int gn = (N + 64 * sg_n - 1) / (64 * sg_n);
				int gm = (M + 32 * sg_m - 1) / (32 * sg_m);
				struct cl_arg args[18] = {
					A_BUF(x_buf), A_BUF(wi), A_BUF(sx_buf), A_BUF(swi),
					a[2], a[3], a[4], a[5],
					A_I32(M), A_I32(K), a[8], a[9], a[10], a[11], a[12], a[13],
					A_I32(sg_n), A_I32(1),
				};
				main_nd.kern = clone_with_args(K_QKV_WIN_I8_B32X64, 18, args);
				main_nd.kid = K_QKV_WIN_I8_B32X64; main_nd.dim = 2;
				main_nd.gws[0] = (size_t)gm * 16u * (size_t)sg_n; main_nd.gws[1] = (size_t)gn * (size_t)sg_m; main_nd.gws[2] = 1;
				main_nd.lws[0] = 16u * (size_t)sg_n; main_nd.lws[1] = (size_t)sg_m; main_nd.lws[2] = 1;
				if (cl.profile) snprintf(main_nd.tag, sizeof main_nd.tag, "qkv_win %dx%d", M, K);
				mna = 18; memcpy(ma, args, sizeof args);
			}
		} else if (is_rev) {
			int sg_m, sg_n;
			choose_i8_b32x64_wg(M, N, 1, &sg_m, &sg_n);
			int gn = (N + 64 * sg_n - 1) / (64 * sg_n);
			int gm = (M + 32 * sg_m - 1) / (32 * sg_m);
			struct cl_arg args[18] = {
				A_BUF(x_buf), A_BUF(wi), A_BUF(sx_buf), A_BUF(swi),
				a[2], a[3], a[4],
				A_I32(M), A_I32(N), A_I32(K), a[8],
				a[9], a[10], a[11], a[12], a[13],
				A_I32(sg_n), A_I32(0),
			};
			main_nd.kern = clone_with_args(K_GEMM_I8_REV_B32X64, 18, args);
			main_nd.kid = K_GEMM_I8_REV_B32X64; main_nd.dim = 2;
			main_nd.gws[0] = (size_t)gn * 16u * (size_t)sg_n; main_nd.gws[1] = (size_t)gm * (size_t)sg_m; main_nd.gws[2] = 1;
			main_nd.lws[0] = 16u * (size_t)sg_n; main_nd.lws[1] = (size_t)sg_m; main_nd.lws[2] = 1;
			if (cl.profile) snprintf(main_nd.tag, sizeof main_nd.tag, "rev %dx%dx%d", M, N, K);
			mna = 18; memcpy(ma, args, sizeof args);
		} else {
			const struct cl_arg *r = old_split ? cl.rec_meta[i + 1].args : a;
			int dst_c = old_split ? r[1].buf_id : r[2].buf_id;
			int dst_sk = old_split ? r[2].buf_id : r[3].buf_id;
			int dst_co = old_split ? r[3].buf_id : r[4].buf_id;
			uint32_t fl = old_split ? r[7].v.u32 : r[8].v.u32;
			int sk_new = (K >= 4096) ? ((M <= 128) ? 4 : 2) : 1;
			int swap_g = (N > K && sk_new == 1) ? 1 : 0;
			int sg_m, sg_n;
			choose_i8_b32x64_wg(M, N, sk_new, &sg_m, &sg_n);
			int gn = (N + 64 * sg_n - 1) / (64 * sg_n);
			int gm = (M + 32 * sg_m - 1) / (32 * sg_m);
			int out_b = dst_c;
			if (sk_new > 1) {
				out_b = ensure_splitk((uint64_t)sk_new * (uint64_t)M * (uint64_t)N * 4ull);
				if (out_b < 0) sk_new = 1, out_b = dst_c;
			}
			struct cl_arg args[14] = {
				A_BUF(x_buf), A_BUF(wi), A_BUF(sx_buf), A_BUF(swi),
				A_BUF(out_b), A_BUF(dst_sk), A_BUF(dst_co),
				A_I32(M), A_I32(N), A_I32(K), A_U32(fl),
				A_I32(sg_n), A_I32(sk_new), A_I32(swap_g),
			};
			main_nd.kern = clone_with_args(K_GEMM_I8_B32X64, 14, args);
			main_nd.kid = K_GEMM_I8_B32X64; main_nd.dim = 3;
			main_nd.gws[0] = (size_t)(swap_g ? gm : gn) * 16u * (size_t)sg_n;
			main_nd.gws[1] = (size_t)(swap_g ? gn : gm) * (size_t)sg_m;
			main_nd.gws[2] = (size_t)sk_new;
			main_nd.lws[0] = 16u * (size_t)sg_n; main_nd.lws[1] = (size_t)sg_m; main_nd.lws[2] = 1;
			if (cl.profile) snprintf(main_nd.tag, sizeof main_nd.tag, "%dx%dx%d sk%d", M, N, K, sk_new);
			mna = 14; memcpy(ma, args, sizeof args);
			if (sk_new > 1 && main_nd.kern) {
				struct cl_arg rargs[8] = {
					A_BUF(out_b), A_BUF(dst_c), A_BUF(dst_sk), A_BUF(dst_co),
					A_I32(M), A_I32(N / 4), A_I32(sk_new), A_U32(fl),
				};
				red_nd.kern = clone_with_args(K_SPLITK_REDUCE, 8, rargs);
				red_nd.kid = K_SPLITK_REDUCE; red_nd.dim = 1;
				size_t total4 = (size_t)M * (size_t)(N / 4);
				red_nd.lws[0] = 256u; red_nd.gws[0] = ((total4 + 255u) / 256u) * 256u;
				red_nd.gws[1] = red_nd.gws[2] = red_nd.lws[1] = red_nd.lws[2] = 1;
				if (cl.profile) snprintf(red_nd.tag, sizeof red_nd.tag, "%dx%d sk%d", M, N, sk_new);
				rna = 8; memcpy(ra, rargs, sizeof rargs);
				has_red = 1;
			}
		}

		if (main_nd.kern && (!has_red || red_nd.kern)) {
			cl.ReleaseKernel(nd.kern);
			if (old_split || consumed_next) cl.ReleaseKernel(cl.rec_nodes[i + 1].kern);
			out_nodes[out_n] = pk_nd;
			out_meta[out_n].nargs = pk_na; out_meta[out_n].copy_src_id = out_meta[out_n].copy_dst_id = -1;
			memcpy(out_meta[out_n].args, pk_a, (size_t)pk_na * sizeof pk_a[0]);
			out_n++;
			out_nodes[out_n] = main_nd;
			out_meta[out_n].nargs = mna; out_meta[out_n].copy_src_id = out_meta[out_n].copy_dst_id = -1;
			memcpy(out_meta[out_n].args, ma, (size_t)mna * sizeof ma[0]);
			out_n++;
			if (has_red) {
				out_nodes[out_n] = red_nd;
				out_meta[out_n].nargs = rna; out_meta[out_n].copy_src_id = out_meta[out_n].copy_dst_id = -1;
				memcpy(out_meta[out_n].args, ra, (size_t)rna * sizeof ra[0]);
				out_n++;
			}
			if (old_split || consumed_next) i++;
		} else {
			cl.ReleaseKernel(pk_nd.kern);
			if (main_nd.kern) cl.ReleaseKernel(main_nd.kern);
			if (red_nd.kern) cl.ReleaseKernel(red_nd.kern);
			out_nodes[out_n] = nd;
			out_meta[out_n] = mt;
			out_n++;
		}
	}

	memcpy(cl.rec_nodes, out_nodes, (size_t)out_n * sizeof *out_nodes);
	memcpy(cl.rec_meta, out_meta, (size_t)out_n * sizeof *out_meta);
	cl.rec_n = out_n;
	free(out_nodes);
	free(out_meta);
}

/* A plain unbatched gemm_fp16 of M rows by K inputs to N outputs, contiguous on every side. The levels are
 * padded at the bottom, so the decoder's may project more rows than the level above reads. */
static int is_projection(int i, int M, int K, int N, uint32_t flags)
{
	if (i < 0 || i >= cl.rec_n || cl.rec_nodes[i].is_copy || cl.rec_nodes[i].kid != K_GEMM_FP16) return 0;
	const struct cl_arg *g = cl.rec_meta[i].args;
	return cl.rec_nodes[i].gws[2] <= 1 && (g[3].v.i32 == M || (!flags && g[3].v.i32 > M)) && g[4].v.i32 == N && g[5].v.i32 == K &&
	       g[9].v.i32 == K && g[10].v.i32 == N && g[11].v.i32 == N &&
	       g[12].v.i32 == 0 && g[13].v.i32 == 0 && g[14].v.i32 == 0 && g[15].v.u32 == flags;
}

/* Replace nodes first..last by one, and close the gap. */
static void merge_nodes(int first, int last, int kid, cl_kernel ck, size_t gws, size_t lws, int nargs,
			const struct cl_arg *args)
{
	for (int i = first; i <= last; ++i) cl.ReleaseKernel(cl.rec_nodes[i].kern);
	struct cl_node *nd = &cl.rec_nodes[first];
	memset(nd, 0, sizeof *nd);
	nd->kid = kid;
	nd->kern = ck;
	nd->dim = 1;
	nd->gws[0] = gws; nd->gws[1] = nd->gws[2] = 1;
	nd->lws[0] = lws; nd->lws[1] = nd->lws[2] = 1;
	struct cl_rec_meta *mt = &cl.rec_meta[first];
	mt->nargs = nargs;
	mt->copy_src_id = mt->copy_dst_id = -1;
	memcpy(mt->args, args, (size_t)nargs * sizeof args[0]);
	int gone = last - first;
	for (int i = last + 1; i < cl.rec_n; ++i) {
		cl.rec_nodes[i - gone] = cl.rec_nodes[i];
		cl.rec_meta[i - gone] = cl.rec_meta[i];
	}
	cl.rec_n -= gone;
}

/* From node `start` on, the reads of what is now in buffer `from` go to `to`, up to the node that next writes
 * `from`. Changes nothing and returns 0 where no node reads it, so something outside does, and where a reader
 * is none of the C = 32 kernels: arg_is_write_only names every output of theirs, and `to` holds one image. */
static int rename_reads(int start, int from, int to)
{
	int end = cl.rec_n, reads = 0;
	for (int j = start; j < end; ++j) {
		const struct cl_rec_meta *mt = &cl.rec_meta[j];
		if (cl.rec_nodes[j].is_copy) {
			if (mt->copy_src_id == from) return 0;
			if (mt->copy_dst_id == from) end = j;
			continue;
		}
		for (int k = 0; k < mt->nargs; ++k) {
			if (!mt->args[k].is_buf || mt->args[k].buf_id != from) continue;
			int kid = cl.rec_nodes[j].kid;
			if (arg_is_write_only(kid, k)) { end = j + 1; continue; }
			if (kid != K_MEGA_FFN_WB && kid != K_MEGA_UP_FFN_WB && kid != K_MEGA_MERGE_HEAD) return 0;
			++reads;
		}
	}
	if (!reads) return 0;
	for (int j = start; j < end; ++j) {
		struct cl_rec_meta *mt = &cl.rec_meta[j];
		for (int k = 0; !cl.rec_nodes[j].is_copy && k < mt->nargs; ++k) {
			if (!mt->args[k].is_buf || mt->args[k].buf_id != from ||
			    arg_is_write_only(cl.rec_nodes[j].kid, k)) continue;
			mt->args[k] = A_BUF(to);
			cl.SetKernelArg(cl.rec_nodes[j].kern, (cl_uint)k, sizeof(cl_mem), &cl.bufs[to]);
		}
	}
	return 1;
}

/* Fast-mode pass: the transitions between levels into the kernels beside them. The projections and the 2x
 * upsampling otherwise pass whole images through memory, the decoder's in float. */
static void fuse_fast_transitions(void)
{
	if (!cl.prog_xve) return;
	int img_used = 0;
	for (int i = 0; i + 1 < cl.rec_n; ++i) {
		if (cl.rec_nodes[i].is_copy) continue;
		int id = cl.rec_nodes[i].kid;
		const struct cl_arg *a = cl.rec_meta[i].args, *b = cl.rec_meta[i + 1].args;
		if (id == K_MEGA_FFN_WB_POOL && is_projection(i + 1, a[13].v.i32 / 2 * (a[14].v.i32 / 2), 32, 64, 0x1100u) &&
		    b[0].buf_id == a[11].buf_id && buf_dead_after(i + 2, a[11].buf_id) && b[2].buf_id != a[11].buf_id &&
		    b[2].buf_id != a[0].buf_id && b[2].buf_id != a[3].buf_id && b[2].buf_id != a[7].buf_id) {
			int w2 = ensure_xve_w2(a[2].buf_id), qkv = ensure_xve_qkv(a[5].buf_id, 32), bias = ensure_xve_bias(a[8].buf_id);
			struct cl_arg fa[20];
			memcpy(fa, a, 19 * sizeof a[0]);
			fa[2] = A_BUF(w2); fa[5] = A_BUF(qkv); fa[8] = A_BUF(bias);
			fa[11] = b[2];
			fa[19] = b[1];
			cl_kernel ck = (w2 < 0 || qkv < 0 || bias < 0) ? NULL : clone_with_args(K_XVE_FFN_WB_DOWN, 20, fa);
			if (ck) merge_nodes(i, i + 1, K_XVE_FFN_WB_DOWN, ck, (size_t)a[12].v.i32 * 64u, 64u, 20, fa);
		} else if (id == K_GEMM_FP16 && !cl.rec_nodes[i + 1].is_copy && cl.rec_nodes[i + 1].kid == K_MEGA_UP_FFN_WB &&
			   b[0].buf_id == a[2].buf_id && (b[17].v.i32 & 1) == 0 && (b[18].v.i32 & 1) == 0 &&
			   (b[13].v.i32 & 1) == 0 && (b[14].v.i32 & 1) == 0 && b[15].v.i32 == b[14].v.i32 / 2 &&
			   ((b[20].v.u32 >> 8) & 0xFu) <= 1u &&
			   is_projection(i, b[13].v.i32 / 2 * b[15].v.i32, 64, 32, 0u) && buf_dead_after(i + 2, a[2].buf_id)) {
			int w2 = ensure_xve_w2(b[4].buf_id), qkv = ensure_xve_qkv(b[6].buf_id, 32), bias = ensure_xve_bias(b[9].buf_id);
			if (w2 < 0 || qkv < 0 || bias < 0) continue;
			struct cl_arg fa[22];
			memcpy(fa, b, 21 * sizeof b[0]);
			fa[0] = a[0];
			fa[4] = A_BUF(w2); fa[6] = A_BUF(qkv); fa[9] = A_BUF(bias);
			fa[21] = a[1];
			/* The graph's owner reuses the projected image for the result. The pass between them kept
			 * the two apart; now the result needs a buffer of its own, and there is one a graph. */
			int out = b[8].buf_id, img = -1;
			if (out == a[0].buf_id) {
				if (img_used || (img = ensure_scratch_buf(&cl.xve_img_buf, &cl.xve_img_cap,
						(uint64_t)b[13].v.i32 * (uint64_t)b[14].v.i32 * 128u)) < 0) continue;
				fa[8] = A_BUF(img);
			}
			cl_kernel ck = clone_with_args(K_XVE_PROJ_UP_FFN_WB, 22, fa);
			if (ck && img >= 0 && !rename_reads(i + 2, out, img)) { cl.ReleaseKernel(ck); ck = NULL; }
			img_used |= ck && img >= 0;
			if (ck) merge_nodes(i, i + 1, K_XVE_PROJ_UP_FFN_WB, ck, (size_t)b[12].v.i32 * 64u, 64u, 22, fa);
		} else if (id == K_GEMM_FP16 && i + 2 < cl.rec_n && !cl.rec_nodes[i + 1].is_copy && !cl.rec_nodes[i + 2].is_copy &&
			   cl.rec_nodes[i + 1].kid == K_UNARY_UPSAMPLE_ADD_V4 &&
			   (cl.rec_nodes[i + 2].kid == K_FFN_MIX_C64 || cl.rec_nodes[i + 2].kid == K_FFN_MIX_C128 ||
			    cl.rec_nodes[i + 2].kid == K_XVE_FFN_MIX_C256)) {
			/* projection -> up + skip * factor, rounded -> branched feed-forward and mix */
			const struct cl_arg *f = cl.rec_meta[i + 2].args;
			int fkid = cl.rec_nodes[i + 2].kid;
			int C = fkid == K_FFN_MIX_C64 ? 64 : (fkid == K_FFN_MIX_C128 ? 128 : 256);
			int H = b[5].v.i32, W = b[6].v.i32;
			if (b[0].buf_id != a[2].buf_id || f[0].buf_id != b[3].buf_id || b[8].v.i32 * 4 != C ||
			    b[10].v.i32 != 0 || (b[9].v.u32 & 0x11F00u) != 0x11100u || ((f[7].v.u32 >> 8) & 0xFu) > 1u ||
			    (H & 1) || (W & 7) || b[7].v.i32 != W / 2 || f[6].v.i32 != H * W ||
			    !is_projection(i, H / 2 * (W / 2), 2 * C, C, 0u) ||
			    !buf_dead_after(i + 3, a[2].buf_id) || !buf_dead_after(i + 3, b[3].buf_id) ||
			    f[4].buf_id == a[0].buf_id || f[4].buf_id == b[1].buf_id)
				continue;
			int w2 = C == 256 ? f[2].buf_id : ensure_xve_w2(f[2].buf_id); /* C = 256 has it already */
			struct cl_arg fa[12] = {
				a[0], a[1], b[1], b[2], f[1], A_BUF(w2), f[3], f[4], f[5], A_I32(H), A_I32(W), f[7],
			};
			int kid = C == 64 ? K_XVE_UP_FFN_MIX_C64 : (C == 128 ? K_XVE_UP_FFN_MIX_C128 : K_XVE_UP_FFN_MIX_C256);
			cl_kernel ck = w2 < 0 ? NULL : clone_with_args(kid, 12, fa);
			size_t lws = 16u * (size_t)(C / 32);
			if (ck) merge_nodes(i, i + 2, kid, ck, (size_t)(H / 2) * (size_t)(W / 8) * lws, lws, 12, fa);
		}
	}
}

/* Fast-mode pass: the C = 32, 64 and 128 nodes to the sixteen-row kernels of xe2_fast_xve.cl. They take the
 * same arguments, with derived weights in three places. A node whose geometry they do not cover stays. */
static void optimize_fast_xve_graph(void)
{
	if (!cl.prog_xve) return;
	static const struct { int from, to, w2, qkv, bias, pad, size, flags, C; } map[] = {
		/*                                        W2 qkv bias pad  H  flags C */
		{ K_MEGA_STEM_POOL,   K_XVE_STEM_POOL,     3,  5,  8, -1, 13, -1,  32 },
		{ K_MEGA_MERGE_HEAD,  K_XVE_MERGE_HEAD,    4,  6,  9, 18, 14, -1,  32 },
		{ K_MEGA_FFN_WB,      K_XVE_FFN_WB,        2,  5,  8, -1, 12, 18,  32 },
		{ K_MEGA_FFN_WB_POOL, K_XVE_FFN_WB_POOL,   2,  5,  8, 16, 13, -1,  32 },
		{ K_MEGA_UP_FFN_WB,   K_XVE_UP_FFN_WB,     4,  6,  9, 17, 13, 20,  32 },
		{ K_FFN_MIX_C64,      K_XVE_FFN_MIX_C64,   2, -1, -1, -1, -1,  7,  64 },
		{ K_FFN_MIX_C128,     K_XVE_FFN_MIX_C128,  2, -1, -1, -1, -1,  7, 128 },
		{ K_WB_C64,           K_XVE_WB_C64,       -1,  1,  4, -1,  8, 13,  64 },
		{ K_WB_C128,          K_XVE_WB_C128,      -1,  1,  4, -1,  8, 13, 128 },
		{ K_WB_C64_POOL,      K_XVE_WB_C64_POOL,  -1,  1,  4, 12,  9, -1,  64 },
		{ K_WB_C128_POOL,     K_XVE_WB_C128_POOL, -1,  1,  4, 12,  9, -1, 128 },
	};
	for (int i = 0; i < cl.rec_n; ++i) {
		struct cl_node *nd = &cl.rec_nodes[i];
		struct cl_rec_meta *mt = &cl.rec_meta[i];
		if (nd->is_copy) continue;
		size_t m = 0;
		while (m < sizeof map / sizeof map[0] && map[m].from != nd->kid) ++m;
		if (m == sizeof map / sizeof map[0]) continue;
		struct cl_arg a[MAX_CL_ARGS];
		memcpy(a, mt->args, (size_t)mt->nargs * sizeof a[0]);
		/* Clamp or nothing at the output; both pixel rows of a strip over one row of the half size. */
		if (map[m].flags >= 0 && ((a[map[m].flags].v.u32 >> 8) & 0xFu) > 1u) continue;
		if (map[m].pad >= 0 && ((a[map[m].pad].v.i32 | a[map[m].pad + 1].v.i32 |
					 a[map[m].size].v.i32 | a[map[m].size + 1].v.i32) & 1)) continue;
		if (nd->kid == K_MEGA_MERGE_HEAD &&
		    (a[16].v.i32 < a[15].v.i32 / 2 || (a[20].v.i32 == 4 && (a[15].v.i32 & 3)))) continue;
		int w2 = 0, qkv = 0, bias = 0;
		if (map[m].w2 >= 0) a[map[m].w2] = A_BUF(w2 = ensure_xve_w2(a[map[m].w2].buf_id));
		if (map[m].qkv >= 0) a[map[m].qkv] = A_BUF(qkv = ensure_xve_qkv(a[map[m].qkv].buf_id, (uint32_t)map[m].C));
		if (map[m].bias >= 0) a[map[m].bias] = A_BUF(bias = ensure_xve_bias(a[map[m].bias].buf_id));
		if (w2 < 0 || qkv < 0 || bias < 0) continue;
		cl_kernel ck = clone_with_args(map[m].to, mt->nargs, a);
		if (!ck) continue;
		size_t groups = nd->gws[0] / nd->lws[0], lws = 64u * (size_t)(map[m].C / 32); /* four strips a head */
		if (map[m].qkv < 0) {                                       /* sixteen rows of M, a subgroup a branch */
			groups = ((size_t)a[6].v.i32 + 15u) / 16u;
			lws = 16u * (size_t)(map[m].C / 32);
		}
		cl.ReleaseKernel(nd->kern);
		nd->kid = map[m].to;
		nd->kern = ck;
		nd->lws[0] = lws;
		nd->gws[0] = groups * lws;
		memcpy(mt->args, a, (size_t)mt->nargs * sizeof a[0]);
	}
}

/* Exact-mode pass: fuse C32->C64 downsample projection into the adjacent
 * 8-row C=32 mega_ffn_window_c32_pool kernel, and fuse C=512 Split FFN pairs
 * (batched 64->256 gate + 256->64 E4M3) to eliminate intermediate DRAM passes. */
static void fuse_exact_transitions(void)
{
	if (cl.no_e4m3) return;
	const char *disable = getenv("XMX_CL_NO_MEGA");
	if (disable && *disable && strcmp(disable, "0") != 0) return;
	for (int i = 0; i + 1 < cl.rec_n; ++i) {
		if (cl.rec_nodes[i].is_copy) continue;
		int id = cl.rec_nodes[i].kid;
		const struct cl_arg *a = cl.rec_meta[i].args, *b = cl.rec_meta[i + 1].args;
		if (id == K_MEGA_FFN_WB_POOL &&
		    is_projection(i + 1, a[13].v.i32 / 2 * (a[14].v.i32 / 2), 32, 64, 0x1100u) &&
		    b[0].buf_id == a[11].buf_id && buf_dead_after(i + 2, a[11].buf_id) &&
		    b[2].buf_id != a[11].buf_id && b[2].buf_id != a[0].buf_id &&
		    b[2].buf_id != a[3].buf_id && b[2].buf_id != a[7].buf_id) {
			struct cl_arg fa[20];
			memcpy(fa, a, 19 * sizeof a[0]);
			fa[11] = b[2];
			fa[19] = b[1];
			cl_kernel ck = clone_with_args(K_MEGA_FFN_WB_DOWN, 20, fa);
			if (ck) {
				merge_nodes(i, i + 1, K_MEGA_FFN_WB_DOWN, ck,
					    (size_t)a[12].v.i32 * 128u, 128u, 20, fa);
				if (cl.profile)
					snprintf(cl.rec_nodes[i].tag, sizeof cl.rec_nodes[i].tag,
						 "%dx%d ffn+wb+down", a[13].v.i32, a[14].v.i32);
			}
		} else if (id == K_GEMM_FP16 && cl.rec_nodes[i].gws[2] == 8 &&
			   a[4].v.i32 == 256 && a[5].v.i32 == 64 && a[6].v.i32 == 64 &&
			   a[7].v.i32 == 64 * 256 && a[8].v.i32 == 256 && a[9].v.i32 == 512 &&
			   a[10].v.i32 == 256 && a[11].v.i32 == 2048 &&
			   a[12].v.i32 == 0 && a[13].v.i32 == 0 && a[14].v.i32 == 0 &&
			   a[15].v.u32 == 0x1200u &&
			   !cl.rec_nodes[i + 1].is_copy &&
			   cl.rec_nodes[i + 1].kid == K_GEMM_FP16 && cl.rec_nodes[i + 1].gws[2] == 8) {
			int M = a[3].v.i32;
			if (M >= 8 && b[0].buf_id == a[2].buf_id && b[3].v.i32 == M &&
			    b[4].v.i32 == 64 && b[5].v.i32 == 256 && b[6].v.i32 == 256 &&
			    b[7].v.i32 == 256 * 64 && b[8].v.i32 == 64 && b[9].v.i32 == 2048 &&
			    b[10].v.i32 == 64 && b[11].v.i32 == 512 &&
			    b[12].v.i32 == 0 && b[13].v.i32 == 0 && b[14].v.i32 == 0 &&
			    b[15].v.u32 == 0x1100u &&
			    buf_dead_after(i + 2, a[2].buf_id)) {
				struct cl_arg fa[5] = { a[0], a[1], b[1], b[2], A_I32(M) };
				cl_kernel ck = clone_with_args(K_FFN_SPLIT_C512, 5, fa);
				if (ck) {
					merge_nodes(i, i + 1, K_FFN_SPLIT_C512, ck,
						    (size_t)((M + 127) / 128) * 128u, 128u, 5, fa);
					cl.rec_nodes[i].dim = 2;
					cl.rec_nodes[i].gws[1] = 8u;
					if (cl.profile)
						snprintf(cl.rec_nodes[i].tag, sizeof cl.rec_nodes[i].tag,
							 "M=%d C=512 split", M);
				}
			}
		}
	}
}

/* Redirect all reads of `from` in rec_nodes[start..end) to `to`, stopping when `from` is
 * overwritten. Refuses if `to` appears anywhere in that range or `from` is copied. */
static int rename_reads_any(int start, int from, int to)
{
	int end = cl.rec_n, reads = 0;
	for (int j = start; j < end; ++j) {
		const struct cl_rec_meta *mt = &cl.rec_meta[j];
		if (cl.rec_nodes[j].is_copy) {
			if (mt->copy_src_id == from || mt->copy_src_id == to || mt->copy_dst_id == to) return 0;
			if (mt->copy_dst_id == from) end = j;
			continue;
		}
		int killed = 0;
		for (int k = 0; k < mt->nargs; ++k) {
			if (!mt->args[k].is_buf) continue;
			if (mt->args[k].buf_id == to) return 0;
			if (mt->args[k].buf_id == from) {
				if (arg_is_write_only(cl.rec_nodes[j].kid, k)) killed = 1;
				else ++reads;
			}
		}
		if (killed) end = j + 1;
	}
	if (!reads) return 0;
	for (int j = start; j < end; ++j) {
		struct cl_rec_meta *mt = &cl.rec_meta[j];
		if (cl.rec_nodes[j].is_copy) continue;
		for (int k = 0; k < mt->nargs; ++k) {
			if (!mt->args[k].is_buf || mt->args[k].buf_id != from ||
			    arg_is_write_only(cl.rec_nodes[j].kid, k)) continue;
			mt->args[k] = A_BUF(to);
			cl.SetKernelArg(cl.rec_nodes[j].kern, (cl_uint)k, sizeof(cl_mem), &cl.bufs[to]);
		}
	}
	return 1;
}

/* Fast-mode pass: fuse adjacent XVE FFN_MIX (or UP_FFN_MIX) + WindowBlock pairs so the
 * intermediate tensor stays in SLM instead of round-tripping through DRAM. Shifted-window
 * in-place blocks ping-pong through a per-width scratch buffer so halo reads stay exact. */
static void fuse_fast_xve_mega(void)
{
	if (!cl.prog_xve) return;
	const char *disable = getenv("XMX_CL_NO_MEGA");
	if (disable && *disable && strcmp(disable, "0") != 0) return;

	for (int i = 0; i + 1 < cl.rec_n; ++i) {
		if (cl.rec_nodes[i].is_copy || cl.rec_nodes[i + 1].is_copy) continue;
		int id0 = cl.rec_nodes[i].kid;
		int id1 = cl.rec_nodes[i + 1].kid;
		const struct cl_arg *f = cl.rec_meta[i].args;
		const struct cl_arg *w = cl.rec_meta[i + 1].args;
		int C = 0, mkid = -1;

		/* Case A: XVE_FFN_MIX + XVE_WB */
		if (id0 == K_XVE_FFN_MIX_C64 && id1 == K_XVE_WB_C64) { C = 64; mkid = K_XVE_MEGA_C64; }
		else if (id0 == K_XVE_FFN_MIX_C128 && id1 == K_XVE_WB_C128) { C = 128; mkid = K_XVE_MEGA_C128; }
		else if (id0 == K_XVE_FFN_MIX_C256 && id1 == K_XVE_WB_C256) { C = 256; mkid = K_XVE_MEGA_C256; }
		if (mkid >= 0) {
			int w_out = w[3].buf_id, f_in = f[0].buf_id, f_out = f[4].buf_id;
			int H = w[8].v.i32, W = w[9].v.i32, pt = w[11].v.i32, pl = w[12].v.i32;
			int dead = buf_dead_after(i + 2, f_out);
			if (w[0].buf_id == f_out &&
			    f[6].v.i32 == H * W &&
			    (f[7].v.u32 & 0x1F00u) == 0x1100u &&
			    dead) {
				int dst = w_out, need_alt = (w_out == f_in && (pt != 0 || pl != 0)), alt = -1;
				if (need_alt) {
					int ci = (C == 64) ? 0 : ((C == 128) ? 1 : 2);
					alt = ensure_scratch_buf(&cl.xve_alt_buf[ci], &cl.xve_alt_cap[ci],
								 (uint64_t)H * (uint64_t)W * (uint64_t)C * 2ull);
					if (alt < 0 || alt == f_in) continue;
					dst = alt;
				}
				struct cl_arg fa[18] = {
					f[0], f[1], f[2], f[3], f[5],
					w[1], w[2], A_BUF(dst), w[4], w[5], w[6],
					w[7], w[8], w[9], w[10], w[11], w[12], w[13],
				};
				cl_kernel ck = clone_with_args(mkid, 18, fa);
				if (ck && need_alt && !rename_reads_any(i + 2, w_out, alt)) {
					cl.ReleaseKernel(ck);
					ck = NULL;
				}
				if (ck) {
					size_t lws = 64u * (size_t)(C / 32);
					size_t gws = (size_t)w[7].v.i32 * lws;
					merge_nodes(i, i + 1, mkid, ck, gws, lws, 18, fa);
					if (cl.profile)
						snprintf(cl.rec_nodes[i].tag, sizeof cl.rec_nodes[i].tag,
							 "%dx%d C=%d xmega", H, W, C);
				}
			}
			continue;
		}

		/* Case B: XVE_FFN_MIX + XVE_WB_POOL */
		if (id0 == K_XVE_FFN_MIX_C64 && id1 == K_XVE_WB_C64_POOL) { C = 64; mkid = K_XVE_MEGA_C64_POOL; }
		else if (id0 == K_XVE_FFN_MIX_C128 && id1 == K_XVE_WB_C128_POOL) { C = 128; mkid = K_XVE_MEGA_C128_POOL; }
		if (mkid >= 0) {
			int w_out = w[3].buf_id, w_pool = w[7].buf_id, f_in = f[0].buf_id, f_out = f[4].buf_id;
			int H = w[9].v.i32, W = w[10].v.i32, pt = w[12].v.i32, pl = w[13].v.i32;
			int dead = buf_dead_after(i + 2, f_out);
			if (w[0].buf_id == f_out &&
			    f[6].v.i32 == H * W &&
			    (f[7].v.u32 & 0x1F00u) == 0x1100u &&
			    w_pool != f_in && w_pool != w_out &&
			    dead) {
				int dst = w_out, need_alt = (w_out == f_in && (pt != 0 || pl != 0)), alt = -1;
				if (need_alt) {
					int ci = (C == 64) ? 0 : 1;
					alt = ensure_scratch_buf(&cl.xve_alt_buf[ci], &cl.xve_alt_cap[ci],
								 (uint64_t)H * (uint64_t)W * (uint64_t)C * 2ull);
					if (alt < 0 || alt == f_in || alt == w_pool) continue;
					dst = alt;
				}
				struct cl_arg fa[18] = {
					f[0], f[1], f[2], f[3], f[5],
					w[1], w[2], A_BUF(dst), w[4], w[5], w[6], w[7],
					w[8], w[9], w[10], w[11], w[12], w[13],
				};
				cl_kernel ck = clone_with_args(mkid, 18, fa);
				if (ck && need_alt && !rename_reads_any(i + 2, w_out, alt)) {
					cl.ReleaseKernel(ck);
					ck = NULL;
				}
				if (ck) {
					size_t lws = 64u * (size_t)(C / 32);
					size_t gws = (size_t)w[8].v.i32 * lws;
					merge_nodes(i, i + 1, mkid, ck, gws, lws, 18, fa);
					if (cl.profile)
						snprintf(cl.rec_nodes[i].tag, sizeof cl.rec_nodes[i].tag,
							 "%dx%d C=%d xmega+p", H, W, C);
				}
			}
			continue;
		}

		/* Case C: XVE_UP_FFN_MIX + XVE_WB */
		if (id0 == K_XVE_UP_FFN_MIX_C64 && id1 == K_XVE_WB_C64) { C = 64; mkid = K_XVE_UP_MEGA_C64; }
		else if (id0 == K_XVE_UP_FFN_MIX_C128 && id1 == K_XVE_WB_C128) { C = 128; mkid = K_XVE_UP_MEGA_C128; }
		else if (id0 == K_XVE_UP_FFN_MIX_C256 && id1 == K_XVE_WB_C256) { C = 256; mkid = K_XVE_UP_MEGA_C256; }
		if (mkid >= 0) {
			int w_out = w[3].buf_id, f_in = f[0].buf_id, f_sk = f[2].buf_id, f_out = f[7].buf_id;
			int H = w[8].v.i32, W = w[9].v.i32, pt = w[11].v.i32, pl = w[12].v.i32;
			int dead = buf_dead_after(i + 2, f_out);
			if (w[0].buf_id == f_out &&
			    f[9].v.i32 == H && f[10].v.i32 == W &&
			    ((H | W | pt | pl) & 1) == 0 &&
			    (f[11].v.u32 & 0x1F00u) == 0x1100u &&
			    w_out != f_in &&
			    (w_out != f_sk || (pt == 0 && pl == 0)) &&
			    dead) {
				struct cl_arg fa[21] = {
					f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[8],
					w[1], w[2], w[3], w[4], w[5], w[6],
					w[7], w[8], w[9], w[10], w[11], w[12], w[13],
				};
				cl_kernel ck = clone_with_args(mkid, 21, fa);
				if (ck) {
					size_t lws = 64u * (size_t)(C / 32);
					size_t gws = (size_t)w[7].v.i32 * lws;
					merge_nodes(i, i + 1, mkid, ck, gws, lws, 21, fa);
					if (cl.profile)
						snprintf(cl.rec_nodes[i].tag, sizeof cl.rec_nodes[i].tag,
							 "%dx%d C=%d xupmega", H, W, C);
				}
			}
			continue;
		}
	}
}

int nr_cl_graph_capture(int *out_passes)
{
	if (!cl.recording) { cl_set_err("OpenCL not recording"); return -1; }
	int has_net = 0;
	for (int i = 0; i < cl.rec_n; ++i)
		if (!cl.rec_nodes[i].is_copy && !kernel_img(cl.rec_nodes[i].kid)) { has_net = 1; break; }
	if (has_net) {
		fuse_c32_graph();
		fuse_exact_transitions();
		fuse_fast_transitions();
		optimize_fast_int8_graph();
		optimize_fast_xve_graph();
		fuse_fast_xve_mega();
	}
	int gid = -1;
	for (int i = 0; i < MAX_CL_GRAPHS; ++i)
		if (!cl.graphs[i].live) { gid = i; break; }
	if (gid < 0) { cl_set_err("out of OpenCL graph slots"); return -1; }
	struct cl_node *arr = (struct cl_node *)malloc((size_t)(cl.rec_n ? cl.rec_n : 1) * sizeof *arr);
	if (!arr) { cl_set_err("out of memory capturing OpenCL graph"); return -1; }
	if (cl.rec_n > 0) memcpy(arr, cl.rec_nodes, (size_t)cl.rec_n * sizeof *arr);
	cl.graphs[gid].live = 1;
	cl.graphs[gid].count = cl.rec_n;
	cl.graphs[gid].nodes = arr;
	hold_scratch(&cl.graphs[gid]);
	if (out_passes) *out_passes = cl.rec_n;
	cl.rec_n = 0; /* ownership transferred to graph */
	drop_outgrown();
	cl.recording = 0;
	return gid;
}

int nr_cl_graph_enqueue(int cl_graph)
{
	if (cl_graph < 0 || cl_graph >= MAX_CL_GRAPHS || !cl.graphs[cl_graph].live) {
		cl_set_err("invalid OpenCL graph %d", cl_graph);
		return -1;
	}
	return enqueue_nodes(cl.graphs[cl_graph].nodes, cl.graphs[cl_graph].count, NULL, 0);
}

int nr_cl_rec_timestamp(int slot)
{
	if (!cl.recording) { cl_set_err("OpenCL not recording"); return -1; }
	if (slot < 0 || slot >= 8) { cl_set_err("timestamp slot out of range"); return -1; }
	if (cl.rec_n >= MAX_CL_NODES) { cl_set_err("OpenCL graph node limit exceeded"); return -1; }
	int idx = cl.rec_n++;
	struct cl_node *nd = &cl.rec_nodes[idx];
	memset(nd, 0, sizeof *nd);
	nd->is_copy = 2;
	nd->kid = slot;
	cl.rec_meta[idx].nargs = 0;
	cl.rec_meta[idx].copy_src_id = cl.rec_meta[idx].copy_dst_id = -1;
	return 0;
}

void nr_cl_timestamps_clear(void)
{
	for (int i = 0; i < 8; ++i) {
		if (cl.ts_ev[i]) { cl.ReleaseEvent(cl.ts_ev[i]); cl.ts_ev[i] = NULL; }
		cl.ts_ns[i] = 0;
	}
	cl.ts_valid_mask = 0;
	if (cl.mark_ev[0]) { cl.ReleaseEvent(cl.mark_ev[0]); cl.mark_ev[0] = NULL; }
	if (cl.mark_ev[1]) { cl.ReleaseEvent(cl.mark_ev[1]); cl.mark_ev[1] = NULL; }
	cl.last_mark_ms = 0.0;
}

unsigned nr_cl_timestamps_mask(void) { return cl.ts_valid_mask; }

int nr_cl_timestamps(double *out, int count)
{
	if (!out || count < 1 || count > 8) return -1;
	for (int i = 0; i < count; ++i) out[i] = (double)cl.ts_ns[i];
	return 0;
}

int nr_cl_mark_time_start(void)
{
	if (!cl.EnqueueMarkerWithWaitList) return -1;
	if (cl.mark_ev[0]) { cl.ReleaseEvent(cl.mark_ev[0]); cl.mark_ev[0] = NULL; }
	if (cl.mark_ev[1]) { cl.ReleaseEvent(cl.mark_ev[1]); cl.mark_ev[1] = NULL; }
	cl.last_mark_ms = 0.0;
	return cl.EnqueueMarkerWithWaitList(cl.q, 0, NULL, &cl.mark_ev[0]) == CL_SUCCESS ? 0 : -1;
}

int nr_cl_mark_time_end(void)
{
	if (!cl.EnqueueMarkerWithWaitList || !cl.mark_ev[0]) return -1;
	if (cl.mark_ev[1]) { cl.ReleaseEvent(cl.mark_ev[1]); cl.mark_ev[1] = NULL; }
	return cl.EnqueueMarkerWithWaitList(cl.q, 0, NULL, &cl.mark_ev[1]) == CL_SUCCESS ? 0 : -1;
}

double nr_cl_last_mark_ms(void) { return cl.last_mark_ms; }

int nr_cl_rec_img_preprocess(int raw_buf, int hist_buf, int feat_buf, int noise_buf,
			     const uint32_t params[18], unsigned gx, unsigned gy)
{
	if (!cl.img_active) { cl_set_err("OpenCL image pipeline unavailable"); return -1; }
	struct cl_arg args[22];
	args[0] = A_BUF(raw_buf);
	args[1] = A_BUF(hist_buf);
	args[2] = A_BUF(feat_buf);
	args[3] = A_BUF(noise_buf);
	for (int i = 0; i < 18; ++i) args[4 + i] = A_U32(params[i]);
	return rec_dispatch(K_IMG_PREPROCESS, 2, (size_t)gx * 16u, (size_t)gy * 16u, 1, 16u, 16u, 1, 22, args);
}

int nr_cl_rec_img_compose(int a_buf, int b_buf, int c_buf, int d_buf,
			  int e_buf, int f_buf, int g_buf, int h_buf,
			  int motion_buf, uint64_t motion_off_f32, int mask_buf,
			  const uint32_t params[15], unsigned gx, unsigned gy)
{
	if (!cl.img_active) { cl_set_err("OpenCL image pipeline unavailable"); return -1; }
	struct cl_arg args[26];
	args[0] = A_BUF(a_buf); args[1] = A_BUF(b_buf);
	args[2] = A_BUF(c_buf); args[3] = A_BUF(d_buf);
	args[4] = A_BUF(e_buf); args[5] = A_BUF(f_buf);
	args[6] = A_BUF(g_buf); args[7] = A_BUF(h_buf);
	args[8] = A_BUF(motion_buf); args[9] = A_U64(motion_off_f32);
	args[10] = A_BUF(mask_buf);
	for (int i = 0; i < 15; ++i) args[11 + i] = A_U32(params[i]);
	return rec_dispatch(K_IMG_COMPOSE, 2, (size_t)gx * 256u, (size_t)gy, 1, 256u, 1, 1, 26, args);
}

int nr_cl_rec_img_stats(int a_buf, int b_buf, int out_buf,
			const uint32_t params[8], unsigned gx, unsigned gy)
{
	if (!cl.img_active) { cl_set_err("OpenCL image pipeline unavailable"); return -1; }
	struct cl_arg args[11];
	args[0] = A_BUF(a_buf); args[1] = A_BUF(b_buf); args[2] = A_BUF(out_buf);
	for (int i = 0; i < 8; ++i) args[3 + i] = A_U32(params[i]);
	return rec_dispatch(K_IMG_STATS, 2, (size_t)gx * 256u, (size_t)gy, 1, 256u, 1, 1, 11, args);
}

int nr_cl_rec_img_history(int motion_buf, uint64_t motion_off_f32,
			  int b_buf, int c_buf, int d_buf,
			  int e_buf, int f_buf, int g_buf,
			  const uint32_t params[9], unsigned gx)
{
	if (!cl.img_active) { cl_set_err("OpenCL image pipeline unavailable"); return -1; }
	struct cl_arg args[17];
	args[0] = A_BUF(motion_buf); args[1] = A_U64(motion_off_f32);
	args[2] = A_BUF(b_buf); args[3] = A_BUF(c_buf); args[4] = A_BUF(d_buf);
	args[5] = A_BUF(e_buf); args[6] = A_BUF(f_buf); args[7] = A_BUF(g_buf);
	for (int i = 0; i < 9; ++i) args[8 + i] = A_U32(params[i]);
	return rec_dispatch(K_IMG_HISTORY, 1, (size_t)gx * 256u, 1, 1, 256u, 1, 1, 17, args);
}

int nr_cl_enqueue_write_stamp(int dst_buf, uint64_t byte_offset,
			      const void *stamp, unsigned stamp_bytes)
{
	if (!cl.img_active || !cl.kerns[K_WRITE_STAMP]) {
		cl_set_err("cl_write_stamp unavailable");
		return -1;
	}
	if (dst_buf < 0 || dst_buf >= MAX_CL_BUFS || !cl.buf_live[dst_buf] ||
	    !stamp || !stamp_bytes || stamp_bytes > 16u || (stamp_bytes & 3u) || (byte_offset & 3u)) {
		cl_set_err("invalid stamp arguments");
		return -1;
	}
	uint32_t w[4] = { 0, 0, 0, 0 };
	memcpy(w, stamp, stamp_bytes);
	uint32_t nwords = stamp_bytes / 4u;
	cl_kernel ck = cl.kerns[K_WRITE_STAMP];
	cl_int err = 0;
	cl_mem m = cl.bufs[dst_buf];
	cl_ulong woff = byte_offset / 4u;
	err |= cl.SetKernelArg(ck, 0, sizeof(cl_mem), &m);
	err |= cl.SetKernelArg(ck, 1, sizeof(cl_ulong), &woff);
	err |= cl.SetKernelArg(ck, 2, sizeof(cl_uint), &nwords);
	err |= cl.SetKernelArg(ck, 3, sizeof(cl_uint), &w[0]);
	err |= cl.SetKernelArg(ck, 4, sizeof(cl_uint), &w[1]);
	err |= cl.SetKernelArg(ck, 5, sizeof(cl_uint), &w[2]);
	err |= cl.SetKernelArg(ck, 6, sizeof(cl_uint), &w[3]);
	size_t gws = nwords, lws = 1;
	if (err == CL_SUCCESS)
		err = cl.EnqueueNDRangeKernel(cl.q, ck, 1, NULL, &gws, &lws, 0, NULL, NULL);
	if (err != CL_SUCCESS) {
		cl_set_err("cl_write_stamp failed (%d)", err);
		return -1;
	}
	return 0;
}

int nr_cl_graph_run(int cl_graph)
{
	if (cl_graph < 0 || cl_graph >= MAX_CL_GRAPHS || !cl.graphs[cl_graph].live) {
		cl_set_err("invalid OpenCL graph %d", cl_graph);
		return -1;
	}
	return run_nodes(cl.graphs[cl_graph].nodes, cl.graphs[cl_graph].count);
}

int nr_cl_submit(int *out_passes)
{
	if (!cl.recording) { cl_set_err("OpenCL not recording"); return -1; }
	int n = cl.rec_n;
	int rc = run_nodes(cl.rec_nodes, n);
	clear_rec_nodes();
	drop_outgrown();
	cl.recording = 0;
	if (rc < 0) return -1;
	if (out_passes) *out_passes = n;
	return n;
}

void nr_cl_graph_destroy(int cl_graph)
{
	if (cl_graph < 0 || cl_graph >= MAX_CL_GRAPHS || !cl.graphs[cl_graph].live) return;
	for (int i = 0; i < cl.graphs[cl_graph].count; ++i)
		if (!cl.graphs[cl_graph].nodes[i].is_copy && cl.graphs[cl_graph].nodes[i].kern)
			cl.ReleaseKernel(cl.graphs[cl_graph].nodes[i].kern);
	free(cl.graphs[cl_graph].nodes);
	for (int i = 0; i < cl.graphs[cl_graph].n_held; ++i)
		cl.ReleaseMemObject(cl.graphs[cl_graph].held[i]);
	memset(&cl.graphs[cl_graph], 0, sizeof cl.graphs[cl_graph]);
}

static void choose_gemm_wg(unsigned rows, unsigned cols, unsigned *sg_m, unsigned *sg_n)
{
	unsigned tn = (cols + 31u) / 32u;
	unsigned tm = (rows + 31u) / 32u;
	*sg_n = (tn >= 4u) ? 4u : ((tn >= 2u) ? 2u : 1u);
	*sg_m = (tm >= 2u) ? 2u : 1u;
}

static unsigned choose_splitk(unsigned rows, unsigned cols, unsigned inner, int is_rev)
{
	if (is_rev || inner < 1024u) return 1u;
	unsigned tiles = ((rows + 31u) / 32u) * ((cols + 31u) / 32u);
	if (tiles < 96u) return 4u;
	if (tiles < 192u) return 2u;
	return 1u;
}

static int rec_e4m3_gemm(int a, int b, int c, int skip, int cos_buf,
			 unsigned M, unsigned N, unsigned K, unsigned flags,
			 int is_rev, unsigned H, unsigned W, unsigned across, unsigned pad)
{
	unsigned sg_m, sg_n;
	if (is_rev) {
		choose_gemm_wg(M, N, &sg_m, &sg_n);
		unsigned gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
		unsigned gm = (M + 32u * sg_m - 1u) / (32u * sg_m);
		struct cl_arg args[] = {
			A_BUF(a), A_BUF(b), A_BUF(c), A_BUF(skip), A_BUF(cos_buf),
			A_I32((int32_t)M), A_I32((int32_t)N), A_I32((int32_t)K), A_U32(flags),
			A_I32((int32_t)H), A_I32((int32_t)W), A_I32((int32_t)across),
			A_I32((int32_t)(pad >> 16)), A_I32((int32_t)(pad & 0xFFFFu)),
			A_I32((int32_t)sg_n),
		};
		return rec_dispatch(K_GEMM_E4M3_REV, 2, gn * 16u * sg_n, gm * sg_m, 1,
				    16u * sg_n, sg_m, 1, 15, args);
	}

	unsigned sk = choose_splitk(M, N, K, 0);
	if (sk > 1u && (N % 4u) == 0u) {
		int partials = ensure_splitk((uint64_t)sk * (uint64_t)M * (uint64_t)N * 4ull);
		if (partials < 0) return -1;
		/* Neighboring columns reuse A on long reductions. Keep the same K splits. */
		sg_n = (K >= 4096u && N >= 64u) ? 2u : 1u;
		unsigned tm = (M + 31u) / 32u;
		sg_m = (tm >= 2u && tm <= 4u) ? tm : ((M >= 64u) ? 2u : 1u);
		unsigned gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
		unsigned gm = (M + 32u * sg_m - 1u) / (32u * sg_m);
		struct cl_arg args1[] = {
			A_BUF(a), A_BUF(b), A_BUF(partials), A_BUF(skip), A_BUF(cos_buf),
			A_I32((int32_t)M), A_I32((int32_t)N), A_I32((int32_t)K), A_U32(flags),
			A_I32((int32_t)sg_n), A_I32((int32_t)sk),
		};
		if (rec_dispatch(K_GEMM_E4M3, 3, gn * 16u * sg_n, gm * sg_m, sk, 16u * sg_n, sg_m, 1, 11, args1) != 0)
			return -1;
		unsigned total4 = (M * N) / 4u;
		unsigned lws_r = 256u;
		unsigned gws_r = ((total4 + lws_r - 1u) / lws_r) * lws_r;
		struct cl_arg args2[] = {
			A_BUF(partials), A_BUF(c), A_BUF(skip), A_BUF(cos_buf),
			A_I32((int32_t)M), A_I32((int32_t)(N / 4u)), A_I32((int32_t)sk), A_U32(flags),
		};
		return rec_dispatch(K_SPLITK_REDUCE, 1, gws_r, 1, 1, lws_r, 1, 1, 8, args2);
	}

	unsigned tiles64 = ((M + 63u) / 64u) * ((N + 31u) / 32u);
	/* At 128 or 257..384 tiles, long reductions benefit from the extra
	 * concurrent subgroups of 32x32 (256 and 640 rows at N=1024). */
	int prefer32 = K >= 4096u && (tiles64 == 128u || (tiles64 > 256u && tiles64 <= 384u));
	if (M >= 64u && tiles64 >= 128u && !prefer32) {
		unsigned tn = (N + 31u) / 32u;
		unsigned tm = (M + 63u) / 64u;
		sg_n = (tn >= 4u) ? 4u : ((tn >= 2u) ? 2u : 1u);
		sg_m = (tm >= 2u) ? 2u : 1u;
		unsigned gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
		unsigned gm = (M + 64u * sg_m - 1u) / (64u * sg_m);
		struct cl_arg args[] = {
			A_BUF(a), A_BUF(b), A_BUF(c), A_BUF(skip), A_BUF(cos_buf),
			A_I32((int32_t)M), A_I32((int32_t)N), A_I32((int32_t)K), A_U32(flags),
			A_I32((int32_t)sg_n),
		};
		return rec_dispatch(K_GEMM_E4M3_64X32, 2, gn * 16u * sg_n, gm * sg_m, 1,
				    16u * sg_n, sg_m, 1, 10, args);
	}

	choose_gemm_wg(M, N, &sg_m, &sg_n);
	unsigned gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
	unsigned gm = (M + 32u * sg_m - 1u) / (32u * sg_m);
	struct cl_arg args[] = {
		A_BUF(a), A_BUF(b), A_BUF(c), A_BUF(skip), A_BUF(cos_buf),
		A_I32((int32_t)M), A_I32((int32_t)N), A_I32((int32_t)K), A_U32(flags),
		A_I32((int32_t)sg_n), A_I32(1),
	};
	return rec_dispatch(K_GEMM_E4M3, 3, gn * 16u * sg_n, gm * sg_m, 1,
			    16u * sg_n, sg_m, 1, 11, args);
}

int nr_cl_rec_gemm(int a, int b, int c, int b_e4m3,
		   unsigned M, unsigned N, unsigned K, unsigned batch,
		   unsigned sa, unsigned sb, unsigned sc, unsigned bt,
		   unsigned lda, unsigned ldb, unsigned ldc,
		   unsigned oa, unsigned ob, unsigned oc)
{
	if (bt & 1u) { cl_set_err("OpenCL Xe2 GEMM does not support transposed B"); return -1; }
	if (batch == 0u) batch = 1u;
	if (b_e4m3 && batch == 1u && lda == 0u && ldb == 0u && ldc == 0u && oa == 0u && ob == 0u && oc == 0u)
		return rec_e4m3_gemm(a, b, c, -1, -1, M, N, K, bt, 0, 0, 0, 0, 0);

	unsigned eff_lda = lda ? lda : K;
	unsigned eff_ldb = ldb ? ldb : N;
	unsigned eff_ldc = ldc ? ldc : N;
	unsigned sg_m, sg_n;
	choose_gemm_wg(M, N, &sg_m, &sg_n);
	unsigned gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
	unsigned gm = (M + 32u * sg_m - 1u) / (32u * sg_m);
	struct cl_arg args[] = {
		A_BUF(a), A_BUF(b), A_BUF(c),
		A_I32((int32_t)M), A_I32((int32_t)N), A_I32((int32_t)K),
		A_I32((int32_t)sa), A_I32((int32_t)sb), A_I32((int32_t)sc),
		A_I32((int32_t)eff_lda), A_I32((int32_t)eff_ldb), A_I32((int32_t)eff_ldc),
		A_I32((int32_t)oa), A_I32((int32_t)ob), A_I32((int32_t)oc),
		A_U32(bt), A_I32((int32_t)sg_n),
	};
	return rec_dispatch(K_GEMM_FP16, 3, gn * 16u * sg_n, gm * sg_m, batch,
			    16u * sg_n, sg_m, 1, 17, args);
}

int nr_cl_rec_gemm_residual(int a, int b, int c, int skip, int cos_buf, int b_e4m3,
			    unsigned M, unsigned N, unsigned K, unsigned flags)
{
	unsigned fl = flags | 0x20000u;
	if (b_e4m3) return rec_e4m3_gemm(a, b, c, skip, cos_buf, M, N, K, fl, 0, 0, 0, 0, 0);
	unsigned sg_m, sg_n;
	choose_gemm_wg(M, N, &sg_m, &sg_n);
	unsigned gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
	unsigned gm = (M + 32u * sg_m - 1u) / (32u * sg_m);
	struct cl_arg args[] = {
		A_BUF(a), A_BUF(b), A_BUF(c), A_BUF(skip), A_BUF(cos_buf),
		A_I32((int32_t)M), A_I32((int32_t)N), A_I32((int32_t)K),
		A_U32(fl), A_I32((int32_t)sg_n),
	};
	return rec_dispatch(K_GEMM_RES_FP16, 2, gn * 16u * sg_n, gm * sg_m, 1,
			    16u * sg_n, sg_m, 1, 10, args);
}

int nr_cl_rec_gemm_window_residual(int a, int b, int c, int skip, int cos_buf, int b_e4m3,
				   unsigned M, unsigned N, unsigned K, unsigned flags,
				   unsigned height, unsigned width, unsigned across, unsigned pad)
{
	unsigned fl = flags | 0x20000u;
	if (b_e4m3) return rec_e4m3_gemm(a, b, c, skip, cos_buf, M, N, K, fl, 1, height, width, across, pad);
	unsigned sg_m, sg_n;
	choose_gemm_wg(M, N, &sg_m, &sg_n);
	unsigned gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
	unsigned gm = (M + 32u * sg_m - 1u) / (32u * sg_m);
	struct cl_arg args[] = {
		A_BUF(a), A_BUF(b), A_BUF(c), A_BUF(skip), A_BUF(cos_buf),
		A_I32((int32_t)M), A_I32((int32_t)N), A_I32((int32_t)K), A_U32(fl),
		A_I32((int32_t)height), A_I32((int32_t)width), A_I32((int32_t)across),
		A_I32((int32_t)(pad >> 16)), A_I32((int32_t)(pad & 0xFFFFu)),
		A_I32((int32_t)sg_n),
	};
	return rec_dispatch(K_GEMM_RES_REV_FP16, 2, gn * 16u * sg_n, gm * sg_m, 1,
			    16u * sg_n, sg_m, 1, 15, args);
}

int nr_cl_rec_gemm_qkv(int a, int w, int q, int k, int v, int scale, int w_e4m3,
		       unsigned M, unsigned channels, unsigned heads, unsigned tokens, unsigned vit)
{
	if (!w_e4m3 || !vit) {
		cl_set_err("OpenCL non-window QKV expects ViT E4M3");
		return -1;
	}
	unsigned N = channels * 3u;
	unsigned sg_m, sg_n;
	if (M >= 128u && ((M + 63u) / 64u) * ((N + 31u) / 32u) >= 128u) {
		unsigned tn = (N + 31u) / 32u;
		unsigned tm = (M + 63u) / 64u;
		sg_n = (tn >= 4u) ? 4u : ((tn >= 2u) ? 2u : 1u);
		sg_m = (tm >= 2u) ? 2u : 1u;
		unsigned gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
		unsigned gm = (M + 64u * sg_m - 1u) / (64u * sg_m);
		struct cl_arg args[] = {
			A_BUF(a), A_BUF(w), A_BUF(q), A_BUF(k), A_BUF(v), A_BUF(scale),
			A_I32((int32_t)M), A_I32((int32_t)channels), A_I32((int32_t)heads),
			A_I32((int32_t)tokens), A_I32((int32_t)sg_n),
		};
		return rec_dispatch(K_QKV_VIT_E4M3_64X32, 2, gn * 16u * sg_n, gm * sg_m, 1,
				    16u * sg_n, sg_m, 1, 11, args);
	}
	choose_gemm_wg(M, N, &sg_m, &sg_n);
	if (M <= 192u) {
		sg_n = 1u;
		unsigned tm = (M + 31u) / 32u;
		sg_m = (tm >= 2u && tm <= 6u) ? tm : sg_m;
	}
	unsigned gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
	unsigned gm = (M + 32u * sg_m - 1u) / (32u * sg_m);
	struct cl_arg args[] = {
		A_BUF(a), A_BUF(w), A_BUF(q), A_BUF(k), A_BUF(v), A_BUF(scale),
		A_I32((int32_t)M), A_I32((int32_t)channels), A_I32((int32_t)heads),
		A_I32((int32_t)tokens), A_I32((int32_t)sg_n),
	};
	return rec_dispatch(K_QKV_VIT_E4M3, 2, gn * 16u * sg_n, gm * sg_m, 1,
			    16u * sg_n, sg_m, 1, 11, args);
}

int nr_cl_rec_gemm_qkv_window(int img, int w, int q, int k, int v, int scale, int w_e4m3,
			      unsigned M, unsigned channels, unsigned heads,
			      unsigned width, unsigned height, unsigned across, unsigned pad,
			      unsigned image_mode)
{
	if (image_mode != 1u) {
		cl_set_err("OpenCL window QKV expects image_half=1, publish_image=0 (got %u)", image_mode);
		return -1;
	}
	unsigned N = channels * 3u;
	unsigned sg_m, sg_n, gn, gm;
	int kid;
	if (w_e4m3) {
		choose_gemm_wg(M, N, &sg_m, &sg_n);
		gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
		gm = (M + 32u * sg_m - 1u) / (32u * sg_m);
		kid = K_QKV_WIN_E4M3;
	} else {
		sg_n = (N >= 64u) ? 2u : 1u;
		sg_m = (M >= 512u) ? 8u : 4u;
		gn = (N + 32u * sg_n - 1u) / (32u * sg_n);
		gm = (M + 16u * sg_m - 1u) / (16u * sg_m);
		kid = K_QKV_WIN_FP16;
	}
	struct cl_arg args[] = {
		A_BUF(img), A_BUF(w), A_BUF(q), A_BUF(k), A_BUF(v), A_BUF(scale),
		A_I32((int32_t)M), A_I32((int32_t)channels), A_I32((int32_t)heads),
		A_I32((int32_t)height), A_I32((int32_t)width), A_I32((int32_t)across),
		A_I32((int32_t)(pad >> 16)), A_I32((int32_t)(pad & 0xFFFFu)),
		A_I32((int32_t)sg_n),
	};
	return rec_dispatch(kid, 2, gn * 16u * sg_n, gm * sg_m, 1, 16u * sg_n, sg_m, 1, 15, args);
}

int nr_cl_rec_gemm_dual(int a, int b, int c, int half_copy, unsigned M, unsigned N, unsigned K)
{
	if (nr_cl_rec_gemm(a, b, c, 0, M, N, K, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) != 0) return -1;
	return nr_cl_rec_unary(18u /* E4M3_HALF */, c, c, half_copy, c, -1, M * N, 0, 1.0f, 0, 0, 0, 0, 0);
}

int nr_cl_rec_unary(unsigned flags, int a, int b, int c, int d, int second,
		    unsigned n, unsigned channels, float p0, unsigned batch,
		    unsigned sa, unsigned sb, unsigned sc, unsigned k)
{
	unsigned kind = flags & 0xFFu;
	unsigned epi = (flags >> 8) & 0xFu;
	unsigned narrow = (flags & 0x1000u) != 0u;
	unsigned a_half = (flags & 0x8000u) != 0u;

	if (kind == 18u && (n % 4u) == 0u) {
		unsigned n4 = n / 4u;
		unsigned gws = ((n4 + 255u) / 256u) * 256u;
		struct cl_arg args[] = { A_BUF(a), A_BUF(c), A_U32(n4) };
		return rec_dispatch(K_UNARY_E4M3_V4, 1, gws, 1, 1, 256u, 1, 1, 3, args);
	}
	if (kind == 12u && channels && (channels % 4u) == 0u && epi == 1u && narrow && sb >= 2u) {
		unsigned w_out = sb / 2u;
		unsigned ch4 = channels / 4u;
		unsigned h_out = (w_out && channels) ? (n / (w_out * channels)) : 0u;
		if (h_out * w_out * channels == n) {
			unsigned total = h_out * w_out * ch4;
			unsigned gws = ((total + 255u) / 256u) * 256u;
			struct cl_arg args[] = {
				A_BUF(a), A_BUF(c), A_U32(h_out), A_U32(w_out),
				A_U32(sb), A_U32(ch4), A_U32(a_half),
			};
			return rec_dispatch(K_UNARY_POOL2_V4, 1, gws, 1, 1, 256u, 1, 1, 7, args);
		}
	}
	if (kind == 21u && channels && (channels % 4u) == 0u && sa > 0u) {
		unsigned w = sa;
		unsigned h = n / (w * channels);
		if (h * w * channels == n) {
			unsigned ch4 = channels / 4u;
			unsigned total = h * w * ch4;
			unsigned gws = ((total + 255u) / 256u) * 256u;
			struct cl_arg args[] = {
				A_BUF(a), A_BUF(b), A_BUF(d), A_BUF(c), A_BUF(second),
				A_U32(h), A_U32(w), A_U32(sb), A_U32(ch4),
				A_U32(flags), A_I32(second >= 0 ? 1 : 0),
			};
			return rec_dispatch(K_UNARY_UPSAMPLE_ADD_V4, 1, gws, 1, 1, 256u, 1, 1, 11, args);
		}
	}
	if (kind == 16u && channels && (channels % 4u) == 0u && sc > 0u && epi == 0u) {
		unsigned pad_w = sc;
		unsigned pad_h = n / (pad_w * channels);
		if (pad_h * pad_w * channels == n) {
			unsigned ch4 = channels / 4u;
			unsigned total = pad_h * pad_w * ch4;
			unsigned gws = ((total + 255u) / 256u) * 256u;
			struct cl_arg args[] = {
				A_BUF(a), A_BUF(c), A_U32(sa), A_U32(sb),
				A_U32(pad_h), A_U32(pad_w), A_U32(ch4), A_U32(a_half), A_U32(narrow),
			};
			return rec_dispatch(K_UNARY_PAD_END_V4, 1, gws, 1, 1, 256u, 1, 1, 9, args);
		}
	}

	unsigned gws = ((n + 255u) / 256u) * 256u;
	struct cl_arg args[] = {
		A_BUF(a), A_BUF(b), A_BUF(c), A_BUF(d), A_BUF(second),
		A_U32(n), A_U32(channels), A_U32(k), A_U32(batch),
		A_U32(sa), A_U32(sb), A_U32(sc), A_U32(flags),
		A_F32(p0), A_I32(second >= 0 ? 1 : 0),
	};
	return rec_dispatch(K_UNARY_OP, 1, gws, 1, 1, 256u, 1, 1, 15, args);
}

static int ensure_bias_h16(int bias_buf)
{
	if (!cl.no_e4m3 || bias_buf < 0 || bias_buf >= MAX_CL_BUFS || !cl.buf_live[bias_buf])
		return bias_buf;
	if (cl.bias_h16[bias_buf] >= 0) return cl.bias_h16[bias_buf];
	uint32_t n = (uint32_t)(cl.buf_sz[bias_buf] / 4u);
	if (!n) return bias_buf;
	int dst = nr_cl_buf_create((uint64_t)n * 2ull);
	if (dst < 0) return -1;
	struct cl_arg args[] = { A_BUF(bias_buf), A_BUF(dst), A_U32(n) };
	cl_kernel ck = clone_with_args(K_PACK_BIAS_H16, 3, args);
	if (!ck) { nr_cl_buf_destroy(dst); return -1; }
	size_t lws = 256u;
	size_t gws = ((size_t)n + lws - 1u) / lws * lws;
	cl_int err = cl.EnqueueNDRangeKernel(cl.q, ck, 1, NULL, &gws, &lws, 0, NULL, NULL);
	cl.ReleaseKernel(ck);
	if (err == CL_SUCCESS) err = cl.Finish(cl.q);
	if (err != CL_SUCCESS) {
		nr_cl_buf_destroy(dst);
		cl_set_err("pack_bias_h16 failed (%d)", err);
		return -1;
	}
	cl.bias_h16[bias_buf] = dst;
	return dst;
}

int nr_cl_rec_window_attention(int q, int k, int v, int bias, int out,
			       unsigned batches, unsigned heads, unsigned merged)
{
	int bias_use = bias;
	if (bias >= 0 && cl.no_e4m3) {
		bias_use = ensure_bias_h16(bias);
		if (bias_use < 0) return -1;
	}
	struct cl_arg args[] = {
		A_BUF(q), A_BUF(k), A_BUF(v), A_BUF(bias_use), A_BUF(out),
		A_I32((int32_t)batches), A_I32((int32_t)heads),
		A_I32(bias >= 0 ? 1 : 0), A_I32(merged ? 1 : 0),
	};
	return rec_dispatch(K_WATTN, 1, (size_t)batches * 128u, 1, 1, 128u, 1, 1, 9, args);
}

int nr_cl_rec_window_block(int image, int qkv, int proj, int target, int bias,
			   int cos_buf, int scale, int pooled,
			   unsigned windows, unsigned height, unsigned width,
			   unsigned across, unsigned pad, unsigned flags)
{
	if (flags & 0x8000u) {
		cl_set_err("OpenCL window_block expects FP32 image input");
		return -1;
	}
	int bias_use = bias;
	if (bias >= 0 && cl.no_e4m3) {
		bias_use = ensure_bias_h16(bias);
		if (bias_use < 0) return -1;
	}
	int pad_top = (int)(pad >> 16), pad_left = (int)(pad & 0xFFFFu);
	if (flags & 0x800000u) {
		struct cl_arg args[] = {
			A_BUF(image), A_BUF(qkv), A_BUF(proj), A_BUF(target),
			A_BUF(bias_use), A_BUF(cos_buf), A_BUF(scale), A_BUF(pooled),
			A_I32((int32_t)windows), A_I32((int32_t)height), A_I32((int32_t)width),
			A_I32((int32_t)across), A_I32(pad_top), A_I32(pad_left),
		};
		return rec_dispatch(K_WB_POOL, 1, (size_t)windows * 128u, 1, 1, 128u, 1, 1, 14, args);
	}
	if (flags & 0x1000000u) {
		int out_cols = (flags & 0x2000000u) ? 16 : 4;
		struct cl_arg args[] = {
			A_BUF(image), A_BUF(qkv), A_BUF(proj), A_BUF(target),
			A_BUF(bias_use), A_BUF(cos_buf), A_BUF(scale), A_BUF(pooled),
			A_I32((int32_t)windows), A_I32((int32_t)height), A_I32((int32_t)width),
			A_I32((int32_t)across), A_I32(pad_top), A_I32(pad_left), A_I32(out_cols),
		};
		return rec_dispatch(K_WB_HEAD, 1, (size_t)windows * 128u, 1, 1, 128u, 1, 1, 15, args);
	}
	struct cl_arg args[] = {
		A_BUF(image), A_BUF(qkv), A_BUF(proj), A_BUF(target),
		A_BUF(bias_use), A_BUF(cos_buf), A_BUF(scale),
		A_I32((int32_t)windows), A_I32((int32_t)height), A_I32((int32_t)width),
		A_I32((int32_t)across), A_I32(pad_top), A_I32(pad_left), A_U32(flags),
	};
	return rec_dispatch(K_WB_REG, 1, (size_t)windows * 128u, 1, 1, 128u, 1, 1, 14, args);
}

int nr_cl_rec_global_attention(int q, int k, int v, int merged,
			       unsigned rows, unsigned tokens, unsigned heads)
{
	size_t gx = (size_t)((rows + 63u) / 64u) * 128u;
	struct cl_arg args[] = {
		A_BUF(q), A_BUF(k), A_BUF(v), A_BUF(merged),
		A_I32((int32_t)rows), A_I32((int32_t)tokens), A_I32((int32_t)heads),
	};
	return rec_dispatch(K_GATTN, 2, gx, (size_t)heads, 1, 128u, 1, 1, 7, args);
}

int nr_cl_rec_ffn(int a, int expand, int proj, int out, int skip, int cos_buf,
		  unsigned M, unsigned cin, unsigned hidden, unsigned groups, unsigned flags)
{
	size_t gx = (size_t)((M + 255u) / 256u) * 128u;
	if (skip >= 0) {
		int skip_half = (flags & 0x40000u) != 0u;
		int skip_mode = (skip_half && a == skip) ? 2 : (skip_half ? 1 : 0);
		struct cl_arg args[] = {
			A_BUF(a), A_BUF(expand), A_BUF(proj), A_BUF(skip), A_BUF(cos_buf), A_BUF(out),
			A_I32((int32_t)M), A_I32(skip_mode),
		};
		return rec_dispatch(K_FFN_C32, 1, gx, 1, 1, 128u, 1, 1, 8, args);
	}
	struct cl_arg args[] = {
		A_BUF(a), A_BUF(expand), A_BUF(proj), A_BUF(out),
		A_I32((int32_t)M), A_I32((int32_t)cin), A_I32((int32_t)hidden), A_I32((int32_t)groups),
	};
	return rec_dispatch(K_FFN_BRANCHED, 2, gx, (size_t)groups, 1, 128u, 1, 1, 8, args);
}

int nr_cl_rec_ffn_merge(int src, int skip, int sincos, int expand, int proj, int out, int cos_buf,
			unsigned height, unsigned width, unsigned src_width, unsigned flags)
{
	(void)flags;
	unsigned M = height * width;
	size_t gx = (size_t)((M + 127u) / 128u) * 128u;
	struct cl_arg args[] = {
		A_BUF(src), A_BUF(skip), A_BUF(sincos),
		A_BUF(expand), A_BUF(proj), A_BUF(cos_buf), A_BUF(out),
		A_I32((int32_t)height), A_I32((int32_t)width), A_I32((int32_t)src_width),
	};
	return rec_dispatch(K_FFN_MERGE, 1, gx, 1, 1, 128u, 1, 1, 10, args);
}

int nr_cl_rec_ffn_stem(int features, int adapter, int expand, int proj, int out, int cos_buf,
		       unsigned M, unsigned flags)
{
	(void)flags;
	size_t gx = (size_t)((M + 127u) / 128u) * 128u;
	struct cl_arg args[] = {
		A_BUF(features), A_BUF(adapter), A_BUF(expand), A_BUF(proj), A_BUF(cos_buf), A_BUF(out),
		A_I32((int32_t)M),
	};
	return rec_dispatch(K_FFN_STEM, 1, gx, 1, 1, 128u, 1, 1, 7, args);
}

#else /* !__linux__ && !_WIN32 */
/* Keep unsupported-OS translation unit non-empty (avoids MSVC C4206). */
int nr_opencl_xe2_stub_tu(void);
int nr_opencl_xe2_stub_tu(void) { return 0; }
#endif /* __linux__ || _WIN32 */
