/*
 * nr_opencl_xe2.c — Optional Intel Xe2 OpenCL 3.0 backend (2D-Block-IO + SG16 DPAS)
 * for libxmx. Opt-in via XMX_OPENCL=1 (bit-exact E4M3) or XMX_OPENCL=fast (no-e4m3).
 */
#include "nr_opencl_xe2.h"

#ifdef __linux__

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nr_opencl_xe2_src.h"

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
#define CL_EXTERNAL_MEMORY_HANDLE_DMA_BUF_KHR 0x2067

typedef cl_int (*pfn_clGetPlatformIDs)(cl_uint, cl_platform_id *, cl_uint *);
typedef cl_int (*pfn_clGetDeviceIDs)(cl_platform_id, cl_ulong, cl_uint, cl_device_id *, cl_uint *);
typedef cl_int (*pfn_clGetDeviceInfo)(cl_device_id, cl_uint, size_t, void *, size_t *);
typedef cl_context (*pfn_clCreateContext)(const cl_properties *, cl_uint, const cl_device_id *,
					  void (*)(const char *, const void *, size_t, void *),
					  void *, cl_int *);
typedef cl_command_queue (*pfn_clCreateCommandQueueWithProperties)(cl_context, cl_device_id,
								   const cl_properties *, cl_int *);
typedef cl_program (*pfn_clCreateProgramWithSource)(cl_context, cl_uint, const char **,
						    const size_t *, cl_int *);
typedef cl_program (*pfn_clCreateProgramWithBinary)(cl_context, cl_uint, const cl_device_id *,
						    const size_t *, const unsigned char **,
						    cl_int *, cl_int *);
typedef cl_int (*pfn_clBuildProgram)(cl_program, cl_uint, const cl_device_id *, const char *,
				     void (*)(cl_program, void *), void *);
typedef cl_int (*pfn_clGetProgramBuildInfo)(cl_program, cl_device_id, cl_uint, size_t, void *,
					    size_t *);
typedef cl_int (*pfn_clGetProgramInfo)(cl_program, cl_uint, size_t, void *, size_t *);
typedef cl_int (*pfn_clReleaseProgram)(cl_program);
typedef cl_kernel (*pfn_clCreateKernel)(cl_program, const char *, cl_int *);
typedef cl_kernel (*pfn_clCloneKernel)(cl_kernel, cl_int *);
typedef cl_int (*pfn_clReleaseKernel)(cl_kernel);
typedef cl_int (*pfn_clSetKernelArg)(cl_kernel, cl_uint, size_t, const void *);
typedef cl_mem (*pfn_clCreateBuffer)(cl_context, cl_ulong, size_t, void *, cl_int *);
typedef cl_mem (*pfn_clCreateBufferWithProperties)(cl_context, const cl_properties *, cl_ulong,
						   size_t, void *, cl_int *);
typedef cl_int (*pfn_clReleaseMemObject)(cl_mem);
typedef cl_int (*pfn_clEnqueueWriteBuffer)(cl_command_queue, cl_mem, cl_uint, size_t, size_t,
					   const void *, cl_uint, const cl_event *, cl_event *);
typedef cl_int (*pfn_clEnqueueReadBuffer)(cl_command_queue, cl_mem, cl_uint, size_t, size_t,
					  void *, cl_uint, const cl_event *, cl_event *);
typedef cl_int (*pfn_clEnqueueFillBuffer)(cl_command_queue, cl_mem, const void *, size_t, size_t,
					  size_t, cl_uint, const cl_event *, cl_event *);
typedef cl_int (*pfn_clEnqueueCopyBuffer)(cl_command_queue, cl_mem, cl_mem, size_t, size_t, size_t,
					  cl_uint, const cl_event *, cl_event *);
typedef cl_int (*pfn_clEnqueueNDRangeKernel)(cl_command_queue, cl_kernel, cl_uint, const size_t *,
					     const size_t *, const size_t *, cl_uint,
					     const cl_event *, cl_event *);
typedef cl_int (*pfn_clFinish)(cl_command_queue);

enum {
	K_GEMM_FP16 = 0,
	K_GEMM_RES_FP16,
	K_GEMM_RES_REV_FP16,
	K_GEMM_E4M3,
	K_GEMM_E4M3_REV,
	K_SPLITK_REDUCE,
	K_QKV_VIT_E4M3,
	K_QKV_WIN_FP16,
	K_QKV_WIN_E4M3,
	K_FFN_C32,
	K_FFN_STEM,
	K_FFN_MERGE,
	K_FFN_BRANCHED,
	K_WB_REG,
	K_WB_POOL,
	K_WB_HEAD,
	K_WATTN,
	K_GATTN,
	K_UNARY_E4M3_V4,
	K_UNARY_POOL2_V4,
	K_UNARY_UPSAMPLE_ADD_V4,
	K_UNARY_PAD_END_V4,
	K_UNARY_OP,
	K_COUNT
};

static const char *const KERNEL_NAMES[K_COUNT] = {
	"gemm_fp16", "gemm_residual_fp16", "gemm_residual_rev_fp16",
	"gemm_e4m3", "gemm_e4m3_rev", "splitk_reduce",
	"gemm_qkv_vit_e4m3", "gemm_qkv_win_fp16", "gemm_qkv_win_e4m3",
	"ffn_fused_c32", "ffn_fused_stem", "ffn_fused_merge", "ffn_fused_branched",
	"window_block_c32_reg", "window_block_c32_pool", "window_block_c32_head",
	"window_attention", "global_attention",
	"unary_e4m3_half_v4", "unary_pool2_v4", "unary_upsample_add_v4", "unary_pad_end_v4",
	"unary_op",
};

#define K_256_COUNT 13 /* indices 0..12 use 256-GRF; 13..22 use auto-large-GRF */

#define MAX_CL_BUFS 8192
#define MAX_CL_GRAPHS 128
#define MAX_CL_NODES 2048

struct cl_node {
	int is_copy;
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
};

struct cl_arg {
	int is_buf;
	int buf_id;
	size_t size;
	union {
		int32_t i32;
		uint32_t u32;
		float f32;
	} v;
};

static struct {
	int initialized;
	int active;
	int no_e4m3;
	void *dl;
	cl_device_id dev;
	cl_context ctx;
	cl_command_queue q;
	cl_program prog_256;
	cl_program prog_auto;
	cl_kernel kerns[K_COUNT];
	int dummy_buf;
	int splitk_buf;
	uint64_t splitk_cap;
	cl_mem bufs[MAX_CL_BUFS];
	uint64_t buf_sz[MAX_CL_BUFS];
	unsigned char buf_live[MAX_CL_BUFS];
	struct cl_graph graphs[MAX_CL_GRAPHS];
	int recording;
	int rec_n;
	struct cl_node rec_nodes[MAX_CL_NODES];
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
	pfn_clReleaseMemObject ReleaseMemObject;
	pfn_clEnqueueWriteBuffer EnqueueWriteBuffer;
	pfn_clEnqueueReadBuffer EnqueueReadBuffer;
	pfn_clEnqueueFillBuffer EnqueueFillBuffer;
	pfn_clEnqueueCopyBuffer EnqueueCopyBuffer;
	pfn_clEnqueueNDRangeKernel EnqueueNDRangeKernel;
	pfn_clFinish Finish;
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

static cl_program build_or_load_program(const char *opts, const char *tag, int *cache_hit)
{
	*cache_hit = 0;
	uint64_t h = 14695981039346656037ull;
	h = fnv1a64(NR_OPENCL_XE2_SRC, strlen(NR_OPENCL_XE2_SRC), h);
	h = fnv1a64(opts, strlen(opts), h);
	h = fnv1a64(cl.dev_name, strlen(cl.dev_name), h);
	h = fnv1a64(cl.drv_ver, strlen(cl.drv_ver), h);

	char cache_path[256];
	snprintf(cache_path, sizeof cache_path, "/tmp/nr_xe2_cl_%u_%s_%016llx.bin",
		 (unsigned)getuid(), tag, (unsigned long long)h);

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
	const char *src_ptr = NR_OPENCL_XE2_SRC;
	size_t src_len = strlen(src_ptr);
	cl_int err = 0;
	cl_program p = cl.CreateProgramWithSource(cl.ctx, 1, &src_ptr, &src_len, &err);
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
				char tmp_path[280];
				snprintf(tmp_path, sizeof tmp_path, "%s.%d.tmp", cache_path, (int)getpid());
				FILE *wf = fopen(tmp_path, "wb");
				if (wf) {
					if (fwrite(bin, 1, bin_sz, wf) == bin_sz) {
						fclose(wf);
						if (rename(tmp_path, cache_path) != 0) unlink(tmp_path);
					} else {
						fclose(wf);
						unlink(tmp_path);
					}
				}
			}
			free(bin);
		}
	}
	return p;
}

int nr_cl_init(void)
{
	if (cl.initialized) return cl.active ? 1 : 0;
	cl.initialized = 1;
	cl.dummy_buf = -1;
	cl.splitk_buf = -1;

	const char *env = getenv("XMX_OPENCL");
	if (!env || !*env || !strcmp(env, "0")) return 0;
	if (!strcmp(env, "fast") || !strcmp(env, "no-e4m3")) cl.no_e4m3 = 1;

	cl.dl = dlopen("libOpenCL.so.1", RTLD_LAZY);
	if (!cl.dl) {
		fprintf(stderr, "libxmx: XMX_OPENCL requested but libOpenCL.so.1 not found; using Vulkan\n");
		return 0;
	}

#define LOAD_SYM(field, name) do { \
	*(void **)(&cl.field) = dlsym(cl.dl, name); \
	if (!cl.field) { \
		fprintf(stderr, "libxmx: libOpenCL missing %s; using Vulkan\n", name); \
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
	LOAD_SYM(CreateBufferWithProperties, "clCreateBufferWithProperties");
	LOAD_SYM(ReleaseMemObject, "clReleaseMemObject");
	LOAD_SYM(EnqueueWriteBuffer, "clEnqueueWriteBuffer");
	LOAD_SYM(EnqueueReadBuffer, "clEnqueueReadBuffer");
	LOAD_SYM(EnqueueFillBuffer, "clEnqueueFillBuffer");
	LOAD_SYM(EnqueueCopyBuffer, "clEnqueueCopyBuffer");
	LOAD_SYM(EnqueueNDRangeKernel, "clEnqueueNDRangeKernel");
	LOAD_SYM(Finish, "clFinish");
#undef LOAD_SYM

	cl_platform_id plats[16];
	cl_uint np = 0;
	if (cl.GetPlatformIDs(16, plats, &np) != CL_SUCCESS || np == 0) {
		fprintf(stderr, "libxmx: no OpenCL platforms; using Vulkan\n");
		return 0;
	}

	cl_device_id chosen = NULL;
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
			int ok = strstr(exts, "cl_intel_subgroup_2d_block_io") != NULL &&
				 strstr(exts, "cl_intel_subgroup_matrix_multiply_accumulate") != NULL &&
				 strstr(exts, "cl_khr_external_memory") != NULL;
			free(exts);
			if (ok) {
				chosen = devs[di];
				break;
			}
		}
	}
	if (!chosen) {
		fprintf(stderr, "libxmx: no OpenCL GPU with Xe2 2D-Block-IO + DPAS + DMA-BUF; using Vulkan\n");
		return 0;
	}
	cl.dev = chosen;
	cl.GetDeviceInfo(cl.dev, CL_DEVICE_NAME, sizeof cl.dev_name - 1, cl.dev_name, NULL);
	cl.GetDeviceInfo(cl.dev, CL_DRIVER_VERSION, sizeof cl.drv_ver - 1, cl.drv_ver, NULL);

	cl_int err = 0;
	cl.ctx = cl.CreateContext(NULL, 1, &cl.dev, NULL, NULL, &err);
	if (!cl.ctx || err != CL_SUCCESS) {
		fprintf(stderr, "libxmx: clCreateContext failed (%d); using Vulkan\n", err);
		return 0;
	}
	cl.q = cl.CreateCommandQueueWithProperties(cl.ctx, cl.dev, NULL, &err);
	if (!cl.q || err != CL_SUCCESS) {
		fprintf(stderr, "libxmx: clCreateCommandQueueWithProperties failed (%d); using Vulkan\n", err);
		return 0;
	}

	const char *opts_256 = cl.no_e4m3 ? "-cl-intel-256-GRF-per-thread -DNO_E4M3=1"
					  : "-cl-intel-256-GRF-per-thread";
	const char *opts_auto = cl.no_e4m3 ? "-cl-intel-enable-auto-large-GRF-mode -DNO_E4M3=1"
					   : "-cl-intel-enable-auto-large-GRF-mode";
	int hit_256 = 0, hit_auto = 0;
	cl.prog_256 = build_or_load_program(opts_256, cl.no_e4m3 ? "256f" : "256", &hit_256);
	cl.prog_auto = build_or_load_program(opts_auto, cl.no_e4m3 ? "autof" : "auto", &hit_auto);
	if (!cl.prog_256 || !cl.prog_auto) {
		fprintf(stderr, "libxmx: OpenCL Xe2 build failed (%s); using Vulkan\n", nr_cl_error());
		return 0;
	}

	for (int i = 0; i < K_COUNT; ++i) {
		cl_program prog = (i < K_256_COUNT) ? cl.prog_256 : cl.prog_auto;
		cl.kerns[i] = cl.CreateKernel(prog, KERNEL_NAMES[i], &err);
		if (!cl.kerns[i] || err != CL_SUCCESS) {
			fprintf(stderr, "libxmx: clCreateKernel(%s) failed (%d); using Vulkan\n",
				KERNEL_NAMES[i], err);
			return 0;
		}
	}

	cl.dummy_buf = nr_cl_buf_create(64);
	if (cl.dummy_buf < 0) {
		fprintf(stderr, "libxmx: OpenCL dummy buf alloc failed; using Vulkan\n");
		return 0;
	}
	cl.active = 1;
	fprintf(stderr, "libxmx: OpenCL Xe2 backend active (%s, %s, cache=%s)\n",
		cl.dev_name, cl.no_e4m3 ? "fast/no-e4m3" : "exact/e4m3",
		(hit_256 && hit_auto) ? "hit" : "compiled");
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

int nr_cl_buf_import_fd(int fd, uint64_t bytes)
{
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

void nr_cl_buf_destroy(int cl_buf)
{
	if (cl_buf < 0 || cl_buf >= MAX_CL_BUFS || !cl.buf_live[cl_buf]) return;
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
	if (!bytes) return 0;
	cl_int err = cl.EnqueueWriteBuffer(cl.q, cl.bufs[cl_buf], 1, (size_t)off, (size_t)bytes,
					   src, 0, NULL, NULL);
	if (err != CL_SUCCESS) {
		cl_set_err("clEnqueueWriteBuffer failed (%d)", err);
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

static int ensure_splitk(uint64_t bytes)
{
	if (cl.splitk_buf >= 0 && cl.splitk_cap >= bytes) return cl.splitk_buf;
	if (cl.splitk_buf >= 0) {
		nr_cl_buf_destroy(cl.splitk_buf);
		cl.splitk_buf = -1;
		cl.splitk_cap = 0;
	}
	cl.splitk_buf = nr_cl_buf_create(bytes);
	if (cl.splitk_buf >= 0) cl.splitk_cap = bytes;
	return cl.splitk_buf;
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
	cl.recording = 1;
	return 0;
}

void nr_cl_rec_abort(void)
{
	clear_rec_nodes();
	cl.recording = 0;
}

static int rec_dispatch(int kid, cl_uint dim, size_t g0, size_t g1, size_t g2,
			size_t l0, size_t l1, size_t l2, int nargs, const struct cl_arg *args)
{
	if (!cl.recording) { cl_set_err("OpenCL not recording"); return -1; }
	if (cl.rec_n >= MAX_CL_NODES) { cl_set_err("OpenCL graph node limit exceeded"); return -1; }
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
	struct cl_node *nd = &cl.rec_nodes[cl.rec_n++];
	memset(nd, 0, sizeof *nd);
	nd->is_copy = 0;
	nd->kern = ck;
	nd->dim = dim;
	nd->gws[0] = g0; nd->gws[1] = g1; nd->gws[2] = g2;
	nd->lws[0] = l0; nd->lws[1] = l1; nd->lws[2] = l2;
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
	struct cl_node *nd = &cl.rec_nodes[cl.rec_n++];
	memset(nd, 0, sizeof *nd);
	nd->is_copy = 1;
	nd->c_src = cl.bufs[src];
	nd->c_dst = cl.bufs[dst];
	nd->c_so = (size_t)src_off;
	nd->c_do = (size_t)dst_off;
	nd->c_sz = (size_t)bytes;
	return 0;
}

static int run_nodes(const struct cl_node *nodes, int count)
{
	for (int i = 0; i < count; ++i) {
		cl_int err;
		if (nodes[i].is_copy) {
			err = cl.EnqueueCopyBuffer(cl.q, nodes[i].c_src, nodes[i].c_dst,
						   nodes[i].c_so, nodes[i].c_do, nodes[i].c_sz,
						   0, NULL, NULL);
		} else {
			err = cl.EnqueueNDRangeKernel(cl.q, nodes[i].kern, nodes[i].dim, NULL,
						      nodes[i].gws, nodes[i].lws, 0, NULL, NULL);
		}
		if (err != CL_SUCCESS) {
			cl_set_err("OpenCL enqueue failed at node %d (%d)", i, err);
			return -1;
		}
	}
	cl_int err = cl.Finish(cl.q);
	if (err != CL_SUCCESS) {
		cl_set_err("clFinish failed (%d)", err);
		return -1;
	}
	return count;
}

int nr_cl_graph_capture(int *out_passes)
{
	if (!cl.recording) { cl_set_err("OpenCL not recording"); return -1; }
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
	if (out_passes) *out_passes = cl.rec_n;
	cl.rec_n = 0; /* ownership transferred to graph */
	cl.recording = 0;
	return gid;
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
	cl.graphs[cl_graph] = (struct cl_graph){0};
}

/* ---- Helpers to construct cl_arg lists ---- */
static inline struct cl_arg A_BUF(int id) { struct cl_arg a = {1, id, 0, {0}}; return a; }
static inline struct cl_arg A_I32(int32_t v) { struct cl_arg a = {0, -1, 4, {.i32 = v}}; return a; }
static inline struct cl_arg A_U32(uint32_t v) { struct cl_arg a = {0, -1, 4, {.u32 = v}}; return a; }
static inline struct cl_arg A_F32(float v) { struct cl_arg a = {0, -1, 4, {.f32 = v}}; return a; }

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
		sg_n = 1u;
		sg_m = (M >= 64u) ? 2u : 1u;
		unsigned gn = (N + 31u) / 32u;
		unsigned gm = (M + 32u * sg_m - 1u) / (32u * sg_m);
		struct cl_arg args1[] = {
			A_BUF(a), A_BUF(b), A_BUF(partials), A_BUF(skip), A_BUF(cos_buf),
			A_I32((int32_t)M), A_I32((int32_t)N), A_I32((int32_t)K), A_U32(flags),
			A_I32((int32_t)sg_n), A_I32((int32_t)sk),
		};
		if (rec_dispatch(K_GEMM_E4M3, 3, gn * 16u, gm * sg_m, sk, 16u, sg_m, 1, 11, args1) != 0)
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
	choose_gemm_wg(M, N, &sg_m, &sg_n);
	if (M <= 192u) sg_n = 1u;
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

int nr_cl_rec_window_attention(int q, int k, int v, int bias, int out,
			       unsigned batches, unsigned heads, unsigned merged)
{
	struct cl_arg args[] = {
		A_BUF(q), A_BUF(k), A_BUF(v), A_BUF(bias), A_BUF(out),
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
	int pad_top = (int)(pad >> 16), pad_left = (int)(pad & 0xFFFFu);
	if (flags & 0x800000u) {
		struct cl_arg args[] = {
			A_BUF(image), A_BUF(qkv), A_BUF(proj), A_BUF(target),
			A_BUF(bias), A_BUF(cos_buf), A_BUF(scale), A_BUF(pooled),
			A_I32((int32_t)windows), A_I32((int32_t)height), A_I32((int32_t)width),
			A_I32((int32_t)across), A_I32(pad_top), A_I32(pad_left),
		};
		return rec_dispatch(K_WB_POOL, 1, (size_t)windows * 128u, 1, 1, 128u, 1, 1, 14, args);
	}
	if (flags & 0x1000000u) {
		int out_cols = (flags & 0x2000000u) ? 16 : 4;
		struct cl_arg args[] = {
			A_BUF(image), A_BUF(qkv), A_BUF(proj), A_BUF(target),
			A_BUF(bias), A_BUF(cos_buf), A_BUF(scale), A_BUF(pooled),
			A_I32((int32_t)windows), A_I32((int32_t)height), A_I32((int32_t)width),
			A_I32((int32_t)across), A_I32(pad_top), A_I32(pad_left), A_I32(out_cols),
		};
		return rec_dispatch(K_WB_HEAD, 1, (size_t)windows * 128u, 1, 1, 128u, 1, 1, 15, args);
	}
	struct cl_arg args[] = {
		A_BUF(image), A_BUF(qkv), A_BUF(proj), A_BUF(target),
		A_BUF(bias), A_BUF(cos_buf), A_BUF(scale),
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

#else /* !__linux__ */
/* Keep non-Linux translation unit non-empty (avoids MSVC C4206). */
int nr_opencl_xe2_stub_tu(void);
int nr_opencl_xe2_stub_tu(void) { return 0; }
#endif /* __linux__ */
