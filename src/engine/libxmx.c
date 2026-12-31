/*
 * libxmx — a resident Vulkan compute context for the Xe2 XMX GEMM.
 *
 * The subprocess runner built a whole Vulkan instance, device and pipeline for every
 * matmul, which cost ~80 ms of fixed overhead per call and made any timing
 * meaningless. This keeps all of that alive across calls and reuses growable
 * host-visible buffers, so a dispatch costs a memcpy, a submit and a fence wait.
 *
 * Build: cc -O2 -shared -fPIC -I<vulkan headers> -o libxmx.so libxmx.c -lvulkan
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#ifndef _WIN32
#include <unistd.h>   /* close: an import's file descriptor that did not import */
#endif
#ifdef _WIN32
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#ifdef small
#undef small /* Windows RPC headers define this token; GEMM uses a local name. */
#endif
#endif
#include <vulkan/vulkan.h>
#include "nr_opencl_xe2.h"

/* A lost device is recorded as well as described: it is the one failure after which nothing
 * on this device can succeed again, so a caller has to be able to tell it from the rest
 * without reading the message. It stays set. */
#define FAIL(msg, r) do { int fail_code = (int)(r); \
	if (fail_code == VK_ERROR_DEVICE_LOST) g.lost = 1; \
	snprintf(g.err, sizeof g.err, "%s (%d)", msg, fail_code); return -1; } while (0)

struct buf { VkBuffer b; VkDeviceMemory m; void *p; VkDeviceSize cap; };

static struct {
	VkInstance inst; VkPhysicalDevice pd; VkDevice dev; VkQueue q; uint32_t qi;
	VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe;
	VkPipelineLayout plb; VkPipeline pipeb;
	VkDescriptorPool dpool; VkDescriptorSet set;
	VkCommandPool cpool; VkCommandBuffer cb; VkFence fence;
	struct buf A, B, C;
	/* resident path */
	VkPipelineLayout rpl; VkPipeline rgemm, rtiled, rstaged, runary, rrow, rhistory, rwindow[2];
	VkPipeline rffn;          /* the fused feed-forward, built on first use */
	/* the staged kernel on 32-row blocks, with a 32- and a 64-deep K step */
	VkPipeline rstaged32[2];
	VkPipeline rstaged_wide;  /* 128x64 wide GEMMs */
	VkPipeline rrows;         /* the whole-row softmax on 256 lanes */
	VkPipeline rblock;        /* a 32-channel window block's attention half, built on first use */
	VkPipeline rblock_wide[2]; /* 64- and 128-channel window blocks' attention halves (heads 2 and 4) */
	VkPipeline rglobal;       /* a bottleneck block's attention in one pass, likewise */
	char *rpaths[15];
	unsigned specialize;
	unsigned tiling, tilem, tilen;
	int syncing;
	unsigned staging;
	unsigned staged_partial;  /* the staged kernel takes M that is not whole 64-row blocks */
	unsigned staged32;        /* M of 32 or fewer takes the 32-row staged build */
	unsigned staged_wide;     /* 128x64 staged build */
	unsigned staged32_calls;  /* how many GEMMs it has recorded: tests check the routing */
	unsigned staged_calls;    /* GEMMs recorded on the staged kernel, either build: the same */
	VkCommandBuffer rcb; VkFence rfence; int recording, recorded, rready;
	/* transfers have their own command buffer: the weights are created while the
	 * frame's graph is being recorded, so a staged upload cannot borrow `rcb` */
	VkCommandBuffer tcb; VkFence tfence;
	/* GPU-side profiling. One timestamp after each recorded pass, so pass i costs
	 * ts[i+1]-ts[i]; the barrier between passes makes that attribution exact. */
	VkQueryPool qpool; unsigned prof, prof_n; float ts_period;
	char name[256]; char err[256]; char memory[256]; char memory_read[256];
	int ready, lost, discrete, unmapped, external, external_semaphore, external_pending, resident_pending, transfer_pending;
	int driver;                /* the device's VkDriverId, 0 where Vulkan 1.2 cannot say (xmx_init) */
	int low_latency;           /* the driver asked for its low-latency clock strategy (xmx_init) */
	unsigned char device_uuid[VK_UUID_SIZE], driver_uuid[VK_UUID_SIZE];
	/* A D3D12 client names its adapter by LUID and hands over a fence, which Vulkan takes
	 * as a timeline semaphore (xmx_sem_import_d3d12). */
	unsigned char device_luid[VK_LUID_SIZE];
	int luid_valid, timeline;
	int pin32;                /* pipelines require 32-lane subgroups (build_pipeline_spec) */
	int half_by_cast;         /* half_round's spelling, constant 1 on every pipeline (xmx_init) */
	int staged_packed;        /* raw 128-bit staged operand copies, constant 2 (xmx_init) */
	int staged_walk_y;        /* the staged GEMM's blocks read from a Y-major walk, constant 3 */
	int preserve16;           /* float16 subnormals kept: DenormPreserve 16 on every module (xmx_init) */
	int e4m3_weights;         /* the bottleneck's weights kept as E4M3 bytes (xmx_init) */
	int weights_by_column;    /* the graph keeps its wide weights by column, N x K (xmx_init) */
	int shape_unoffered;      /* the device runs the network's 8x16x16 without offering it */
	int prefer_tiled;         /* plain GEMMs on the tiled kernel, not the staged one (xmx_init) */
	int fused_by_column;      /* the fused kernels' shared-memory B by column, constant 4 */
	int e4m3_magic;           /* the E4M3 rounding by a magic constant (publish.glsl), constant 5 */
	int staged_window_packed; /* the staged GEMM's window gather on its packed loads, constant 12 */
	int vec4_stores;          /* float32 outputs stored 16 bytes at a time, constant 13 */
	int divide_f64;          /* the image shaders' division through double (xmx_init) */
	int has_int16;            /* device supports shaderInt16 (xmx_init) */
	int window_in_regs;       /* window_block.comp keeps intermediates in registers, constant 6 */
	int window_bits16;        /* window_block uses window_block_b16.spv (-DBITS16=1) */
	int window_slm_mode;      /* window_block SLM layout: 0=16KB, 1=12KB, 2=8KB, constant 7 */
	int window_probed;        /* window_layout_probe.spv ran */
	int window_layout_ok;     /* 8x16 Acc(f32/f16) matches A(f16) at subgroup 32 */
	int ffn_in_regs;          /* ffn_fused.comp keeps intermediates in registers, constant 9 */
	int ffn_stem_reload;      /* ffn_fused.comp reloads stem features in epilogue, constant 10 */
	int ffn_direct_epi;       /* ffn_fused.comp writes epilogue directly from regs, constant 11 */
	/* XMX_PIPELINE_STATS=FILE: what the driver's compiler made of each pipeline, appended to
	 * FILE through VK_KHR_pipeline_executable_properties, where the device has it */
	FILE *stats;
	PFN_vkGetPipelineExecutablePropertiesKHR stats_props;
	PFN_vkGetPipelineExecutableStatisticsKHR stats_values;
	PFN_vkGetPipelineExecutableInternalRepresentationsKHR stats_ir;
	const char *ir_dir;       /* XMX_PIPELINE_IR: a folder for the compiled code, with the stats */
	struct buf stage;
	int cl_active;
	int rec_cl;
	int cl_shadow_count;
	int cl_fallback_logged;
	int rec_sh_in[64], rec_n_sh_in;
	int rec_sh_out[64], rec_n_sh_out;
	int rec_has_ts;
	uint64_t next_buf_gen;
#ifdef _WIN32
	PFN_vkGetMemoryWin32HandleKHR get_mem_win32;
#else
	PFN_vkGetMemoryFdKHR get_mem_fd;
#endif
} g;

#define MAX_SPECIALIZED 512
static struct {
	unsigned family, flags;
	VkPipeline pipeline;
} specialized[MAX_SPECIALIZED];
static unsigned specialized_count;

/* Image passes share the resident device and its recorded command stream. Their
 * push layouts are shader-specific, bounded by the same 128-byte Vulkan floor. */
enum { IMG_UNKNOWN = 0, IMG_PREP = 1, IMG_COMPOSE = 2, IMG_STATS = 3, IMG_HISTORY = 4 };
#define MAX_IMAGE_PIPELINES 16
static struct { VkPipeline pipeline; char *path; int kind; } image_pipelines[MAX_IMAGE_PIPELINES];

#define MAX_GRAPHS 128
static struct { VkCommandBuffer commands; int passes; unsigned stamps; unsigned char *kinds;
		int cl_id_plus1; int *sh_in, n_sh_in, *sh_out, n_sh_out; }
	graphs[MAX_GRAPHS];

/* A pass's kind is `family * 32 + subkind`, so a unary or row pass is attributed to the
 * specific operation it runs rather than lumped in with its family. Families below. */
#define MAX_STAMPS 8192
#define PROF_KINDS 256
enum { PK_GEMM = 0, PK_TILED, PK_STAGED, PK_UNARY, PK_ROW, PK_HISTORY, PK_COPY, PK_START = 7 };
static unsigned char stamp_kind[MAX_STAMPS];
static double prof_ms[PROF_KINDS];
static unsigned prof_hits[PROF_KINDS];
/* Every pass's own duration, in recording order, since the last reset: what the totals
 * above sum away. `frame_profile.py --calls` pairs it with the calls that recorded them. */
static double prof_each[MAX_STAMPS];
static unsigned char prof_each_kind[MAX_STAMPS];   /* the kind each timed pass was stamped with */
static unsigned prof_each_n;

/* Device-resident buffers. The graph's activations live here between blocks instead
 * of being read back to the host after every GEMM; on a shared-memory APU the mapping
 * is HOST_CACHED, so the host can still write inputs and read outputs in place. */
#define MAX_RBUF 8192
struct rbuf { VkBuffer b; VkDeviceMemory m; void *p; VkDeviceAddress addr;
		 VkDeviceSize size; uint64_t gen; int live, mapped;
		 int e4m3;   /* E4M3 bytes, a GEMM's B only (xmx_buf_mark_e4m3) */
		 int by_column;   /* N x K, a GEMM's B only (xmx_buf_mark_by_column) */
		 int cl_buf_plus1;   /* 0 = none, id+1 = OpenCL buffer id */
		 int cl_exportable;  /* 1 = Vulkan memory exported via OPAQUE_FD / OPAQUE_WIN32 */
		 int cl_shadow;      /* 1 = OpenCL shadow synced with Vulkan buffer */
		 int cl_shadow_in;   /* 1 = upload Vulkan -> OpenCL before OpenCL execution */
		 int cl_shadow_out;  /* 1 = download OpenCL -> Vulkan after OpenCL execution */
		 int cl_dirty;       /* 1 = host/Vulkan wrote buffer since last OpenCL upload */
		 int cl_host_direct; /* 1 = caller took raw mapped pointer via xmx_buf_ptr */
		 int cl_vnni_ready;  /* 1 = E4M3 bytes repacked to Pre-VNNI */
		 uint32_t head64[16]; int has_head64; };
static struct rbuf rbufs[MAX_RBUF];

static int begin_transfer(void);
static int submit_transfer(void);
static int ensure_stage(VkDeviceSize size);

static void cl_mark_all_shadows_dirty(void)
{
	if (!g.cl_shadow_count) return;
	for (int i = 0; i < MAX_RBUF; i++)
		if (rbufs[i].live && rbufs[i].cl_shadow)
			rbufs[i].cl_dirty = 1;
}

static int cl_upload_from_rbuf(int id, int cid)
{
	if (rbufs[id].mapped && rbufs[id].p) {
		if (nr_cl_buf_upload(cid, rbufs[id].p, 0, (uint64_t)rbufs[id].size) != 0)
			FAIL(nr_cl_error(), -1);
		rbufs[id].cl_dirty = 0;
		return 0;
	}
	if (rbufs[id].b) {
		if (ensure_stage(rbufs[id].size)) return -1;
		if (begin_transfer()) return -1;
		VkBufferCopy region = { .srcOffset = 0, .dstOffset = 0, .size = rbufs[id].size };
		vkCmdCopyBuffer(g.tcb, rbufs[id].b, g.stage.b, 1, &region);
		if (submit_transfer()) return -1;
		if (nr_cl_buf_upload(cid, g.stage.p, 0, (uint64_t)rbufs[id].size) != 0)
			FAIL(nr_cl_error(), -1);
		rbufs[id].cl_dirty = 0;
		return 0;
	}
	return 0;
}

static int cl_upload_from_rbuf_async(int id, int cid)
{
	if (!rbufs[id].cl_dirty && !rbufs[id].cl_host_direct) return 0;
	if (rbufs[id].mapped && rbufs[id].p) {
		if (nr_cl_buf_upload_async(cid, rbufs[id].p, 0, (uint64_t)rbufs[id].size) != 0)
			FAIL(nr_cl_error(), -1);
		rbufs[id].cl_dirty = 0;
		return 0;
	}
	return cl_upload_from_rbuf(id, cid);
}

static int cl_download_to_rbuf(int id, int cid)
{
	if (rbufs[id].mapped && rbufs[id].p) {
		if (nr_cl_buf_download(cid, rbufs[id].p, 0, (uint64_t)rbufs[id].size) != 0)
			FAIL(nr_cl_error(), -1);
		return 0;
	}
	if (rbufs[id].b) {
		if (ensure_stage(rbufs[id].size)) return -1;
		if (nr_cl_buf_download(cid, g.stage.p, 0, (uint64_t)rbufs[id].size) != 0)
			FAIL(nr_cl_error(), -1);
		if (begin_transfer()) return -1;
		VkBufferCopy region = { .srcOffset = 0, .dstOffset = 0, .size = rbufs[id].size };
		vkCmdCopyBuffer(g.tcb, g.stage.b, rbufs[id].b, 1, &region);
		if (submit_transfer()) return -1;
		return 0;
	}
	return 0;
}

static void rec_shadow_add(int id, int is_write)
{
	int *arr = is_write ? g.rec_sh_out : g.rec_sh_in;
	int *cnt = is_write ? &g.rec_n_sh_out : &g.rec_n_sh_in;
	for (int i = 0; i < *cnt; i++) if (arr[i] == id) return;
	if (*cnt < 64) arr[(*cnt)++] = id;
}

static void rec_shadows_clear(void)
{
	g.rec_n_sh_in = 0;
	g.rec_n_sh_out = 0;
	g.rec_has_ts = 0;
}

static int cl_sync_id_list_in(const int *ids, int count)
{
	for (int i = 0; i < count; i++) {
		int id = ids[i];
		if (id >= 0 && id < MAX_RBUF && rbufs[id].live && rbufs[id].cl_shadow
		    && !rbufs[id].e4m3 && rbufs[id].cl_buf_plus1 > 0) {
			if (cl_upload_from_rbuf_async(id, rbufs[id].cl_buf_plus1 - 1) != 0) return -1;
		}
	}
	return 0;
}

static int cl_enqueue_shadow_outs(const int *ids, int count, int region_id,
				  int *deferred, int *n_deferred, int deferred_cap)
{
	*n_deferred = 0;
	for (int i = 0; i < count; i++) {
		int id = ids[i];
		if (id < 0 || id >= MAX_RBUF || !rbufs[id].live || !rbufs[id].cl_shadow
		    || rbufs[id].cl_buf_plus1 <= 0)
			continue;
		if (rbufs[id].mapped && rbufs[id].p) {
			uint64_t sz = (uint64_t)rbufs[id].size;
			if (id == region_id && sz > 32ull) sz = 32ull;
			if (nr_cl_buf_download_async(rbufs[id].cl_buf_plus1 - 1, rbufs[id].p, 0, sz) != 0)
				FAIL(nr_cl_error(), -1);
		} else if (*n_deferred < deferred_cap) {
			deferred[(*n_deferred)++] = id;
		}
	}
	return 0;
}

static int cl_sync_id_list_out(const int *ids, int count)
{
	for (int i = 0; i < count; i++) {
		int id = ids[i];
		if (id >= 0 && id < MAX_RBUF && rbufs[id].live && rbufs[id].cl_shadow
		    && rbufs[id].cl_buf_plus1 > 0) {
			if (cl_download_to_rbuf(id, rbufs[id].cl_buf_plus1 - 1) != 0) return -1;
		}
	}
	return 0;
}

static void add_unique_id(int *dst, int *n, int cap, int id)
{
	if (id < 0 || id >= MAX_RBUF || !rbufs[id].live || !rbufs[id].cl_shadow || rbufs[id].cl_buf_plus1 <= 0)
		return;
	for (int i = 0; i < *n; i++) if (dst[i] == id) return;
	if (*n < cap) dst[(*n)++] = id;
}

static int cl_buf_of_rw(int id, int is_write)
{
	if (id < 0) return -1;
	if (id >= MAX_RBUF || !rbufs[id].live) return -1;
	if (rbufs[id].cl_buf_plus1 > 0) {
		if (rbufs[id].cl_shadow) {
			if (is_write) rbufs[id].cl_shadow_out = 1;
			else rbufs[id].cl_shadow_in = 1;
			if (g.recording) rec_shadow_add(id, is_write);
		}
		return rbufs[id].cl_buf_plus1 - 1;
	}
#ifdef _WIN32
	if (rbufs[id].cl_exportable && g.get_mem_win32) {
		int mode = nr_cl_has_ext_mem();
		VkMemoryGetWin32HandleInfoKHR ghi = {
			.sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,
			.memory = rbufs[id].m,
			.handleType = (mode == 2)
				? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT
				: VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
		};
		HANDLE h = NULL;
		if (g.get_mem_win32(g.dev, &ghi, &h) == VK_SUCCESS && h != NULL) {
			int cid = nr_cl_buf_import_win32((void *)h, (uint64_t)rbufs[id].size);
			if (mode == 1) CloseHandle(h);
			if (cid >= 0) {
				rbufs[id].cl_buf_plus1 = cid + 1;
				return cid;
			}
		}
		if (!g.cl_fallback_logged) {
			g.cl_fallback_logged = 1;
			fprintf(stderr, "libxmx: OpenCL Win32 zero-copy import unavailable (%s); using shadow sync\n",
				nr_cl_error());
		}
	}
#else
	if (rbufs[id].cl_exportable && g.get_mem_fd) {
		VkMemoryGetFdInfoKHR gfi = {
			.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
			.memory = rbufs[id].m,
			.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
		};
		int fd = -1;
		if (g.get_mem_fd(g.dev, &gfi, &fd) == VK_SUCCESS && fd >= 0) {
			int cid = nr_cl_buf_import_fd(fd, (uint64_t)rbufs[id].size);
			close(fd);
			if (cid >= 0) {
				rbufs[id].cl_buf_plus1 = cid + 1;
				return cid;
			}
		}
		if (!g.cl_fallback_logged) {
			g.cl_fallback_logged = 1;
			fprintf(stderr, "libxmx: OpenCL DMA-BUF zero-copy import unavailable (%s); using shadow sync\n",
				nr_cl_error());
		}
	}
#endif
	/* Shadow fallback: keep HOST_CACHED (kind==1) or non-imported Vulkan buffers on Vulkan
	 * and sync through a dedicated OpenCL shadow before/after OpenCL execution. */
	if (g.cl_active && (rbufs[id].mapped || rbufs[id].b)) {
		int cid = nr_cl_buf_create((uint64_t)rbufs[id].size);
		if (cid < 0) return -1;
		if (is_write && rbufs[id].mapped && rbufs[id].p)
			nr_cl_buf_upload(cid, rbufs[id].p, 0, (uint64_t)rbufs[id].size);
		rbufs[id].cl_buf_plus1 = cid + 1;
		rbufs[id].cl_shadow = 1;
		rbufs[id].cl_dirty = 1;
		g.cl_shadow_count++;
		if (is_write) rbufs[id].cl_shadow_out = 1;
		else rbufs[id].cl_shadow_in = 1;
		if (g.recording) rec_shadow_add(id, is_write);
		return cid;
	}
	return -1;
}

static int cl_buf_in(int id) { return cl_buf_of_rw(id, 0); }
static int cl_buf_out(int id) { return cl_buf_of_rw(id, 1); }

static int cl_weight_of(int id, unsigned K, unsigned N, int *is_e4m3)
{
	int cid = cl_buf_in(id);
	if (cid < 0) return -1;
	*is_e4m3 = rbufs[id].e4m3;
	if (rbufs[id].e4m3 && !rbufs[id].cl_vnni_ready) {
		if (rbufs[id].cl_shadow && cl_upload_from_rbuf(id, cid) != 0) return -1;
		if (nr_cl_repack_e4m3_to_vnni(cid, K, N) != 0) return -1;
		rbufs[id].cl_vnni_ready = 1;
	}
	return cid;
}

static int ensure_cl_rec(void)
{
	if (g.rec_cl == 1) return 0;
	if (g.rec_cl == 0) FAIL("cannot mix OpenCL and Vulkan ops in one recording", 0);
	g.rec_cl = 1;
	return nr_cl_rec_begin();
}

static int ensure_vk_rec(void)
{
	if (g.rec_cl == 0) return 0;
	if (g.rec_cl == 1) FAIL("cannot mix Vulkan and OpenCL ops in one recording", 0);
	g.rec_cl = 0;
	return 0;
}

struct push {
	uint64_t a, b, c, d;
	uint32_t m, n, k, batch, sa, sb, sc, flags;
	float p0, p1, p2, p3;
	uint32_t lda, ldb, ldc, spare;
	/* The fused residual (`gemm_resident.comp`, `residual_epilogue.glsl`): the skip
	 * travels in `d`, its per-channel cosine here, and a window-layout projection also
	 * needs the image it writes back into. Appended, so no earlier offset moves. */
	uint64_t residual_cos;
	uint32_t image_h, image_w, window_cols, window_pad;
	/* The QKV projection's epilogue (`qkv_epilogue.glsl`): the query's per-head scale.
	 * 128 bytes in all, the push-constant size every Vulkan device must support. */
	uint64_t qkv_scale;
};
_Static_assert(offsetof(struct push, lda) == 80, "attention QKV scale pointer ABI");
_Static_assert(offsetof(struct push, residual_cos) == 96, "residual epilogue ABI");
_Static_assert(offsetof(struct push, qkv_scale) == 120, "QKV epilogue ABI");
_Static_assert(offsetof(struct push, p0) == 64, "the merged feed-forward reads p0-p1 as an address");
_Static_assert(sizeof(struct push) == 128, "push block matches the GEMM shaders");

const char *xmx_error(void) { return g.err; }
int xmx_device_lost(void) { return g.lost; }
/* Asked before the first buffer exists — which is when the daemon logs it — the answer is
 * still knowable: run the same choice against every type the device has. */
static uint32_t memtype(uint32_t bits, VkMemoryPropertyFlags want, int host_read);
const char *xmx_memory(void)
{
	static char both[600];
	if (!g.ready) return "not initialised";
	if (!g.memory[0])
		memtype(~0u, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
			| VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
	if (!g.memory_read[0])
		memtype(~0u, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
			| VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
	if (!g.memory[0]) return "no host-visible memory type";
	snprintf(both, sizeof both, "%s%s%s", g.memory,
		 g.memory_read[0] ? "; " : "", g.memory_read);
	return both;
}
const char *xmx_device(void) { return g.name; }

/* Where the operands live, which is not the same question on the two kinds of GPU.
 *
 * On this shared-memory APU, HOST_CACHED first: memoryTypes[1] is
 * DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT and memoryTypes[2] is the same plus
 * HOST_CACHED, and taking the first match landed on the uncached one, where reading the
 * result back ran at ~80 MB/s and buried a 1.35 TFLOP/s kernel: a 147456x32x128 GEMM
 * spent 1073 ms moving 85 MB.
 *
 * On a discrete GPU that preference is a trap. HOST_CACHED there means system memory, so
 * every operand would be read across PCIe while the card's own memory sits unused —
 * consistent with an Arc B580 measuring 50-141 GFLOP/s on shapes this iGPU runs at
 * 1027-3470. So device-local first there, which resizable BAR makes host-visible as well.
 * With the BAR unresized that window is 256 MB, far under the buffers a frame needs, and
 * preferring it would turn a slow run into a failed allocation — hence the heap-size floor,
 * which sends such a card back to system memory. Untested: there is no discrete GPU on the
 * machine this was written on. */
#define HOST_VISIBLE_VRAM_FLOOR (1024ull * 1024 * 1024)

/* Two ways to reach the card's memory, and the second one is not optional.
 *
 * Where the whole of VRAM is host-visible — a shared-memory APU, or a discrete card with
 * resizable BAR — the graph's buffers are mapped and the host writes into them directly.
 * Where it is not, a mapped buffer can only be system memory, which is the 50x trap
 * (`notes/phase63`). Then the graph's buffers are device-local and unmapped, and the host
 * reaches them through copies.
 *
 * `XMX_STAGING=1` forces the second path on hardware that would take the first. That is
 * how it is tested here: correctness does not depend on where the memory is, so the iGPU
 * can run the code a card without resizable BAR would run. */
static int want_unmapped(void)
{
	const char *forced = getenv("XMX_STAGING");
	if (forced && *forced) return atoi(forced) != 0;
	if (!g.discrete) return 0;
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(g.pd, &mp);
	const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
					 | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
	for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
		if ((mp.memoryTypes[i].propertyFlags & want) == want
		    && mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size >= HOST_VISIBLE_VRAM_FLOOR)
			return 0;                      /* resizable BAR: map it and write in place */
	return 1;
}

static void note_memory(const VkPhysicalDeviceMemoryProperties *mp, uint32_t type, int host_read);

/* Device-local for the graph, host-visibility not required. */
static uint32_t memtype_device(uint32_t bits)
{
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(g.pd, &mp);
	for (uint32_t pass = 0; pass < 2; pass++)
		for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
			VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
			if (!(bits & (1u << i))) continue;
			if (!(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
			/* first pass prefers memory the host cannot see, which on a discrete
			 * card is the card's own and on this APU does not exist */
			if (!pass && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
			note_memory(&mp, i, 0);
			return i;
		}
	return UINT32_MAX;
}

/* Say where the buffers went, in one line, because the answer decides everything about
 * this machine's speed and nobody can see it from outside: on a discrete card, operands in
 * system memory are read across PCIe, and that is what an unresized BAR leaves us with. */
static void note_memory(const VkPhysicalDeviceMemoryProperties *mp, uint32_t type, int host_read)
{
	VkMemoryPropertyFlags f = mp->memoryTypes[type].propertyFlags;
	double heap = (double)mp->memoryHeaps[mp->memoryTypes[type].heapIndex].size / (1 << 30);
	const char *where = (!host_read && g.unmapped)
		? ((f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
		   ? "card memory, unmapped by choice (staging forced)"
		   : "card memory, not host-visible: the host reaches it by copies")
		: host_read
		? ((f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
		   ? "readback cached"
		   : "READBACK UNCACHED - the host reads the head with a stride, and on a discrete "
		     "card that is a strided read across PCIe")
		: !g.discrete ? "shared memory (one pool)"
		: (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
		? "card memory"
		: "SYSTEM MEMORY ACROSS PCIE - resizable BAR is off, or its window is under 1 GiB";
	char *slot = host_read ? g.memory_read : g.memory;
	size_t room = host_read ? sizeof g.memory_read : sizeof g.memory;
	snprintf(slot, room, "%s: type %u, heap %.1f GiB,%s%s%s%s", where, type, heap,
		 (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? " DEVICE_LOCAL" : "",
		 (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? " HOST_VISIBLE" : "",
		 (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? " HOST_COHERENT" : "",
		 (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? " HOST_CACHED" : "");
}
static uint32_t memtype(uint32_t bits, VkMemoryPropertyFlags want, int host_read)
{
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(g.pd, &mp);
	/* A buffer the host reads is the exception to the rule above. The head comes back as
	 * four of every sixteen floats — a strided read — and uncached memory serves that at a
	 * fraction of its streaming rate, which on a discrete card is a fraction of PCIe. The
	 * device writes it once; the host reads it once. Cached wins that trade even when the
	 * cached memory is on the other side of the bus. */
	const VkMemoryPropertyFlags prefer[3] = {
		(host_read || !g.discrete) ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT
					   : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
		(host_read || !g.discrete) ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
					   : VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
		0 };
	for (uint32_t pass = 0; pass < 3; pass++) {
		VkMemoryPropertyFlags need = want | prefer[pass];
		for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
			if (!(bits & (1u << i))) continue;
			if ((mp.memoryTypes[i].propertyFlags & need) != need) continue;
			if (g.discrete && !host_read && (need & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
			    && mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size < HOST_VISIBLE_VRAM_FLOOR)
				continue;
			note_memory(&mp, i, host_read);
			return i;
		}
	}
	return UINT32_MAX;
}

/* `words` with DenormPreserve declared for 16-bit floats on every entry point, or NULL when
 * there is nothing to add: a module that already declares a 16-bit denorm mode keeps its own
 * (src/bench/denorm_mode.py's copies do), and SPIR-V before 1.4 would need
 * SPV_KHR_float_controls, which this does not add. The caller frees the result. */
static uint32_t *declare_preserve16(const uint32_t *words, size_t n, size_t *out_n)
{
	enum { CAPABILITY = 17, ENTRY_POINT = 15, EXECUTION_MODE = 16, EXECUTION_MODE_ID = 331,
	       DENORM_PRESERVE = 4459, DENORM_FLUSH = 4460, CAP_DENORM_PRESERVE = 4464 };
	if (n < 5 || words[0] != 0x07230203u || words[1] < 0x00010400u) return NULL;
	size_t cap_end = 0, mode_end = 0, entries = 0;
	int has_cap = 0;
	for (size_t i = 5; i < n;) {
		uint32_t count = words[i] >> 16, op = words[i] & 0xffffu;
		if (count == 0 || i + count > n) return NULL;
		if (op == CAPABILITY) {
			cap_end = i + count;
			if (count > 1 && words[i + 1] == CAP_DENORM_PRESERVE) has_cap = 1;
		}
		if (op == ENTRY_POINT) entries++;
		if (op == ENTRY_POINT || op == EXECUTION_MODE || op == EXECUTION_MODE_ID) mode_end = i + count;
		if (op == EXECUTION_MODE && count >= 4 && words[i + 3] == 16
		    && (words[i + 2] == DENORM_PRESERVE || words[i + 2] == DENORM_FLUSH))
			return NULL;
		i += count;
	}
	if (!cap_end || !mode_end || !entries || cap_end > mode_end) return NULL;
	size_t m = n + (has_cap ? 0 : 2) + 4 * entries;
	uint32_t *out = malloc(m * sizeof *out);
	if (!out) return NULL;
	size_t o = 0;
	memcpy(out, words, cap_end * sizeof *out); o = cap_end;
	if (!has_cap) { out[o++] = (2u << 16) | CAPABILITY; out[o++] = CAP_DENORM_PRESERVE; }
	memcpy(out + o, words + cap_end, (mode_end - cap_end) * sizeof *out); o += mode_end - cap_end;
	for (size_t i = 5; i < n;) {
		uint32_t count = words[i] >> 16;
		if ((words[i] & 0xffffu) == ENTRY_POINT) {
			out[o++] = (4u << 16) | EXECUTION_MODE; out[o++] = words[i + 2];
			out[o++] = DENORM_PRESERVE; out[o++] = 16;
		}
		i += count;
	}
	memcpy(out + o, words + mode_end, (n - mode_end) * sizeof *out); o += n - mode_end;
	*out_n = o;
	return out;
}

static int build_pipeline_spec(const char *spv_path, VkPipelineLayout layout, VkPipeline *out,
			      const VkSpecializationInfo *specialization)
{
	/* Every pipeline also gets constant 1, half_round's spelling (publish.glsl), constant 2,
	 * staged operand copies, constant 3, the staged GEMM's walk order (gemm_staged.comp),
	 * constant 4, the fused kernels' weights by column (ffn_fused.comp, window_block.comp),
	 * constant 5, the E4M3 rounding by a magic constant (publish.glsl), constants 6-8,
	 * window_block's IN_REGS, SLM_MODE and SLM_U32_LEN, constants 9-11, ffn_fused's
	 * IN_REGS, STEM_RELOAD and DIRECT_EPI, constant 12, the staged GEMM's window gather on its
	 * packed loads, and constant 13, float32 outputs stored 16 bytes at a time (gemm_staged.comp,
	 * ffn_fused.comp). All are fixed in xmx_init / xmx_window_block_init / xmx_ffn_init; a
	 * shader that does not declare one ignores its entry. */
	VkSpecializationMapEntry entries[16];
	unsigned char data[64];
	uint32_t count = 0, size = 0;
	if (specialization) {
		if (specialization->mapEntryCount > sizeof entries / sizeof *entries - 13
		    || specialization->dataSize > sizeof data - 13 * sizeof(uint32_t))
			FAIL("specialization too large", 0);
		count = specialization->mapEntryCount;
		size = (uint32_t)specialization->dataSize;
		memcpy(entries, specialization->pMapEntries, count * sizeof *entries);
		memcpy(data, specialization->pData, size);
	}
	VkBool32 cast = g.half_by_cast ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 1, .offset = size, .size = sizeof cast };
	memcpy(data + size, &cast, sizeof cast);
	size += sizeof cast;
	VkBool32 packed = g.staged_packed ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 2, .offset = size, .size = sizeof packed };
	memcpy(data + size, &packed, sizeof packed);
	size += sizeof packed;
	VkBool32 walk = g.staged_walk_y ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 3, .offset = size, .size = sizeof walk };
	memcpy(data + size, &walk, sizeof walk);
	size += sizeof walk;
	VkBool32 fused_column = g.fused_by_column ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 4, .offset = size,
						       .size = sizeof fused_column };
	memcpy(data + size, &fused_column, sizeof fused_column);
	size += sizeof fused_column;
	VkBool32 magic = g.e4m3_magic ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 5, .offset = size, .size = sizeof magic };
	memcpy(data + size, &magic, sizeof magic);
	size += sizeof magic;
	VkBool32 win_in_regs = (g.window_in_regs > 0) ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 6, .offset = size,
						       .size = sizeof win_in_regs };
	memcpy(data + size, &win_in_regs, sizeof win_in_regs);
	size += sizeof win_in_regs;
	uint32_t win_slm_mode = (win_in_regs == VK_TRUE) ? (uint32_t)g.window_slm_mode : 0u;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 7, .offset = size,
						       .size = sizeof win_slm_mode };
	memcpy(data + size, &win_slm_mode, sizeof win_slm_mode);
	size += sizeof win_slm_mode;
	uint32_t win_slm_u32 = win_slm_mode == 2u ? 2048u : (win_slm_mode == 1u ? 3072u : 4096u);
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 8, .offset = size,
						       .size = sizeof win_slm_u32 };
	memcpy(data + size, &win_slm_u32, sizeof win_slm_u32);
	size += sizeof win_slm_u32;
	VkBool32 ffn_in_regs = (g.ffn_in_regs > 0) ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 9, .offset = size,
						       .size = sizeof ffn_in_regs };
	memcpy(data + size, &ffn_in_regs, sizeof ffn_in_regs);
	size += sizeof ffn_in_regs;
	VkBool32 ffn_stem_reload = g.ffn_stem_reload ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 10, .offset = size,
						       .size = sizeof ffn_stem_reload };
	memcpy(data + size, &ffn_stem_reload, sizeof ffn_stem_reload);
	size += sizeof ffn_stem_reload;
	VkBool32 ffn_direct_epi = g.ffn_direct_epi ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 11, .offset = size,
						       .size = sizeof ffn_direct_epi };
	memcpy(data + size, &ffn_direct_epi, sizeof ffn_direct_epi);
	size += sizeof ffn_direct_epi;
	VkBool32 window_packed = g.staged_window_packed ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 12, .offset = size,
						       .size = sizeof window_packed };
	memcpy(data + size, &window_packed, sizeof window_packed);
	size += sizeof window_packed;
	VkBool32 vec4_stores = g.vec4_stores ? VK_TRUE : VK_FALSE;
	entries[count++] = (VkSpecializationMapEntry){ .constantID = 13, .offset = size,
						       .size = sizeof vec4_stores };
	memcpy(data + size, &vec4_stores, sizeof vec4_stores);
	size += sizeof vec4_stores;
	VkSpecializationInfo constants = { .mapEntryCount = count, .pMapEntries = entries,
					   .dataSize = size, .pData = data };

	FILE *f = fopen(spv_path, "rb");
	if (!f) FAIL("cannot open spv", 0);
	fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
	void *code = malloc(len);
	if (fread(code, 1, len, f) != (size_t)len) { fclose(f); free(code); FAIL("short spv read", 0); }
	fclose(f);
	/* Float16 subnormals are kept where the driver can be told to (xmx_init): Mesa flushes them
	 * in the cooperative-matrix GEMMs unless a mode is declared, Intel's Windows driver keeps
	 * them, and with the mode declared the two compute the same graph bit for bit
	 * (notes/phase71). The built shaders are not touched; the copy given to the driver is. */
	size_t patched_n = 0;
	uint32_t *patched = g.preserve16 ? declare_preserve16(code, (size_t)len / 4, &patched_n) : NULL;
	VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
					 .codeSize = patched ? patched_n * 4 : (size_t)len,
					 .pCode = patched ? patched : code };
	VkShaderModule sm;
	VkResult r = vkCreateShaderModule(g.dev, &smi, NULL, &sm);
	free(patched);
	free(code);
	if (r) FAIL("shader module", r);
	/* Every kernel here is written for 32-lane subgroups — a row pass's workgroup is one
	 * subgroup, window attention's eight subgroups are a window's eight rows — and SPIR-V
	 * 1.6 lets the driver pick the width: ANV takes SIMD16 where SIMD32 would spill, and
	 * the row passes, which order their shared memory with subgroup barriers, then raced.
	 * Adding the ViT's softmax to attention.comp tipped its unspecialised build over, and
	 * a handful of cosine publishes came out unpublished. So the width is pinned.
	 * A driver that cannot pin it (g.pin32 unset, `xmx_init`) builds as before. */
	VkPipelineShaderStageRequiredSubgroupSizeCreateInfo width = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
		.requiredSubgroupSize = 32 };
	VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			   .pNext = (g.pin32 & 1) ? &width : NULL,
			   .flags = (g.pin32 & 2) ? VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT : 0,
			   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main",
			   .pSpecializationInfo = &constants }, .layout = layout };
	if (g.stats) cpi.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
	if (g.stats && g.ir_dir) cpi.flags |= VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
	r = vkCreateComputePipelines(g.dev, VK_NULL_HANDLE, 1, &cpi, NULL, out);
	vkDestroyShaderModule(g.dev, sm, NULL);
	if (r) FAIL("pipeline", r);
	if (g.stats) {
		/* constant 0, where given, is the specialisation flags (resident_pipeline) */
		long flags = -1;
		for (uint32_t i = 0; specialization && i < specialization->mapEntryCount; i++)
			if (specialization->pMapEntries[i].constantID == 0
			    && specialization->pMapEntries[i].size == sizeof(uint32_t))
				flags = *(const uint32_t *)((const char *)specialization->pData
							    + specialization->pMapEntries[i].offset);
		const char *base = spv_path;
		for (const char *p = spv_path; *p; p++)
			if (*p == '/' || *p == '\\') base = p + 1;
		VkPipelineInfoKHR info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = *out };
		VkPipelineExecutablePropertiesKHR props[4];
		uint32_t executables = 4;
		for (uint32_t i = 0; i < executables; i++)
			props[i] = (VkPipelineExecutablePropertiesKHR){
				.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR };
		if (g.stats_props(g.dev, &info, &executables, props) < 0) executables = 0;
		for (uint32_t e = 0; e < executables; e++) {
			VkPipelineExecutableInfoKHR which = {
				.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR,
				.pipeline = *out, .executableIndex = e };
			VkPipelineExecutableStatisticKHR values[64];
			uint32_t n = 64;
			for (uint32_t i = 0; i < n; i++)
				values[i] = (VkPipelineExecutableStatisticKHR){
					.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR };
			if (g.stats_values(g.dev, &which, &n, values) < 0) n = 0;
			fprintf(g.stats, "%s\tflags=%ld\t%s\tsubgroup=%u", base, flags, props[e].name,
				props[e].subgroupSize);
			for (uint32_t i = 0; i < n; i++) {
				fprintf(g.stats, "\t%s=", values[i].name);
				switch (values[i].format) {
				case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR:
					fprintf(g.stats, "%u", values[i].value.b32); break;
				case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR:
					fprintf(g.stats, "%lld", (long long)values[i].value.i64); break;
				case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR:
					fprintf(g.stats, "%llu", (unsigned long long)values[i].value.u64); break;
				default:
					fprintf(g.stats, "%g", values[i].value.f64); break;
				}
			}
			fputc('\n', g.stats);
			/* XMX_PIPELINE_IR=DIR: whatever the driver shows of the compiled code, a file
			 * per representation, named after the shader and its flags */
			uint32_t reps = 0;
			if (!g.ir_dir || g.stats_ir(g.dev, &which, &reps, NULL) < 0) reps = 0;
			VkPipelineExecutableInternalRepresentationKHR *rep = calloc(reps ? reps : 1, sizeof *rep);
			for (uint32_t i = 0; rep && i < reps; i++)
				rep[i].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR;
			if (rep && reps && g.stats_ir(g.dev, &which, &reps, rep) >= 0) {
				for (uint32_t i = 0; i < reps; i++)
					rep[i].pData = malloc(rep[i].dataSize ? rep[i].dataSize : 1);
				g.stats_ir(g.dev, &which, &reps, rep);
				for (uint32_t i = 0; i < reps; i++) {
					char file[1024], tag[VK_MAX_DESCRIPTION_SIZE];
					snprintf(tag, sizeof tag, "%s", rep[i].name);
					for (char *c = tag; *c; c++)
						if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z')
						      || (*c >= '0' && *c <= '9'))) *c = '_';
					snprintf(file, sizeof file, "%s/%s-%ld-%u-%s.%s", g.ir_dir, base, flags, e,
						 tag, rep[i].isText ? "txt" : "bin");
					FILE *o = rep[i].pData ? fopen(file, "wb") : NULL;
					if (o) {
						size_t bytes = rep[i].dataSize;
						if (rep[i].isText && bytes && !((char *)rep[i].pData)[bytes - 1]) bytes--;
						fwrite(rep[i].pData, 1, bytes, o);
						fclose(o);
					}
					fprintf(g.stats, "\t\trepresentation %s (%s): %zu bytes\n", rep[i].name,
						rep[i].description, rep[i].dataSize);
					free(rep[i].pData);
				}
			}
			free(rep);
		}
		fflush(g.stats);
	}
	return 0;
}

static int build_pipeline(const char *path, VkPipelineLayout layout, VkPipeline *out)
{
	return build_pipeline_spec(path, layout, out, NULL);
}

/* Freeze operation flags before compilation: dead transpose/publish/width branches
 * otherwise contribute to register pressure even on dispatches that do not use them.
 * Keep the unspecialized path for same-buffer A/B measurements and shader overrides. */
/* The block size of the tiled pipeline, from the environment.
 *
 * These are not free parameters. They have to match the `-DRM`/`-DRN` that
 * `work/gemm_tiled.spv` was built with — 2 and 2, so 16x32 — because the dispatch
 * divides the extent by them while each workgroup writes the block the *shader* has.
 * Too small and the tiles overlap and run off the bottom edge, which
 * `cooperativeMatrixRobustBufferAccess = false` will not catch; zero divides by zero
 * outright, and `unsigned` turns a negative into something no extent is a multiple of,
 * so the knob silently does nothing. Anything but a positive number is refused. */
static unsigned block_size(const char *name, unsigned fallback)
{
	const char *value = getenv(name);
	if (!value) return fallback;
	int n = atoi(value);
	if (n > 0) return (unsigned)n;
	fprintf(stderr, "libxmx: %s=%s is not a positive block size; using %u\n",
		name, value, fallback);
	return fallback;
}

static int resident_pipeline(unsigned family, unsigned flags, VkPipeline fallback,
			     VkPipeline *out)
{
	/* families 5-7 — the fused feed-forward and the 32-row staged builds — are GEMMs and
	 * specialise with them; 8, the 256-lane row build, with the row passes */
	unsigned mask = family == 8 ? 4u
		      : (family < 3 || family >= 5) ? 1u : (family == 3 ? 2u : 4u);
	*out = fallback;
	if (!(g.specialize & mask)) return 0;
	for (unsigned i = 0; i < specialized_count; i++) {
		if (specialized[i].family == family && specialized[i].flags == flags) {
			*out = specialized[i].pipeline;
			return 0;
		}
	}
	if (specialized_count == MAX_SPECIALIZED) return 0;
	VkSpecializationMapEntry entry = { .constantID = 0, .offset = 0, .size = sizeof flags };
	VkSpecializationInfo info = { .mapEntryCount = 1, .pMapEntries = &entry,
				      .dataSize = sizeof flags, .pData = &flags };
	if (build_pipeline_spec(g.rpaths[family], g.rpl, out, &info)) return -1;
	specialized[specialized_count].family = family;
	specialized[specialized_count].flags = flags;
	specialized[specialized_count++].pipeline = *out;
	return 0;
}

int xmx_staged_partial(unsigned on)
{
	if (g.recording) FAIL("cannot change the staged routing during recording", 0);
	g.staged_partial = on != 0;
	return 0;
}

unsigned xmx_staged32_calls(void) { return g.staged32_calls; }

int xmx_staged32(unsigned on)
{
	if (g.recording) FAIL("cannot change the staged routing during recording", 0);
	g.staged32 = on != 0;
	return 0;
}

/* The row passes' 256-lane build, for the whole-row softmax. */
int xmx_rows_init(const char *path)
{
	if (!g.rready) FAIL("resident runtime not initialised", 0);
	if (g.rrows) return 0;
	free(g.rpaths[8]);
	if (!(g.rpaths[8] = strdup(path))) FAIL("pipeline path allocation", 0);
	return build_pipeline(path, g.rpl, &g.rrows);
}

/* The 32-row staged builds, `shallow` with the default 32-deep K step and `deep` with 64. */
int xmx_staged32_init(const char *shallow, const char *deep)
{
	if (!g.rready) FAIL("resident runtime not initialised", 0);
	if (g.rstaged32[0]) return 0;
	const char *paths[2] = { shallow, deep };
	for (unsigned i = 0; i < 2; i++) {
		free(g.rpaths[6 + i]);
		if (!(g.rpaths[6 + i] = strdup(paths[i]))) FAIL("pipeline path allocation", 0);
		if (build_pipeline(paths[i], g.rpl, &g.rstaged32[i])) {
			g.rstaged32[0] = VK_NULL_HANDLE;
			return -1;
		}
	}
	return 0;
}

/* 128x64 path, compiled lazily on first wide dispatch. */
int xmx_staged_wide_init(const char *path)
{
	if (!g.rready) FAIL("resident runtime not initialised", 0);
	free(g.rpaths[14]);
	if (!(g.rpaths[14] = strdup(path))) FAIL("pipeline path allocation", 0);
	return 0;
}

int xmx_specialize(unsigned mask)
{
	if (g.recording) FAIL("cannot switch specialization during recording", 0);
	if (mask > 7) FAIL("specialization mask must be in 0..7", 0);
	g.specialize = mask;
	return 0;
}

unsigned xmx_specialized_count(void) { return specialized_count; }
unsigned xmx_specialization(void) { return g.specialize; }

/* `host_read` as in `xmx_buf_create_kind`: C is the result the host reads back, A and B are
 * operands it only writes. The plain GEMM path is the benchmark's path, so getting this
 * wrong would mis-measure the very card the rule above exists for. */
static int ensure(struct buf *b, VkDeviceSize size, int host_read)
{
	if (b->cap >= size)
		return 0;
	if (b->b) { vkUnmapMemory(g.dev, b->m); vkDestroyBuffer(g.dev, b->b, NULL); vkFreeMemory(g.dev, b->m, NULL); }
	VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
				  .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
	VkResult r = vkCreateBuffer(g.dev, &bi, NULL, &b->b);
	if (r) FAIL("vkCreateBuffer", r);
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(g.dev, b->b, &mr);
	uint32_t mt = memtype(mr.memoryTypeBits,
			      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
			      | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, host_read);
	if (mt == UINT32_MAX) FAIL("no host-visible memory type", 0);
	VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
				    .allocationSize = mr.size, .memoryTypeIndex = mt };
	r = vkAllocateMemory(g.dev, &ai, NULL, &b->m);
	if (r) FAIL("vkAllocateMemory", r);
	vkBindBufferMemory(g.dev, b->b, b->m, 0);
	r = vkMapMemory(g.dev, b->m, 0, size, 0, &b->p);
	if (r) FAIL("vkMapMemory", r);
	b->cap = size;
	return 0;
}

/* Whether the pipelines declare DenormPreserve 16 (xmx_init). */
int xmx_preserve16(void) { return g.preserve16; }

/* Which half_round the pipelines compile, constant 1 (xmx_init): 1 is `float(float16_t(x))`,
 * 0 the packHalf2x16 round trip. The daemon's start-up probe checks the one in use. */
int xmx_half_by_cast(void) { return g.half_by_cast; }

/* Whether the staged GEMM reads its blocks from a Y-major walk, constant 3 (xmx_init). */
int xmx_staged_walk_y(void) { return g.staged_walk_y; }

/* Whether a GEMM's B may be E4M3 bytes, decoded in the staged loader (gemm_staged.comp,
 * 0x4000000), and so whether the graph keeps the bottleneck's weights that way (xmx_init). */
int xmx_e4m3_weights(void) { return g.e4m3_weights; }

/* Whether the graph keeps its wide weights by column, N x K, for the staged loader to read
 * a column's K as consecutive bytes (gemm_staged.comp, 0x8000000; xmx_init). Any device
 * reads such a B (xmx_buf_mark_by_column); this says where it is the faster way. */
int xmx_weights_by_column(void) { return g.weights_by_column; }

/* Whether plain GEMMs go to the tiled kernel rather than the staged one: `XMX_PREFER_TILED=1`,
 * the experimental switch for Arc A-series cards (xmx_init). */
int xmx_prefer_tiled(void) { return g.prefer_tiled; }

/* Active compute backend: 0 = Vulkan, 1 = OpenCL Xe2 exact/e4m3, 2 = OpenCL Xe2 fast/no-e4m3. */
int xmx_opencl_mode(void) { return g.cl_active ? (nr_cl_fast() ? 2 : 1) : 0; }
int xmx_opencl_image(void) { return (g.cl_active && nr_cl_img_active()) ? 1 : 0; }

/* This library's own messages, its stderr, appended to a file: in a game's process nobody reads them,
 * and why OpenCL gave way to Vulkan is said there alone. Windows only, where the DLL has a C runtime
 * and so a stderr of its own; elsewhere it would be the whole process's. */
int xmx_log_to(const char *path)
{
#ifdef _WIN32
	wchar_t wide[1024];
	if (!path || !MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 1024)) FAIL("log path", 0);
	if (!_wfreopen(wide, L"ab", stderr)) FAIL("log file", 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	return 0;
#else
	(void)path;
	FAIL("the library shares its process's stderr here", 0);
#endif
}

/* Whether the device runs the network's float16 8x16x16 without offering it: every Arc A-series
 * card (Xe-HPG), which offers 8x8x16 only (xmx_init). */
int xmx_shape_unoffered(void) { return g.shape_unoffered; }

/* The same routing switched for a test, between recordings: the bytes must not move. */
int xmx_prefer_tiled_set(unsigned on)
{
	if (g.recording) FAIL("cannot change the staged routing during recording", 0);
	g.prefer_tiled = on != 0;
	return 0;
}

/* GEMMs recorded on the staged kernel, the 64-row build and the 32-row ones together. */
unsigned xmx_staged_calls(void) { return g.staged_calls; }

/* Whether the fused kernels keep their weights by column in shared memory and load every B
 * fragment there column-major, constant 4 (ffn_fused.comp, window_block.comp; xmx_init). */
int xmx_fused_by_column(void) { return g.fused_by_column; }
int xmx_e4m3_magic(void) { return g.e4m3_magic; }
int xmx_staged_window_packed(void) { return g.staged_window_packed; }
int xmx_vec4_stores(void) { return g.vec4_stores; }
int xmx_staged_wide(void) { return (int)g.staged_wide; }
int xmx_has_int16(void) { return g.has_int16; }
int xmx_window_layout_ok(void) { return g.window_layout_ok; }
int xmx_window_in_regs(void) { return g.window_in_regs; }
int xmx_window_bits16(void) { return g.window_bits16; }
int xmx_window_slm_mode(void) { return g.window_slm_mode; }
int xmx_ffn_in_regs(void) { return g.ffn_in_regs; }
int xmx_ffn_stem_reload(void) { return g.ffn_stem_reload; }
int xmx_ffn_direct_epi(void) { return g.ffn_direct_epi; }
/* Whether the GPU image path takes its shaders' `_f64` builds, their division through double
 * (image_compose.comp; xmx_init). */
int xmx_image_divide_f64(void) { return g.divide_f64; }

/* The device's VkDriverId (xmx_init): what a test asks before holding a path to the bytes it
 * was proved on with one driver's compiler. */
int xmx_driver(void) { return g.driver; }

/* Whether the driver was asked for its low-latency clock strategy (xmx_init). Asked, not
 * granted: a kernel without the hint, or a driver without the option, runs as before. */
int xmx_low_latency(void) { return g.low_latency; }

/* Whether the device is a card with memory of its own rather than the host's (memtype). */
int xmx_discrete(void) { return g.discrete; }

/* Which Vulkan device runs the network. The loader's first is not necessarily one that can:
 * a desktop can have an older Intel iGPU beside its Arc card, a card of another vendor, or a
 * software or virtual device, and since frames reach the daemon through host memory the
 * network can run on any card in the machine, not only the game's. The kernels need the
 * cooperative-matrix shape they are written for, float16 8x16 by 16x16 into float32 at
 * subgroup scope (Xe2's), and the workgroup-memory layouts gemm_staged declares. */
static const char LACKS_SHAPE[] = "the float16 8x16x16 cooperative-matrix shape";

static const char *device_lacks(VkInstance inst, VkPhysicalDevice pd)
{
	uint32_t n = 0;
	if (vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) < 0)
		return "a list of its extensions";
	VkExtensionProperties *have = calloc(n ? n : 1, sizeof *have);
	int coop = 0, layout = 0;
	if (have && vkEnumerateDeviceExtensionProperties(pd, NULL, &n, have) >= 0)
		for (uint32_t i = 0; i < n; i++) {
			coop |= !strcmp(have[i].extensionName, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
			layout |= !strcmp(have[i].extensionName,
					  VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
		}
	free(have);
	if (!coop) return VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
	if (!layout) return VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME;
	PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR shapes_of =
		(PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)
		vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
	n = 0;
	if (!shapes_of || shapes_of(pd, &n, NULL) < 0 || !n)
		return "any cooperative-matrix shape";
	VkCooperativeMatrixPropertiesKHR *shapes = calloc(n, sizeof *shapes);
	int found = 0;
	if (shapes) {
		for (uint32_t i = 0; i < n; i++)
			shapes[i].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
		if (shapes_of(pd, &n, shapes) >= 0)
			for (uint32_t i = 0; i < n; i++)
				found |= shapes[i].MSize == 8 && shapes[i].NSize == 16
					 && shapes[i].KSize == 16
					 && shapes[i].AType == VK_COMPONENT_TYPE_FLOAT16_KHR
					 && shapes[i].BType == VK_COMPONENT_TYPE_FLOAT16_KHR
					 && shapes[i].CType == VK_COMPONENT_TYPE_FLOAT32_KHR
					 && shapes[i].ResultType == VK_COMPONENT_TYPE_FLOAT32_KHR
					 && shapes[i].scope == VK_SCOPE_SUBGROUP_KHR;
	}
	free(shapes);
	return found ? NULL : LACKS_SHAPE;
}

static const char *device_kind(int type)
{
	switch (type) {
	case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
	case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
	case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
	case VK_PHYSICAL_DEVICE_TYPE_CPU: return "CPU";
	default: return "other";
	}
}

/* The choice itself, kept apart from Vulkan so a test can put any machine in front of it.
 * Device i is of VkPhysicalDeviceType `types[i]`, named `names[i]`, and `able[i]` when it
 * has what the network needs. Among those a discrete card comes first, then an integrated
 * one, then the rest, each in the loader's order. When none is able, the loader's first
 * device that is not a CPU is tried, as before this choice existed. `want` (XMX_DEVICE)
 * names one instead: its index in the loader's list, or a case-insensitive part of its
 * name ("B580"; digits are an index up to 99, a part of the name like "770" from three
 * on); one that names nothing leaves the choice as without it. `how` says which of these
 * happened (XMX_PICK_*). */
enum { XMX_PICK_ABLE, XMX_PICK_NONE_ABLE, XMX_PICK_ASKED, XMX_PICK_UNMATCHED };

static int contains_folded(const char *text, const char *part)
{
	for (; *text; text++) {
		size_t i = 0;
		while (part[i] && tolower((unsigned char)text[i]) == tolower((unsigned char)part[i]))
			i++;
		if (!part[i]) return 1;
	}
	return 0;
}

int xmx_pick_device(unsigned n, const int *types, const int *able, const char *const *names,
		    const char *want, int *how)
{
	int unmatched = 0;
	if (want && *want) {
		const char *p = want;
		while (*p >= '0' && *p <= '9') p++;
		if (!*p && p - want < 3) {          /* an index; three digits on are a model number */
			unsigned long index = strtoul(want, NULL, 10);
			if (index < n) { *how = XMX_PICK_ASKED; return (int)index; }
		} else {
			for (unsigned i = 0; i < n; i++)
				if (contains_folded(names[i], want)) { *how = XMX_PICK_ASKED; return (int)i; }
		}
		unmatched = 1;
	}
	int best = -1, best_rank = -1;
	for (unsigned i = 0; i < n; i++) {
		if (!able[i]) continue;
		int rank = types[i] == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3
			 : types[i] == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
			 : types[i] == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
		if (rank > best_rank) { best = (int)i; best_rank = rank; }
	}
	if (best >= 0) { *how = unmatched ? XMX_PICK_UNMATCHED : XMX_PICK_ABLE; return best; }
	*how = unmatched ? XMX_PICK_UNMATCHED : XMX_PICK_NONE_ABLE;
	for (unsigned i = 0; i < n; i++)
		if (types[i] != VK_PHYSICAL_DEVICE_TYPE_CPU) return (int)i;
	return 0;
}

int xmx_init(const char *spv_path)
{
	if (g.ready) return 0;
	/* The GPU's clock. On Linux's xe driver the GuC's governor reads the gaps between a
	 * daemon's frames (the decode, the composition, the transport) as a GPU with time to
	 * spare, and settles at 700-1200 MHz of 1950 while every frame waits on the network:
	 * preset B at 1280x720 and render scale 0.4 took 42-53 ms a frame, and 21-22 at the full
	 * clock (notes/phase72). Mesa's Intel driver asks the kernel for the low-latency strategy
	 * on its queues (DRM_XE_EXEC_QUEUE_LOW_LATENCY_HINT) when its driconf option
	 * `force_guc_low_latency` is set, and reads that from the environment when an instance
	 * is made: so it is set here, before ours, in this process alone. A value already in the
	 * environment is kept, and XMX_LOW_LATENCY=0 leaves the driver's default. */
#ifndef _WIN32
	const char *latency = getenv("XMX_LOW_LATENCY");
	if (!latency || strcmp(latency, "0"))
		setenv("force_guc_low_latency", "true", 0);
	const char *strategy = getenv("force_guc_low_latency");
	g.low_latency = strategy && !strcmp(strategy, "true");
#endif
	VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
				  .pApplicationName = "libxmx", .apiVersion = VK_API_VERSION_1_3 };
	VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
	VkResult r = vkCreateInstance(&ici, NULL, &g.inst);
	if (r) FAIL("vkCreateInstance", r);

	uint32_t n = 0;
	vkEnumeratePhysicalDevices(g.inst, &n, NULL);
	if (!n) FAIL("no physical device", 0);
	VkPhysicalDevice *pds = calloc(n, sizeof *pds);
	VkPhysicalDeviceProperties *all = calloc(n, sizeof *all);
	const char **lacks = calloc(n, sizeof *lacks);
	const char **names = calloc(n, sizeof *names);
	int *types = calloc(n, sizeof *types), *able = calloc(n, sizeof *able);
	if (!pds || !all || !lacks || !names || !types || !able) {
		free(pds); free(all); free(lacks); free(names); free(types); free(able);
		FAIL("out of memory listing the devices", 0);
	}
	vkEnumeratePhysicalDevices(g.inst, &n, pds);
	for (uint32_t i = 0; i < n; i++) {
		vkGetPhysicalDeviceProperties(pds[i], &all[i]);
		lacks[i] = device_lacks(g.inst, pds[i]);
		names[i] = all[i].deviceName;
		types[i] = all[i].deviceType;
		able[i] = !lacks[i];
	}
	const char *want = getenv("XMX_DEVICE");
	int how, chosen = xmx_pick_device(n, types, able, names, want, &how);
	/* Said whenever there was a choice to make, or the one made is not a good one: which
	 * GPU the network runs on is the first question about a slow or failed daemon. */
	if (n > 1 || how != XMX_PICK_ABLE)
		for (uint32_t i = 0; i < n; i++)
			fprintf(stderr, "libxmx: device %u: %s, %s, %s%s\n", i, names[i],
				device_kind(types[i]), lacks[i] ? "lacks " : "can run the network",
				lacks[i] ? lacks[i] : "");
	if (how == XMX_PICK_UNMATCHED)
		fprintf(stderr, "libxmx: XMX_DEVICE=%s matches no device here; choosing as without it\n",
			want);
	if (lacks[chosen])
		fprintf(stderr, "libxmx: trying device %d, %s, although it lacks %s\n",
			chosen, names[chosen], lacks[chosen]);
	else if (n > 1)
		fprintf(stderr, "libxmx: the network runs on device %d, %s%s\n", chosen,
			names[chosen], how == XMX_PICK_ASKED ? ", as XMX_DEVICE asks" : "");
	/* Every Arc A-series card (Xe-HPG) offers float16 8x8x16 only, and computes the network's
	 * 8x16x16 at 32 lanes exactly all the same: eleven of them in the GPU reports
	 * (notes/players-20261103.md). Such a device is tried although it is not "able"; the GPU
	 * report times the tiled kernel there beside the staged one (`prefer_tiled`, below). */
	g.shape_unoffered = lacks[chosen] == LACKS_SHAPE;
	g.pd = pds[chosen];
	VkPhysicalDeviceProperties props = all[chosen];
	free(pds); free(all); free(lacks); free(names); free(types); free(able);
	snprintf(g.name, sizeof g.name, "%s", props.deviceName);
	g.discrete = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;

	/* The queue family: the first with compute, which on Intel is the one the game draws on
	 * too. XMX_QUEUE_FAMILY=compute takes the first without graphics instead (Intel's compute
	 * engine), or a number names one. And its global priority (VK_KHR_global_priority, else
	 * the EXT), XMX_QUEUE_PRIORITY=low, medium, high or realtime: what a GPU shared with a game
	 * does first. Unset, or not offered for the family, the driver's default. */
	uint32_t nq = 0;
	vkGetPhysicalDeviceQueueFamilyProperties2(g.pd, &nq, NULL);
	VkQueueFamilyProperties2 *qf = calloc(nq ? nq : 1, sizeof *qf);
	VkQueueFamilyGlobalPriorityPropertiesKHR *levels = calloc(nq ? nq : 1, sizeof *levels);
	if (!qf || !levels) { free(qf); free(levels); FAIL("out of memory listing the queues", 0); }
	const char *priority_extension = NULL;
	int listed = 0;       /* the levels a family offers can be asked (KHR, or the EXT's query) */
	{
		uint32_t count = 0;
		vkEnumerateDeviceExtensionProperties(g.pd, NULL, &count, NULL);
		VkExtensionProperties *have = calloc(count ? count : 1, sizeof *have);
		if (have && vkEnumerateDeviceExtensionProperties(g.pd, NULL, &count, have) >= 0)
			for (uint32_t i = 0; i < count; i++) {
				if (!strcmp(have[i].extensionName, VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME))
					priority_extension = VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME;
				else if (!strcmp(have[i].extensionName, VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME)
					 && !priority_extension)
					priority_extension = VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME;
				listed |= !strcmp(have[i].extensionName, VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME)
					  || !strcmp(have[i].extensionName,
						     VK_EXT_GLOBAL_PRIORITY_QUERY_EXTENSION_NAME);
			}
		free(have);
	}
	for (uint32_t i = 0; i < nq; i++) {
		qf[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
		levels[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_GLOBAL_PRIORITY_PROPERTIES_KHR;
		qf[i].pNext = listed ? &levels[i] : NULL;
	}
	vkGetPhysicalDeviceQueueFamilyProperties2(g.pd, &nq, qf);
	g.qi = UINT32_MAX;
	const char *family = getenv("XMX_QUEUE_FAMILY");
	if (family && *family) {
		char *end = NULL;
		unsigned long index = strtoul(family, &end, 10);
		for (uint32_t i = 0; i < nq && g.qi == UINT32_MAX; i++) {
			VkQueueFlags flags = qf[i].queueFamilyProperties.queueFlags;
			if (!(flags & VK_QUEUE_COMPUTE_BIT)) continue;
			if (!strcmp(family, "compute") ? !(flags & VK_QUEUE_GRAPHICS_BIT)
			    : !strcmp(family, "graphics") ? (flags & VK_QUEUE_GRAPHICS_BIT) != 0
			    : end && end != family && !*end && index == i)
				g.qi = i;
		}
		if (g.qi == UINT32_MAX)
			fprintf(stderr, "libxmx: XMX_QUEUE_FAMILY=%s names no compute queue family here; "
				"taking the first\n", family);
	}
	for (uint32_t i = 0; i < nq && g.qi == UINT32_MAX; i++)
		if (qf[i].queueFamilyProperties.queueFlags & VK_QUEUE_COMPUTE_BIT) g.qi = i;
	if (g.qi == UINT32_MAX) { free(qf); free(levels); FAIL("no compute queue", 0); }
	static const struct { const char *name; VkQueueGlobalPriorityKHR level; } priorities[] = {
		{ "low", VK_QUEUE_GLOBAL_PRIORITY_LOW_KHR }, { "medium", VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR },
		{ "high", VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR },
		{ "realtime", VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR } };
	VkDeviceQueueGlobalPriorityCreateInfoKHR priority = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR };
	const char *priority_name = getenv("XMX_QUEUE_PRIORITY");
	if (priority_name && *priority_name) {
		for (size_t i = 0; i < sizeof priorities / sizeof *priorities; i++)
			if (!strcmp(priority_name, priorities[i].name)) priority.globalPriority = priorities[i].level;
		int offered = 0;
		for (uint32_t i = 0; i < levels[g.qi].priorityCount; i++)
			offered |= levels[g.qi].priorities[i] == priority.globalPriority;
		/* Without a list (the EXT alone) it is asked anyway, and a refusal handled below. */
		if (!listed && priority_extension) offered = 1;
		if (!priority.globalPriority || !priority_extension || !offered) {
			fprintf(stderr, "libxmx: XMX_QUEUE_PRIORITY=%s %s; the driver's default\n", priority_name,
				!priority.globalPriority ? "is none of low, medium, high, realtime"
				: !priority_extension ? "needs VK_KHR_global_priority, which this device has not"
				: "is not offered for this queue family");
			priority.globalPriority = 0;
		}
	}
	free(qf); free(levels);

	VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR, .cooperativeMatrix = VK_TRUE };
	/* The subgroup width pinned at 32 on every pipeline (build_pipeline_spec), where the
	 * driver can: Vulkan 1.3's subgroup size control with 32 in range for compute, and full
	 * subgroups apart. Not every driver a desktop Arc runs has both, and asking for a
	 * feature the device lacks fails the device outright. */
	VkPhysicalDeviceVulkan13Features have13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
	VkPhysicalDeviceVulkan13Properties sizes = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES };
	g.pin32 = 0;
	if (props.apiVersion >= VK_API_VERSION_1_3) {
		VkPhysicalDeviceFeatures2 query = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &have13 };
		vkGetPhysicalDeviceFeatures2(g.pd, &query);
		VkPhysicalDeviceProperties2 props2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sizes };
		vkGetPhysicalDeviceProperties2(g.pd, &props2);
		if (have13.subgroupSizeControl && sizes.minSubgroupSize <= 32 && sizes.maxSubgroupSize >= 32
		    && (sizes.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT))
			g.pin32 = 1 | (have13.computeFullSubgroups ? 2 : 0);
	}
	if (!(g.pin32 & 1))
		fprintf(stderr, "libxmx: %s cannot fix the subgroup width at 32; the kernels are written "
			"for 32 lanes, and a driver that picks another width can make them race\n", g.name);
	/* half_round's spelling (publish.glsl) is the compiler's to decide, not ours: Mesa folds
	 * `float(float16_t(x))` away and keeps packHalf2x16's round trip, and Intel's Windows
	 * compiler folds the round trip and keeps the cast. Whichever is folded, every vendor
	 * rounding point in the graph silently vanishes. `XMX_HALF_ROUND=pack` or `cast` overrides,
	 * to measure the other one on either driver. */
	g.half_by_cast = 0;
	g.staged_packed = 1;
	g.staged_walk_y = 0;
	if (props.apiVersion >= VK_API_VERSION_1_2) {
		VkPhysicalDeviceDriverProperties driver = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
		VkPhysicalDeviceProperties2 query = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver };
		vkGetPhysicalDeviceProperties2(g.pd, &query);
		g.half_by_cast = driver.driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
		g.staged_walk_y = driver.driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
		g.driver = (int)driver.driverID;
	}
	const char *half = getenv("XMX_HALF_ROUND");
	if (half && *half) {
		if (!strcmp(half, "cast")) g.half_by_cast = 1;
		else if (!strcmp(half, "pack")) g.half_by_cast = 0;
		else fprintf(stderr, "libxmx: XMX_HALF_ROUND=%s is neither pack nor cast; keeping %s\n",
			     half, g.half_by_cast ? "cast" : "pack");
	}
	/* Raw 128-bit global/shared copies in the staged GEMM's loader, on every driver: 6-9 %
	 * of the graph on Intel's Windows driver, about 2 % at 720p and 1080p on Mesa and nothing
	 * at 320x320, the same bits on both. `XMX_STAGED_PACKED=0` keeps the half-vector loader,
	 * to compare them with identical SPIR-V. Fixed before any pipelines are created. */
	const char *packed = getenv("XMX_STAGED_PACKED");
	if (packed) {
		if (!strcmp(packed, "1")) g.staged_packed = 1;
		else if (!strcmp(packed, "0")) g.staged_packed = 0;
		else FAIL("XMX_STAGED_PACKED must be 0 or 1", 0);
	}
	/* Intel's Windows driver starts a dispatch's workgroups with Y fastest, Mesa with X
	 * (gemm_staged.comp, constant 3). Reading the staged GEMM's blocks column first from that
	 * walk took network B's GEMMs at 2560x1472 from 168-173 to 123-124 ms there (Mesa's: 101)
	 * and its frame from 303-312 to 259-260, the same bytes (HANDOFF, 2026-11-04). On Mesa the
	 * column-first read makes the staged GEMMs 5-7 % slower, a network 2-4 % (2026-12-04).
	 * `XMX_STAGED_WALK_Y=0|1` sets it either way, on any driver, to compare. */
	const char *walk = getenv("XMX_STAGED_WALK_Y");
	if (walk) {
		if (!strcmp(walk, "1")) g.staged_walk_y = 1;
		else if (!strcmp(walk, "0")) g.staged_walk_y = 0;
		else FAIL("XMX_STAGED_WALK_Y must be 0 or 1", 0);
	}
	/* Keep float16 subnormals wherever the driver can declare it. NVIDIA's tensor cores keep
	 * them (notes/phase71), Mesa's undeclared default flushes them in the GEMMs, and without one
	 * mode on every driver the same graph gives a different picture on each. `XMX_DENORM16=driver`
	 * leaves the choice to the driver again, to measure what it does. */
	g.preserve16 = 0;
	if (props.apiVersion >= VK_API_VERSION_1_2) {
		VkPhysicalDeviceFloatControlsProperties controls = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES };
		VkPhysicalDeviceProperties2 query = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &controls };
		vkGetPhysicalDeviceProperties2(g.pd, &query);
		/* Only the 16-bit mode is declared, which a driver must allow to differ from the
		 * other widths' (VUID-RuntimeSpirv-denormBehaviorIndependence-06289 and -06290).
		 * ANV and Intel's Windows driver both report ALL. */
		g.preserve16 = controls.shaderDenormPreserveFloat16 == VK_TRUE
			&& controls.denormBehaviorIndependence == VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_ALL;
	}
	const char *denorm = getenv("XMX_DENORM16");
	if (denorm && !strcmp(denorm, "driver")) g.preserve16 = 0;
	else if (denorm && *denorm && strcmp(denorm, "preserve"))
		fprintf(stderr, "libxmx: XMX_DENORM16=%s is neither preserve nor driver; keeping %s\n",
			denorm, g.preserve16 ? "preserve" : "driver");
	if (!g.preserve16 && !(denorm && !strcmp(denorm, "driver")))
		fprintf(stderr, "libxmx: %s cannot keep float16 subnormals by declaration; its own default "
			"decides, and the picture may differ from other drivers'\n", g.name);
	/* Plain GEMMs on the tiled kernel rather than the staged one. On Xe2 the staged kernel is
	 * the faster by far (B at 512x320 on the Arc 140V: 13.0 ms on the device against 18.7 with
	 * every plain GEMM tiled, 2026-11-18). On an Arc A-series card, which runs the network's
	 * 8x16x16 without offering it (`shape_unoffered`), its K loop ran at 0.40-0.60 of the tiled
	 * kernel's rate on the frame's own shapes (an A770, OUCO86/dlss-nr-on-a770
	 * notes/staged-vs-tiled-a770.md, 2026-10-10, before the staged kernel's walk order, E4M3
	 * bytes and weights by column). A row's sums are its own and run in the same K order on
	 * both, so the choice moves no byte the graph writes. Off by default everywhere until
	 * A-series owners' reports say what it gives there: `XMX_PREFER_TILED=1`, which the setup
	 * window's and the panel's experimental switch write into `nr-env.txt`, turns it on, on
	 * any device. What only the staged kernel does stays there either way: the window gather,
	 * the pooled window residual, an E4M3 B; the E4M3 bytes and the weights by column below,
	 * the staged loader's forms, are off with it. */
	g.prefer_tiled = 0;
	const char *prefer_tiled = getenv("XMX_PREFER_TILED");
	if (prefer_tiled) {
		if (!strcmp(prefer_tiled, "1")) g.prefer_tiled = 1;
		else if (!strcmp(prefer_tiled, "0")) g.prefer_tiled = 0;
		else FAIL("XMX_PREFER_TILED must be 0 or 1", 0);
	}
	/* The bottleneck's weights as their E4M3 bytes, half of what its GEMMs stream: they wait
	 * on those bytes on Intel's Windows driver (B at 512x320: 4.8 ms of the network, 4.0 with
	 * half of them, HANDOFF 2026-11-08). The staged loader decodes a byte to its half
	 * exactly, through a half subnormal where the value is an E4M3 one, so it needs float16
	 * subnormals kept, and it is the packed loader's. Mesa keeps them, and its bottleneck does not
	 * wait on weights: there the decode makes the staged GEMMs 3-18 % slower, a network 1-10 %
	 * (HANDOFF 2026-12-04). `XMX_E4M3_WEIGHTS=0|1` sets it either way where those hold, to
	 * compare; the bytes of the graph are the same. */
	g.e4m3_weights = g.driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS && !g.prefer_tiled;
	const char *e4m3_weights = getenv("XMX_E4M3_WEIGHTS");
	if (e4m3_weights) {
		if (!strcmp(e4m3_weights, "1")) g.e4m3_weights = 1;
		else if (!strcmp(e4m3_weights, "0")) g.e4m3_weights = 0;
		else FAIL("XMX_E4M3_WEIGHTS must be 0 or 1", 0);
	}
	if (g.e4m3_weights && !(g.preserve16 && g.staged_packed)) {
		if (e4m3_weights && !strcmp(e4m3_weights, "1"))
			FAIL("XMX_E4M3_WEIGHTS=1 needs float16 subnormals kept and the packed staged loader", 0);
		g.e4m3_weights = 0;
	}
	/* The weights by column, N x K where they were K x N. A staged GEMM reads the 32 columns
	 * of its block out of every K row: by row that is a cache line of its own a row, and at
	 * N = 4096 a page of its own, and on Intel's Windows driver the GEMMs wait on it (the
	 * same wait the E4M3 bytes halve). By column a block's weights are 32 streams of
	 * consecutive bytes. B at 512x320 by a timing proxy: the bottleneck's four GEMMs
	 * 0.53 -> 0.32 ms a block, the device's total 16.1-16.6 -> 13.7 ms with every staged
	 * weight GEMM read so (HANDOFF 2026-11-11). The values and the order of every sum are
	 * the same, so the bytes of the graph are. Mesa keeps its weights by row: a by-column
	 * tile spilt there and its bottleneck does not wait on weights (notes/improve-b.md); by
	 * column its staged GEMMs took 6-15 % longer again with the 12-03 kernels (2026-12-04).
	 * `XMX_WEIGHTS_BY_COLUMN=0|1` sets it either way, on any driver, to compare. */
	g.weights_by_column = g.driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS && !g.prefer_tiled;
	const char *by_column = getenv("XMX_WEIGHTS_BY_COLUMN");
	if (by_column) {
		if (!strcmp(by_column, "1")) g.weights_by_column = 1;
		else if (!strcmp(by_column, "0")) g.weights_by_column = 0;
		else FAIL("XMX_WEIGHTS_BY_COLUMN must be 0 or 1", 0);
	}
	/* The 32-channel blocks' fused kernels keep their weights in shared memory, and the window
	 * block its V. By column, every B fragment loads column-major: on Intel's Windows driver
	 * B's network at 1024x576 took 4 % less (HANDOFF 2026-11-15, night); on Mesa it took
	 * 7-10 % more, the feed-forwards 40 % (2026-11-16, night), and 6-10 % again with the 12-03
	 * kernels, the feed-forwards 38-43 % and the window blocks 11-13 % (2026-12-04). The same
	 * values in every fragment, so the same bytes either way. `XMX_FUSED_BY_COLUMN=0|1` sets it
	 * on any driver. Fixed before any pipelines are created. */
	g.fused_by_column = g.driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
	const char *fused_column = getenv("XMX_FUSED_BY_COLUMN");
	if (fused_column) {
		if (!strcmp(fused_column, "1")) g.fused_by_column = 1;
		else if (!strcmp(fused_column, "0")) g.fused_by_column = 0;
		else FAIL("XMX_FUSED_BY_COLUMN must be 0 or 1", 0);
	}
	/* Every E4M3 publish by a magic constant (publish.glsl, constant 5): the same bits for
	 * every input. On Mesa a network takes 3.5-7 % less (B at 1344x768 73.9-74.4 -> 70.4-71.2
	 * ms, A 140.1-140.3 -> 133.6-133.8; HANDOFF 2026-11-22, night). Intel's Windows compiler
	 * ran one 10-22 % slower in October (notes/improve-e4m3-probe-20261013.md), but after
	 * November's kernels 1-5 % faster on 101.9150, by the median in all 8 comparisons (B and A
	 * at 576x1024 and 320x512, HANDOFF 2026-11-22, midday). So on both drivers where it was
	 * measured; `XMX_E4M3_MAGIC=0|1` sets it on any driver. Fixed before any pipelines are
	 * created. */
	g.e4m3_magic = g.driver == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA
	            || g.driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
	const char *magic = getenv("XMX_E4M3_MAGIC");
	if (magic) {
		if (!strcmp(magic, "1")) g.e4m3_magic = 1;
		else if (!strcmp(magic, "0")) g.e4m3_magic = 0;
		else FAIL("XMX_E4M3_MAGIC must be 0 or 1", 0);
	}
	/* Two load and store forms, timed on Intel's Windows driver (HANDOFF 2026-12-03) and then on
	 * Mesa (HANDOFF 2026-12-04). Constant 12, the staged GEMM's window gather (`window_a`) on
	 * its packed loads, all of a step's loads out before any store: on both, since on Mesa too
	 * it takes 1-3 % off a network at every field timed, the staged GEMMs 3-4 %. Constant 13,
	 * float32 outputs stored 16 bytes at a time by the staged GEMM's and the fused
	 * feed-forward's epilogues: on Intel's Windows driver alone, as Mesa read it level (-1 to
	 * +3 % by the median). The same values in the same places either way, so the same bytes.
	 * `XMX_STAGED_WINDOW_PACKED=0|1` and `XMX_VEC4_STORES=0|1` set them on any driver. Fixed
	 * before any pipelines are created. */
	g.staged_window_packed = g.driver == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA
	                      || g.driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
	const char *window_packed = getenv("XMX_STAGED_WINDOW_PACKED");
	if (window_packed) {
		if (!strcmp(window_packed, "1")) g.staged_window_packed = 1;
		else if (!strcmp(window_packed, "0")) g.staged_window_packed = 0;
		else FAIL("XMX_STAGED_WINDOW_PACKED must be 0 or 1", 0);
	}
	g.vec4_stores = g.driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
	const char *vec4 = getenv("XMX_VEC4_STORES");
	if (vec4) {
		if (!strcmp(vec4, "1")) g.vec4_stores = 1;
		else if (!strcmp(vec4, "0")) g.vec4_stores = 0;
		else FAIL("XMX_VEC4_STORES must be 0 or 1", 0);
	}
	VkPhysicalDeviceVulkan13Features v13 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &cm,
		.subgroupSizeControl = (g.pin32 & 1) ? VK_TRUE : VK_FALSE,
		.computeFullSubgroups = (g.pin32 & 2) ? VK_TRUE : VK_FALSE };
	/* Shared-memory blocks that alias: gemm_staged.comp puts its operand tiles and its
	 * output stage in the same bytes, which is what fits sixteen of its workgroups in a
	 * core's 128 KB (notes/improve-shared-memory.md). */
	VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR wm = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR, .pNext = &v13,
		.workgroupMemoryExplicitLayout = VK_TRUE, .workgroupMemoryExplicitLayoutScalarBlockLayout = VK_TRUE,
		.workgroupMemoryExplicitLayout16BitAccess = VK_TRUE };
	/* bufferDeviceAddress lets the resident path pass operands as 64-bit pointers in
	 * push constants, so a whole block of dispatches records into one command buffer
	 * without a descriptor pool. scalarBlockLayout matches the shaders' layout. */
	VkPhysicalDeviceVulkan12Features v12 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &wm,
		.vulkanMemoryModel = VK_TRUE, .vulkanMemoryModelDeviceScope = VK_TRUE, .shaderFloat16 = VK_TRUE,
		.bufferDeviceAddress = VK_TRUE, .scalarBlockLayout = VK_TRUE };
	VkPhysicalDeviceVulkan11Features v11 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &v12,
		.storageBuffer16BitAccess = VK_TRUE };
	/* The shaders do their address arithmetic in uint64_t, which declares SPIR-V's Int64
	 * capability, and that needs shaderInt64 on: the validation layer says so for nine of
	 * them. Mesa never minded. Asked for only where the device has it. */
	VkPhysicalDeviceFeatures base;
	vkGetPhysicalDeviceFeatures(g.pd, &base);
	g.has_int16 = base.shaderInt16 == VK_TRUE;
	g.window_in_regs = -1;
	const char *win_regs = getenv("XMX_WINDOW_IN_REGS");
	if (win_regs) {
		if (!strcmp(win_regs, "1")) g.window_in_regs = 1;
		else if (!strcmp(win_regs, "0")) g.window_in_regs = 0;
		else FAIL("XMX_WINDOW_IN_REGS must be 0 or 1", 0);
	}
	/* The register handoffs, the 8 KB layout and the 16-bit build were timed on Intel's Windows driver
	 * alone (2026-11-30): elsewhere each is off unless its variable asks. Mesa's probe refuses the
	 * handoffs, rightly: it packs an A operand's halves in pairs along K, which a float32 accumulator
	 * is not, and forced past the probe they made B's network 8-15 % slower there, the window block
	 * 38-50 % (HANDOFF 2026-12-01). The 16-bit build alone, without the handoffs, reads level there
	 * (a network -2 to +1 % by the median, HANDOFF 2026-12-04). */
	int handoffs_by_default = g.driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
	g.window_bits16 = g.has_int16 && handoffs_by_default ? -1 : 0;
	const char *win_b16 = getenv("XMX_WINDOW_BITS16");
	if (win_b16) {
		if (!strcmp(win_b16, "1")) {
			if (!g.has_int16) FAIL("XMX_WINDOW_BITS16=1 needs shaderInt16 on this device", 0);
			g.window_bits16 = 1;
		} else if (!strcmp(win_b16, "0")) g.window_bits16 = 0;
		else FAIL("XMX_WINDOW_BITS16 must be 0 or 1", 0);
	}
	g.window_slm_mode = -1;
	const char *win_slm = getenv("XMX_WINDOW_SLM_MODE");
	if (win_slm) {
		if (!strcmp(win_slm, "0")) g.window_slm_mode = 0;
		else if (!strcmp(win_slm, "1")) g.window_slm_mode = 1;
		else if (!strcmp(win_slm, "2")) g.window_slm_mode = 2;
		else FAIL("XMX_WINDOW_SLM_MODE must be 0, 1 or 2", 0);
	}
	g.ffn_in_regs = -1;
	const char *ffn_regs = getenv("XMX_FFN_IN_REGS");
	if (ffn_regs) {
		if (!strcmp(ffn_regs, "1")) g.ffn_in_regs = 1;
		else if (!strcmp(ffn_regs, "0")) g.ffn_in_regs = 0;
		else FAIL("XMX_FFN_IN_REGS must be 0 or 1", 0);
	}
	g.ffn_stem_reload = 1;
	const char *ffn_reload = getenv("XMX_FFN_STEM_RELOAD");
	if (ffn_reload) {
		if (!strcmp(ffn_reload, "1")) g.ffn_stem_reload = 1;
		else if (!strcmp(ffn_reload, "0")) g.ffn_stem_reload = 0;
		else FAIL("XMX_FFN_STEM_RELOAD must be 0 or 1", 0);
	}
	g.ffn_direct_epi = 1;
	const char *ffn_direct = getenv("XMX_FFN_DIRECT_EPI");
	if (ffn_direct) {
		if (!strcmp(ffn_direct, "1")) g.ffn_direct_epi = 1;
		else if (!strcmp(ffn_direct, "0")) g.ffn_direct_epi = 0;
		else FAIL("XMX_FFN_DIRECT_EPI must be 0 or 1", 0);
	}
	/* The GPU image path corrects its float divisions to the CPU's correctly rounded quotients
	 * with a fused residual, and Mesa does not keep that residual exact: a ulp off in 7-17 % of
	 * quotients, so the path was not the CPU's bytes there (HANDOFF 2026-11-22, night). Its
	 * `_f64` builds divide through double instead, which needs shaderFloat64 on: on Mesa's ANV
	 * where the device has it, the float correction everywhere else, as on Intel's Windows
	 * driver, where it is exact. `XMX_IMAGE_DIVIDE_F64=0|1` sets it on any driver with the
	 * feature. */
	g.divide_f64 = g.driver == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA && base.shaderFloat64;
	const char *divide_f64 = getenv("XMX_IMAGE_DIVIDE_F64");
	if (divide_f64) {
		if (!strcmp(divide_f64, "0")) g.divide_f64 = 0;
		else if (!strcmp(divide_f64, "1") && base.shaderFloat64) g.divide_f64 = 1;
		else FAIL("XMX_IMAGE_DIVIDE_F64 must be 0, or 1 on a device with shaderFloat64", 0);
	}
	/* XMX_PIPELINE_STATS: the compiler's own account of each pipeline (build_pipeline_spec) */
	const char *stats_path = getenv("XMX_PIPELINE_STATS");
	int stats = 0;
	if (stats_path && *stats_path) {
		uint32_t n = 0;
		vkEnumerateDeviceExtensionProperties(g.pd, NULL, &n, NULL);
		VkExtensionProperties *have = calloc(n ? n : 1, sizeof *have);
		if (have && vkEnumerateDeviceExtensionProperties(g.pd, NULL, &n, have) >= 0)
			for (uint32_t i = 0; i < n; i++)
				if (!strcmp(have[i].extensionName,
					    VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME))
					stats = 1;
		free(have);
		if (!stats)
			fprintf(stderr, "libxmx: XMX_PIPELINE_STATS is set, but %s has no %s\n",
				g.name, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
	}
	VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR executables = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR,
		.pNext = &v11, .pipelineExecutableInfo = VK_TRUE };
	VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
					 .pNext = stats ? (void *)&executables : (void *)&v11,
					 .features.shaderInt64 = base.shaderInt64,
					 .features.shaderInt16 = g.has_int16 ? VK_TRUE : VK_FALSE,
					 .features.shaderFloat64 = g.divide_f64 ? VK_TRUE : VK_FALSE };
	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
					.pNext = priority.globalPriority ? &priority : NULL,
					.queueFamilyIndex = g.qi, .queueCount = 1, .pQueuePriorities = &prio };
	const char *ext[6];
	uint32_t next = 0;
	ext[next++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
	ext[next++] = VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME;
	if (stats) ext[next++] = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
#ifdef _WIN32
	{
		uint32_t count=0; int memory=0,semaphore=0;
		vkEnumerateDeviceExtensionProperties(g.pd,NULL,&count,NULL);
		VkExtensionProperties *have=calloc(count?count:1,sizeof *have);
		if(have && vkEnumerateDeviceExtensionProperties(g.pd,NULL,&count,have)>=0)
			for(uint32_t i=0;i<count;i++) {
				memory |= !strcmp(have[i].extensionName,VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
				semaphore |= !strcmp(have[i].extensionName,VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME);
			}
		free(have);
		g.external=memory;
		g.external_semaphore=memory && semaphore;
		if(g.external) {
			ext[next++]=VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME;
			if(semaphore) ext[next++]=VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME;
		}
		/* A D3D12 fence imports as a timeline semaphore, Vulkan 1.2's own. */
		g.timeline=0;
		if(g.external_semaphore && props.apiVersion>=VK_API_VERSION_1_2) {
			VkPhysicalDeviceVulkan12Features have12={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
			VkPhysicalDeviceFeatures2 query={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,.pNext=&have12};
			vkGetPhysicalDeviceFeatures2(g.pd,&query);
			g.timeline=have12.timelineSemaphore==VK_TRUE;
			v12.timelineSemaphore=g.timeline?VK_TRUE:VK_FALSE;
		}
	}
#else
	{
		/* A Vulkan client's buffers and semaphores come over the daemon's socket as file
		 * descriptors (nr_gpu_bridge.h, SCM_RIGHTS), which import as OPAQUE_FD. */
		uint32_t count=0; int memory=0,semaphore=0;
		vkEnumerateDeviceExtensionProperties(g.pd,NULL,&count,NULL);
		VkExtensionProperties *have=calloc(count?count:1,sizeof *have);
		if(have && vkEnumerateDeviceExtensionProperties(g.pd,NULL,&count,have)>=0)
			for(uint32_t i=0;i<count;i++) {
				memory |= !strcmp(have[i].extensionName,VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
				semaphore |= !strcmp(have[i].extensionName,VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
			}
		free(have);
		g.external=memory;
		g.external_semaphore=memory && semaphore;
		if(g.external) {
			ext[next++]=VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
			if(semaphore) ext[next++]=VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
		}
		g.timeline=0;
	}
#endif
	if (priority.globalPriority) ext[next++] = priority_extension;
	VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2,
				   .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
				   .enabledExtensionCount = next, .ppEnabledExtensionNames = ext };
	r = vkCreateDevice(g.pd, &dci, NULL, &g.dev);
	if (priority.globalPriority && (r == VK_ERROR_NOT_PERMITTED_KHR || r == VK_ERROR_INITIALIZATION_FAILED)) {
		/* Above medium can need a privilege (Linux: CAP_SYS_NICE): the default, said. */
		fprintf(stderr, "libxmx: queue priority %s refused (%d); the driver's default\n",
			priority_name, (int)r);
		qci.pNext = NULL;
		dci.enabledExtensionCount = next - 1;
		r = vkCreateDevice(g.pd, &dci, NULL, &g.dev);
		priority.globalPriority = 0;
	}
	if (r) FAIL("vkCreateDevice", r);
	{
		VkPhysicalDeviceIDProperties id={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
		VkPhysicalDeviceProperties2 props={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,.pNext=&id};
		vkGetPhysicalDeviceProperties2(g.pd,&props);
		memcpy(g.device_uuid,id.deviceUUID,VK_UUID_SIZE);
		memcpy(g.driver_uuid,id.driverUUID,VK_UUID_SIZE);
		memcpy(g.device_luid,id.deviceLUID,VK_LUID_SIZE);
		g.luid_valid=id.deviceLUIDValid==VK_TRUE;
	}
	if (priority.globalPriority || g.qi || (family && *family))
		fprintf(stderr, "libxmx: queue family %u%s%s\n", g.qi,
			priority.globalPriority ? ", priority " : "",
			priority.globalPriority ? priority_name : "");
	vkGetDeviceQueue(g.dev, g.qi, 0, &g.q);
	if (stats) {
		g.stats_props = (PFN_vkGetPipelineExecutablePropertiesKHR)
			vkGetDeviceProcAddr(g.dev, "vkGetPipelineExecutablePropertiesKHR");
		g.stats_values = (PFN_vkGetPipelineExecutableStatisticsKHR)
			vkGetDeviceProcAddr(g.dev, "vkGetPipelineExecutableStatisticsKHR");
		g.stats_ir = (PFN_vkGetPipelineExecutableInternalRepresentationsKHR)
			vkGetDeviceProcAddr(g.dev, "vkGetPipelineExecutableInternalRepresentationsKHR");
		const char *ir = getenv("XMX_PIPELINE_IR");
		g.ir_dir = ir && *ir && g.stats_ir ? ir : NULL;
		if (g.stats_props && g.stats_values) g.stats = fopen(stats_path, "a");
		if (!g.stats) fprintf(stderr, "libxmx: cannot write pipeline statistics to %s\n", stats_path);
	}

	VkDescriptorSetLayoutBinding bind[3];
	for (int i = 0; i < 3; i++)
		bind[i] = (VkDescriptorSetLayoutBinding){ .binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
							  .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT };
	VkDescriptorSetLayoutCreateInfo dl = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
					       .bindingCount = 3, .pBindings = bind };
	if ((r = vkCreateDescriptorSetLayout(g.dev, &dl, NULL, &g.dsl))) FAIL("dsl", r);
	VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .size = 12 };
	VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
					   .setLayoutCount = 1, .pSetLayouts = &g.dsl,
					   .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
	if ((r = vkCreatePipelineLayout(g.dev, &pli, NULL, &g.pl))) FAIL("pipeline layout", r);

	if (build_pipeline(spv_path, g.pl, &g.pipe))
		return -1;

	VkDescriptorPoolSize ps = { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 3 };
	VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
					   .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
	if ((r = vkCreateDescriptorPool(g.dev, &dpi, NULL, &g.dpool))) FAIL("descriptor pool", r);
	VkDescriptorSetAllocateInfo dsa = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
					    .descriptorPool = g.dpool, .descriptorSetCount = 1, .pSetLayouts = &g.dsl };
	if ((r = vkAllocateDescriptorSets(g.dev, &dsa, &g.set))) FAIL("descriptor set", r);

	VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
					 .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
					 .queueFamilyIndex = g.qi };
	if ((r = vkCreateCommandPool(g.dev, &cpci, NULL, &g.cpool))) FAIL("command pool", r);
	VkCommandBufferAllocateInfo cba = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
					    .commandPool = g.cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
					    .commandBufferCount = 1 };
	if ((r = vkAllocateCommandBuffers(g.dev, &cba, &g.cb))) FAIL("command buffer", r);
	VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	if ((r = vkCreateFence(g.dev, &fi, NULL, &g.fence))) FAIL("fence", r);

	g.ready = 1;
	return 0;
}

/* Zero-copy path: hand the caller the mapped operand buffers so it can build A in
 * place and read C in place, instead of memcpying both across. On a shared-memory
 * APU those copies buy nothing. `xmx_reserve` may reallocate, so the pointers it
 * returns are valid only until the next call. */
int xmx_reserve(unsigned M, unsigned N, unsigned K, void **pa, void **pb, void **pc)
{
	if (!g.ready) FAIL("not initialised", 0);
	if (ensure(&g.A, (VkDeviceSize)M * K * 2, 0) || ensure(&g.B, (VkDeviceSize)K * N * 2, 0)
	    || ensure(&g.C, (VkDeviceSize)M * N * 4, 1))
		return -1;
	if (pa) *pa = g.A.p;
	if (pb) *pb = g.B.p;
	if (pc) *pc = g.C.p;
	return 0;
}

/* iters > 1 dispatches the same work repeatedly inside one submit, so the caller can
 * time the GPU without host copies dominating. */
int xmx_gemm(unsigned M, unsigned N, unsigned K, const void *a, const void *b, void *c, unsigned iters)
{
	if (!g.ready) FAIL("not initialised", 0);
	VkDeviceSize sa = (VkDeviceSize)M * K * 2, sb = (VkDeviceSize)K * N * 2, sc = (VkDeviceSize)M * N * 4;
	if (ensure(&g.A, sa, 0) || ensure(&g.B, sb, 0) || ensure(&g.C, sc, 1))
		return -1;
	VkDescriptorBufferInfo dbi[3] = { { g.A.b, 0, sa }, { g.B.b, 0, sb }, { g.C.b, 0, sc } };
	VkWriteDescriptorSet w[3];
	for (int i = 0; i < 3; i++)
		w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g.set,
					       .dstBinding = i, .descriptorCount = 1,
					       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[i] };
	vkUpdateDescriptorSets(g.dev, 3, w, 0, NULL);
	if (a) memcpy(g.A.p, a, sa);
	if (b) memcpy(g.B.p, b, sb);

	vkResetCommandBuffer(g.cb, 0);
	VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
					.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	vkBeginCommandBuffer(g.cb, &bi);
	vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pipe);
	vkCmdBindDescriptorSets(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl, 0, 1, &g.set, 0, NULL);
	unsigned pc[3] = { M, N, K };
	vkCmdPushConstants(g.cb, g.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc);
	VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
			       .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
			       .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT };
	for (unsigned i = 0; i < (iters ? iters : 1); i++) {
		vkCmdDispatch(g.cb, N / 16, M / 8, 1);
		if (i + 1 < iters)
			vkCmdPipelineBarrier(g.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
	}
	vkEndCommandBuffer(g.cb);
	vkResetFences(g.dev, 1, &g.fence);
	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &g.cb };
	VkResult r = vkQueueSubmit(g.q, 1, &si, g.fence);
	if (r) FAIL("submit", r);
	r = vkWaitForFences(g.dev, 1, &g.fence, VK_TRUE, 60ull * 1000000000ull);
	if (r) FAIL("fence wait", r);
	if (c) memcpy(c, g.C.p, sc);
	return 0;
}


/* The batched pipeline is built on first use: the extra shader takes seven push
 * constants instead of three, so it needs its own pipeline layout. */
int xmx_init_batched(const char *spv_path)
{
	if (!g.ready) FAIL("not initialised", 0);
	if (g.pipeb) return 0;
	VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .size = 28 };
	VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
					   .setLayoutCount = 1, .pSetLayouts = &g.dsl,
					   .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
	VkResult r = vkCreatePipelineLayout(g.dev, &pli, NULL, &g.plb);
	if (r) FAIL("batched pipeline layout", r);
	return build_pipeline(spv_path, g.plb, &g.pipeb);
}

/* Byte capacities, so the caller can lay the three tensors out itself. */
int xmx_reserve_bytes(unsigned long long a, unsigned long long b, unsigned long long c,
		      void **pa, void **pb, void **pc)
{
	if (!g.ready) FAIL("not initialised", 0);
	if (ensure(&g.A, a, 0) || ensure(&g.B, b, 0) || ensure(&g.C, c, 1))
		return -1;
	if (pa) *pa = g.A.p;
	if (pb) *pb = g.B.p;
	if (pc) *pc = g.C.p;
	return 0;
}

int xmx_gemm_batched(unsigned M, unsigned N, unsigned K, unsigned batch,
		     unsigned sa, unsigned sb, unsigned sc, unsigned bt)
{
	if (!g.pipeb) FAIL("batched pipeline not built", 0);
	VkDeviceSize sza = (VkDeviceSize)batch * sa * 2, szb = (VkDeviceSize)batch * sb * 2,
		     szc = (VkDeviceSize)batch * sc * 4;
	VkDescriptorBufferInfo dbi[3] = { { g.A.b, 0, sza }, { g.B.b, 0, szb }, { g.C.b, 0, szc } };
	VkWriteDescriptorSet w[3];
	for (int i = 0; i < 3; i++)
		w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g.set,
					       .dstBinding = i, .descriptorCount = 1,
					       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[i] };
	vkUpdateDescriptorSets(g.dev, 3, w, 0, NULL);

	vkResetCommandBuffer(g.cb, 0);
	VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
					.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	vkBeginCommandBuffer(g.cb, &bi);
	vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pipeb);
	vkCmdBindDescriptorSets(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.plb, 0, 1, &g.set, 0, NULL);
	unsigned push[7] = { M, N, K, sa, sb, sc, bt };
	vkCmdPushConstants(g.cb, g.plb, VK_SHADER_STAGE_COMPUTE_BIT, 0, 28, push);
	vkCmdDispatch(g.cb, N / 16, M / 8, batch);
	vkEndCommandBuffer(g.cb);
	vkResetFences(g.dev, 1, &g.fence);
	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &g.cb };
	VkResult r = vkQueueSubmit(g.q, 1, &si, g.fence);
	if (r) FAIL("submit", r);
	r = vkWaitForFences(g.dev, 1, &g.fence, VK_TRUE, 60ull * 1000000000ull);
	if (r) FAIL("fence wait", r);
	return 0;
}

/* ------------------------------------------------------------------------- */
/* The resident runtime.                                                      */
/*                                                                            */
/* Operands are 64-bit device addresses in the push constants rather than      */
/* descriptor bindings, so recording is just push-and-dispatch and a whole     */
/* block's dispatches go into one command buffer with one fence at the end,    */
/* instead of one submit per GEMM. Activations stay in device buffers between  */
/* passes; the point is not a faster kernel but the traffic that disappears.   */
/* ------------------------------------------------------------------------- */

int xmx_res_init(const char *gemm_spv, const char *unary_spv, const char *row_spv,
		 const char *history_spv, const char *tiled_spv, const char *staged_spv)
{
	if (!g.ready) FAIL("not initialised", 0);
	if (g.rready) return 0;
	VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .size = sizeof(struct push) };
	VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
					   .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
	VkResult r = vkCreatePipelineLayout(g.dev, &pli, NULL, &g.rpl);
	if (r) FAIL("resident pipeline layout", r);
	const char *paths[] = { gemm_spv, tiled_spv, staged_spv, unary_spv, row_spv };
	for (unsigned i = 0; i < 5; i++) {
		g.rpaths[i] = strdup(paths[i]);
		if (!g.rpaths[i]) FAIL("pipeline path allocation", 0);
	}
	const char *spec = getenv("XMX_SPECIALIZE");
	g.specialize = spec ? (unsigned)atoi(spec) : 7;
	if (g.specialize > 7) FAIL("XMX_SPECIALIZE must be in 0..7", 0);
	if (build_pipeline(gemm_spv, g.rpl, &g.rgemm) || build_pipeline(unary_spv, g.rpl, &g.runary)
	    || build_pipeline(row_spv, g.rpl, &g.rrow)
	    || build_pipeline(history_spv, g.rpl, &g.rhistory)
	    || build_pipeline(tiled_spv, g.rpl, &g.rtiled)
	    || build_pipeline(staged_spv, g.rpl, &g.rstaged))
		return -1;
	const char *tile = getenv("XMX_TILE_K");
	g.tiling = tile ? atoi(tile) : 1;
	g.tilem = block_size("XMX_TILE_M", 16);
	g.tilen = block_size("XMX_TILE_N", 32);
	const char *sk = getenv("XMX_STAGE_K");
	g.staging = sk ? (unsigned)atoi(sk) : 32;
	/* On by default: the live extent's GEMMs whose M is not whole 64-row blocks — 144 or 400
	 * rows at the deeper levels — ran on the tiled kernel at half the staged one's speed.
	 * Live, 512x288 at scale 0.35: 42.7 -> 36.7 ms, bit-identical. It pays only where some
	 * level's pixel count is not whole 64-row blocks: at 320x320 and 1920x1088, not at
	 * 1280x768. 0 is the comparison. */
	const char *sp = getenv("XMX_STAGED_PARTIAL");
	g.staged_partial = sp ? (unsigned)atoi(sp) : 1;
	/* the 32-row staged builds, once `xmx_staged32_init` has them; 0 is the comparison */
	const char *s32 = getenv("XMX_STAGED32");
	g.staged32 = s32 ? (unsigned)atoi(s32) : 1;
	/* The 128x64 staged build for wide, deep-K GEMMs (gemm_staged_wide.spv): B at 1152x1920
	 * 6 % faster on Intel's Windows driver (HANDOFF 2026-12-03). Mesa's compiler spills it (97
	 * to 123 spills, 8 KB of scratch, 391-410 live registers where the 64x32 build has none and
	 * 235-254), and a network there takes 12-44 % longer (HANDOFF 2026-12-04), so it stays off
	 * there; `XMX_STAGED_WIDE=0|1` sets it on any driver. */
	g.staged_wide = g.driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
	const char *sw = getenv("XMX_STAGED_WIDE");
	if (sw) {
		if (!strcmp(sw, "1")) g.staged_wide = 1;
		else if (!strcmp(sw, "0")) g.staged_wide = 0;
		else FAIL("XMX_STAGED_WIDE must be 0 or 1", 0);
	}
	VkCommandBufferAllocateInfo cba = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
					    .commandPool = g.cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
					    .commandBufferCount = 1 };
	if ((r = vkAllocateCommandBuffers(g.dev, &cba, &g.rcb))) FAIL("resident command buffer", r);
	if ((r = vkAllocateCommandBuffers(g.dev, &cba, &g.tcb))) FAIL("transfer command buffer", r);
	VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	if ((r = vkCreateFence(g.dev, &fi, NULL, &g.rfence))) FAIL("resident fence", r);
	if ((r = vkCreateFence(g.dev, &fi, NULL, &g.tfence))) FAIL("transfer fence", r);
	g.unmapped = want_unmapped();
	if (unary_spv && !strstr(unary_spv, "half_probe") && nr_cl_init() > 0) {
#ifdef _WIN32
		if (g.external && nr_cl_has_ext_mem())
			g.get_mem_win32 = (PFN_vkGetMemoryWin32HandleKHR)
				vkGetDeviceProcAddr(g.dev, "vkGetMemoryWin32HandleKHR");
#else
		if (g.external && nr_cl_has_ext_mem())
			g.get_mem_fd = (PFN_vkGetMemoryFdKHR)
				vkGetDeviceProcAddr(g.dev, "vkGetMemoryFdKHR");
#endif
		g.cl_active = 1;
		g.weights_by_column = 0;
		g.fused_by_column = 0;
		g.e4m3_weights = 1;
		g.staged_window_packed = 1;
		g.ffn_in_regs = 1;
		g.ffn_direct_epi = 1;
	}
	g.rready = 1;
	return 0;
}

/* `kind`: 0 the graph's own buffers, 1 a buffer the host reads back, 2 one it writes.
 *
 * Kinds 1 and 2 are always mapped — they exist to be touched by the host, and on an
 * unmapped device they are the staging the graph copies through. Kind 0 follows the
 * device: mapped where the host can see the card's memory, device-local and unmapped
 * where it cannot. */
int xmx_buf_create_kind(unsigned long long bytes, int kind)
{
	if (!g.rready) FAIL("resident runtime not initialised", 0);
	if (kind < 0 || kind > 3) FAIL("invalid resident buffer kind", 0);
	int id = -1;
	for (int i = 0; i < MAX_RBUF; i++)
		if (!rbufs[i].live) { id = i; break; }
	if (id < 0) FAIL("out of buffer slots", 0);
	struct rbuf *rb = &rbufs[id];
	*rb = (struct rbuf){ 0 };
	if (g.cl_active && kind == 0) {
		uint64_t sz = bytes ? bytes : 64ull;
		int cid = nr_cl_buf_create(sz);
		if (cid < 0) FAIL(nr_cl_error(), -1);
		rb->cl_buf_plus1 = cid + 1;
		rb->size = sz;
		rb->gen = ++g.next_buf_gen;
		rb->live = 1;
		return id;
	}
	VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes ? bytes : 4,
				  .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
					   | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
					   | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT };
#ifdef _WIN32
	VkExternalMemoryHandleTypeFlags ext_ht = (nr_cl_has_ext_mem() == 2)
		? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT
		: VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
	/* On Windows, Intel's Vulkan driver (igvk64) crashes in vkBindBufferMemory when
	 * OPAQUE_WIN32 export is attached to HOST_VISIBLE memory types (kind==1/2). Export
	 * only DEVICE (kind==3, non-host-visible DEVICE_LOCAL), which is the live GPU
	 * image-pipeline handoff path; host-mapped kind==1/2 stay non-exportable and use
	 * the OpenCL shadow sync path cleanly. */
	int want_export = g.cl_active && g.external && g.get_mem_win32 != NULL
		&& nr_cl_has_ext_mem() && kind == 3;
#else
	VkExternalMemoryHandleTypeFlags ext_ht = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
	int want_export = g.cl_active && g.external && g.get_mem_fd != NULL
		&& nr_cl_has_ext_mem() && kind != 1;
#endif
	VkExternalMemoryBufferCreateInfo emb = {
		.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
		.handleTypes = ext_ht,
	};
	/* Export DEVICE (kind==3) and HOST_WRITE (kind==2) buffers for zero-copy
	 * DMA-BUF / Win32 handle import; keep HOST_READ (kind==1) non-exportable
	 * so Vulkan preserves HOST_CACHED. */
	if (want_export) bi.pNext = &emb;
	VkResult r = vkCreateBuffer(g.dev, &bi, NULL, &rb->b);
	if (r) FAIL("vkCreateBuffer (resident)", r);
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(g.dev, rb->b, &mr);
	int unmapped = kind == 3 || (kind == 0 && g.unmapped);
	const char *failure = unmapped ? "no device-local memory type"
				       : "no host-visible memory type";
	uint32_t mt = unmapped ? memtype_device(mr.memoryTypeBits)
			       : memtype(mr.memoryTypeBits,
					 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
					 | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, kind == 1);
	if (mt == UINT32_MAX) goto failed_kind;
	VkMemoryAllocateFlagsInfo fl = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
					 .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
	VkExportMemoryAllocateInfo exp_ai = {
		.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
		.handleTypes = ext_ht,
	};
	VkMemoryDedicatedAllocateInfo ded_ai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
		.pNext = &exp_ai,
		.buffer = rb->b,
	};
	if (want_export) fl.pNext = &ded_ai;
	VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &fl,
				    .allocationSize = mr.size, .memoryTypeIndex = mt };
	failure = "vkAllocateMemory (resident)";
	if ((r = vkAllocateMemory(g.dev, &ai, NULL, &rb->m))) goto failed_kind;
	failure = "vkBindBufferMemory (resident)";
	if ((r = vkBindBufferMemory(g.dev, rb->b, rb->m, 0))) goto failed_kind;
	if (!unmapped) {
		failure = "vkMapMemory (resident)";
		if ((r = vkMapMemory(g.dev, rb->m, 0, VK_WHOLE_SIZE, 0, &rb->p))) goto failed_kind;
	}
	rb->mapped = !unmapped;
	if (want_export) rb->cl_exportable = 1;
	VkBufferDeviceAddressInfo ai2 = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = rb->b };
	rb->addr = vkGetBufferDeviceAddress(g.dev, &ai2);
	rb->size = bi.size;
	rb->gen = ++g.next_buf_gen;
	rb->live = 1;
	return id;
failed_kind:
	if (rb->p) vkUnmapMemory(g.dev, rb->m);
	if (rb->b) vkDestroyBuffer(g.dev, rb->b, NULL);
	if (rb->m) vkFreeMemory(g.dev, rb->m, NULL);
	*rb = (struct rbuf){ 0 };
	FAIL(failure, r);
}

int xmx_buf_create(unsigned long long bytes) { return xmx_buf_create_kind(bytes, 0); }

/* Mark a buffer as E4M3 bytes, for a GEMM to read as its B (record_gemm): the staged
 * kernel's packed loader decodes them, and no other pass may take the buffer. */
int xmx_buf_mark_e4m3(int id)
{
	if (id < 0 || id >= MAX_RBUF || !rbufs[id].live) FAIL("buffer is not live", 0);
	if (!g.e4m3_weights) FAIL("E4M3 GEMM operands are off on this device (xmx_e4m3_weights)", 0);
	rbufs[id].e4m3 = 1;
	return 0;
}

/* Mark a buffer as a GEMM's B kept by column: N x K, the weight matrix transposed, each
 * batch item its own. record_gemm reads it so, the staged kernel by its packed loads
 * (gemm_staged.comp, 0x8000000) and any other as a transposed B, and no other pass may take
 * the buffer: to them it is not an operand (addr_of). */
int xmx_buf_mark_by_column(int id)
{
	if (id < 0 || id >= MAX_RBUF || !rbufs[id].live) FAIL("buffer is not live", 0);
	rbufs[id].by_column = 1;
	return 0;
}

int xmx_buf_host_visible(int id)
{
	return (id >= 0 && id < MAX_RBUF && rbufs[id].live && rbufs[id].mapped) ? 1 : 0;
}

int xmx_staging_mode(void) { return g.unmapped; }

/* One growable host-visible buffer, for the transfers that happen once rather than every
 * frame — the weights, and anything a test reads back. Per-frame traffic does not come
 * through here: it is recorded into the graph as a copy, so a frame is still one submit. */
static int submit_commands(VkCommandBuffer commands, int passes);

/* A transfer runs on its own command buffer and fence so it can happen while the frame's
 * graph is still being recorded, which is when the weights arrive. */
static int submit_transfer(void)
{
	VkResult r = vkEndCommandBuffer(g.tcb);
	if (r) FAIL("end transfer", r);
	if ((r = vkResetFences(g.dev, 1, &g.tfence))) FAIL("reset transfer fence", r);
	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
			    .pCommandBuffers = &g.tcb };
	if ((r = vkQueueSubmit(g.q, 1, &si, g.tfence))) FAIL("transfer submit", r);
	g.transfer_pending = 1;
	if ((r = vkWaitForFences(g.dev, 1, &g.tfence, VK_TRUE, 60ull * 1000000000ull))) {
		g.lost = 1; /* A timeout leaves live addresses: stop this runtime too. */
		FAIL("transfer fence", r);
	}
	g.transfer_pending = 0;
	return 0;
}

static int begin_transfer(void)
{
	if (g.lost) FAIL("transfer device unavailable", VK_ERROR_DEVICE_LOST);
	VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
					.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	vkResetCommandBuffer(g.tcb, 0);
	VkResult r = vkBeginCommandBuffer(g.tcb, &bi);
	if (r) FAIL("begin transfer", r);
	return 0;
}

static int ensure_stage(VkDeviceSize size)
{
	if (g.stage.cap >= size) return 0;
	if (g.stage.b) {
		vkUnmapMemory(g.dev, g.stage.m);
		vkDestroyBuffer(g.dev, g.stage.b, NULL);
		vkFreeMemory(g.dev, g.stage.m, NULL);
		g.stage = (struct buf){ 0 };
	}
	VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
				  .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT
					   | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
	VkResult r = vkCreateBuffer(g.dev, &bi, NULL, &g.stage.b);
	if (r) FAIL("vkCreateBuffer (stage)", r);
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(g.dev, g.stage.b, &mr);
	uint32_t mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
			      | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
	if (mt == UINT32_MAX) FAIL("no host-visible staging type", 0);
	VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
				    .allocationSize = mr.size, .memoryTypeIndex = mt };
	if ((r = vkAllocateMemory(g.dev, &ai, NULL, &g.stage.m))) FAIL("vkAllocateMemory (stage)", r);
	if ((r = vkBindBufferMemory(g.dev, g.stage.b, g.stage.m, 0))) FAIL("vkBindBufferMemory (stage)", r);
	if ((r = vkMapMemory(g.dev, g.stage.m, 0, VK_WHOLE_SIZE, 0, &g.stage.p))) FAIL("vkMapMemory (stage)", r);
	g.stage.cap = size;
	return 0;
}

static int stage_copy(int to_device, int id, const void *src, void *dst,
		      unsigned long long offset, unsigned long long bytes)
{
	if (id < 0 || id >= MAX_RBUF || !rbufs[id].live) FAIL("buffer is not live", 0);
	if (offset + bytes > rbufs[id].size) FAIL("transfer runs past the buffer", 0);
	if (!bytes) return 0;
	if (to_device && offset == 0 && bytes >= 64) {
		memcpy(rbufs[id].head64, src, 64);
		rbufs[id].has_head64 = 1;
	}
	if (!rbufs[id].b && rbufs[id].cl_buf_plus1 > 0) {
		int cid = rbufs[id].cl_buf_plus1 - 1;
		if (to_device) {
			rbufs[id].cl_vnni_ready = 0;
			if (nr_cl_buf_upload(cid, src, offset, bytes) != 0) FAIL(nr_cl_error(), -1);
		} else {
			if (nr_cl_buf_download(cid, dst, offset, bytes) != 0) FAIL(nr_cl_error(), -1);
		}
		return 0;
	}
	if (rbufs[id].mapped) {
		unsigned char *p = (unsigned char *)rbufs[id].p + offset;
		if (to_device) {
			rbufs[id].cl_vnni_ready = 0;
			rbufs[id].cl_dirty = 1;
			memcpy(p, src, (size_t)bytes);
		} else {
			memcpy(dst, p, (size_t)bytes);
		}
		return 0;
	}
	if (ensure_stage((VkDeviceSize)bytes)) return -1;
	if (to_device) memcpy(g.stage.p, src, (size_t)bytes);
	if (begin_transfer()) return -1;
	VkBufferCopy region = { .srcOffset = to_device ? 0 : offset,
				.dstOffset = to_device ? offset : 0, .size = bytes };
	if (to_device) vkCmdCopyBuffer(g.tcb, g.stage.b, rbufs[id].b, 1, &region);
	else vkCmdCopyBuffer(g.tcb, rbufs[id].b, g.stage.b, 1, &region);
	if (submit_transfer()) return -1;
	if (to_device) {
		rbufs[id].cl_vnni_ready = 0;
		rbufs[id].cl_dirty = 1;
	} else {
		memcpy(dst, g.stage.p, (size_t)bytes);
	}
	return 0;
}

/* Clearing a buffer the host cannot address is the device's job, and it has to work
 * whether or not a graph is being recorded: the scratch arena allocates and clears its
 * roles lazily, in the middle of the recording that is about to use them. */
static int stage_copy(int to_device, int id, const void *src, void *dst,
		      unsigned long long offset, unsigned long long bytes);

int xmx_buf_zero(int id)
{
	if (id < 0 || id >= MAX_RBUF || !rbufs[id].live) FAIL("buffer is not live", 0);
	if (!rbufs[id].b && rbufs[id].cl_buf_plus1 > 0) {
		rbufs[id].cl_vnni_ready = 0;
		if (nr_cl_buf_zero(rbufs[id].cl_buf_plus1 - 1, rbufs[id].size) != 0)
			FAIL(nr_cl_error(), -1);
		return 0;
	}
	if (rbufs[id].mapped) {
		rbufs[id].cl_vnni_ready = 0;
		memset(rbufs[id].p, 0, (size_t)rbufs[id].size);
		if (rbufs[id].cl_shadow && rbufs[id].cl_buf_plus1 > 0)
			rbufs[id].cl_dirty = nr_cl_buf_zero(rbufs[id].cl_buf_plus1 - 1, (uint64_t)rbufs[id].size) != 0;
		else
			rbufs[id].cl_dirty = 1;
		return 0;
	}
	/* Never into the graph, even while one is being recorded: a recorded fill runs again
	 * on every replay, and `buffer_from` zeroes a weight buffer's padding *before*
	 * uploading the weights — so the graph would wipe them on its way past, every frame.
	 * Clearing means now, on the transfer queue, like the memset it replaces. */
	if (rbufs[id].size & 3) {
		/* vkCmdFillBuffer works in whole words and may not run past the buffer, so a
		 * size that is not a multiple of four would leave a tail dirty. Rare enough to
		 * pay for with a copy rather than a second code path. */
		unsigned char *zeros = calloc(1, (size_t)rbufs[id].size);
		if (!zeros) FAIL("out of memory clearing a buffer", 0);
		int bad = stage_copy(1, id, zeros, NULL, 0, rbufs[id].size);
		free(zeros);
		return bad;
	}
	if (begin_transfer()) return -1;
	vkCmdFillBuffer(g.tcb, rbufs[id].b, 0, rbufs[id].size, 0);
	if (submit_transfer()) return -1;
	rbufs[id].cl_vnni_ready = 0;
	rbufs[id].cl_dirty = 1;
	return 0;
}

int xmx_buf_upload(int id, const void *src, unsigned long long offset, unsigned long long bytes)
{
	if (!src) FAIL("upload source is null", 0);
	return stage_copy(1, id, src, NULL, offset, bytes);
}

int xmx_buf_download(int id, void *dst, unsigned long long offset, unsigned long long bytes)
{
	if (!dst) FAIL("download destination is null", 0);
	return stage_copy(0, id, NULL, dst, offset, bytes);
}

unsigned long long xmx_buf_total_bytes(void)
{
	unsigned long long total = 0;
	for (unsigned i = 0; i < MAX_RBUF; i++) if (rbufs[i].live) total += rbufs[i].size;
	return total;
}

void *xmx_buf_ptr(int id)
{
	if (id >= 0 && id < MAX_RBUF && rbufs[id].live && rbufs[id].p) {
		rbufs[id].cl_host_direct = 1;
		return rbufs[id].p;
	}
	return NULL;
}

unsigned long long xmx_buf_bytes(int id)
{
	return (id >= 0 && id < MAX_RBUF && rbufs[id].live) ? (unsigned long long)rbufs[id].size : 0;
}

int xmx_buf_destroy(int id)
{
	/* A timed-out external submission can still reference imported and graph buffers.
	 * Keep them pinned until process teardown rather than freeing live GPU addresses. */
	if (g.external_pending || g.resident_pending || g.transfer_pending)
		FAIL("GPU submission still pending; buffer retained", -1);
	if (id < 0 || id >= MAX_RBUF || !rbufs[id].live) return 0;
	if (rbufs[id].cl_shadow && g.cl_shadow_count > 0) g.cl_shadow_count--;
	if (rbufs[id].cl_buf_plus1 > 0) nr_cl_buf_destroy(rbufs[id].cl_buf_plus1 - 1);
	if (rbufs[id].mapped && rbufs[id].m) vkUnmapMemory(g.dev, rbufs[id].m);
	if (rbufs[id].b) vkDestroyBuffer(g.dev, rbufs[id].b, NULL);
	if (rbufs[id].m) vkFreeMemory(g.dev, rbufs[id].m, NULL);
	rbufs[id] = (struct rbuf){ 0 };
	return 0;
}

static VkDeviceAddress addr_any(int id)
{
	return (id >= 0 && id < MAX_RBUF && rbufs[id].live) ? rbufs[id].addr : 0;
}

/* A pass's operand. A buffer kept by column is a GEMM's B and nothing else
 * (xmx_buf_mark_by_column): to every other pass it is no operand, so one handed it fails
 * where it is recorded rather than read a transposed matrix as the matrix. */
static VkDeviceAddress addr_of(int id)
{
	return (id >= 0 && id < MAX_RBUF && rbufs[id].live && !rbufs[id].by_column)
	       ? rbufs[id].addr : 0;
}

/* Fused kernels accept weight matrices either row-major or pre-transposed by column
 * (`xmx_buf_mark_by_column`), provided both weight operands share one layout and neither is
 * E4M3. By-column fused weights require `FUSED_BY_COLUMN` so the fragment loads match. */
static int check_fused_weights_by_column(int w0, int w1, const char *err_mismatch, const char *err_e4m3)
{
	if (w0 < 0 || w0 >= MAX_RBUF || !rbufs[w0].live || w1 < 0 || w1 >= MAX_RBUF || !rbufs[w1].live)
		return 0;
	if (rbufs[w0].e4m3 || rbufs[w1].e4m3) FAIL(err_e4m3, 0);
	if (rbufs[w0].by_column != rbufs[w1].by_column) FAIL(err_mismatch, 0);
	if (rbufs[w0].by_column && !g.fused_by_column)
		FAIL("by-column fused weights require XMX_FUSED_BY_COLUMN=1", 0);
	return rbufs[w0].by_column ? 1 : 0;
}

/* Close a pass with a timestamp. Bottom-of-pipe, so it lands after the dispatch has
 * finished rather than after it was issued. Costs one query per pass and nothing at all
 * when profiling is off, which is why it can live on the hot path. */
static void stamp(unsigned family, unsigned subkind)
{
	if (!g.prof || !g.qpool || g.prof_n >= MAX_STAMPS) return;
	stamp_kind[g.prof_n] = (unsigned char)(family * 32u + (subkind & 31u));
	vkCmdWriteTimestamp(g.rcb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g.qpool, g.prof_n);
	g.prof_n++;
}

int xmx_begin(void)
{
	if (!g.rready) FAIL("resident runtime not initialised", 0);
	if (g.lost) FAIL("resident device unavailable", VK_ERROR_DEVICE_LOST);
	if (g.recording) FAIL("already recording", 0);
	vkResetCommandBuffer(g.rcb, 0);
	/* Captured graphs are replayed, so ONE_TIME_SUBMIT is deliberately absent. */
	VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	VkResult r = vkBeginCommandBuffer(g.rcb, &bi);
	if (r) FAIL("begin resident recording", r);
	g.recording = 1;
	g.rec_cl = g.cl_active ? -1 : 0;
	g.recorded = 0;
	g.syncing = 1;
	g.prof_n = 0;
	rec_shadows_clear();
	if (g.prof && g.qpool) {
		vkCmdResetQueryPool(g.rcb, g.qpool, 0, MAX_STAMPS);
		stamp(PK_START, 0);       /* the zero point every later stamp is measured from */
	}
	return 0;
}

static void batch_clear(void);

int xmx_abort(void)
{
	/* Parts cut for one submission (`xmx_batch_cut`) and never submitted go with the recording. */
	batch_clear();
	if (!g.recording) return 0;
	if (g.rec_cl == 1) nr_cl_rec_abort();
	rec_shadows_clear();
	g.rec_cl = 0;
	VkResult r = vkResetCommandBuffer(g.rcb, 0);
	if (r) FAIL("abort resident recording", r);
	g.recording = 0;
	return 0;
}

/* One global barrier between passes. Most passes consume the previous one's output,
 * so this is right by default; where a run of dispatches is known to be independent —
 * the per-head GEMMs of a branched feed-forward write disjoint slices, the three head
 * splits read one buffer and write three — `xmx_sync(0)` suppresses it and `xmx_sync(1)`
 * closes the run with a single barrier. */
static void barrier(void)
{
	if (!g.syncing) return;
	VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
			       .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
			       .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT };
	vkCmdPipelineBarrier(g.rcb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

unsigned long long xmx_buf_address(int id)
{
	return (unsigned long long)addr_any(id);
}

/* Monotonic generation counter assigned on each buffer creation/import so callers that
 * cache recorded command buffers by slot id detect when a freed slot is reused. */
unsigned long long xmx_buf_generation(int id)
{
	return (id >= 0 && id < MAX_RBUF && rbufs[id].live) ? (unsigned long long)rbufs[id].gen : 0ULL;
}

static int classify_img_pipeline(const char *path)
{
	const char *base = path;
	for (const char *p = path; *p; p++)
		if (*p == '/' || *p == '\\') base = p + 1;
	if (strstr(base, "image_preprocess")) return IMG_PREP;
	if (strstr(base, "image_compose")) return IMG_COMPOSE;
	if (strstr(base, "image_stats")) return IMG_STATS;
	if (strstr(base, "image_history")) return IMG_HISTORY;
	return IMG_UNKNOWN;
}

static int rbuf_from_addr(uint64_t addr, uint64_t *out_off)
{
	if (!addr) { if (out_off) *out_off = 0; return -1; }
	for (int i = 0; i < MAX_RBUF; i++) {
		if (rbufs[i].live && rbufs[i].addr && addr >= rbufs[i].addr && addr < rbufs[i].addr + rbufs[i].size) {
			if (out_off) *out_off = addr - rbufs[i].addr;
			return i;
		}
	}
	return -1;
}

static int cl_img_buf(uint64_t addr, int is_write, int *out_rbuf, uint64_t *out_off)
{
	if (!addr) { if (out_rbuf) *out_rbuf = -1; if (out_off) *out_off = 0; return -1; }
	uint64_t off = 0;
	int rid = rbuf_from_addr(addr, &off);
	if (rid < 0) return -2;
	if (out_rbuf) *out_rbuf = rid;
	if (out_off) *out_off = off;
	return cl_buf_of_rw(rid, is_write);
}

int xmx_image_pipeline_init(const char *path)
{
	if (!g.rready || !path || !*path) FAIL("image pipeline needs resident runtime and path", 0);
	if (g.recording) FAIL("cannot create image pipeline while recording", 0);
	for (int i = 0; i < MAX_IMAGE_PIPELINES; i++)
		if (image_pipelines[i].path && !strcmp(image_pipelines[i].path, path)) return i;
	for (int i = 0; i < MAX_IMAGE_PIPELINES; i++) {
		if (image_pipelines[i].pipeline) continue;
		VkPipeline pipeline = VK_NULL_HANDLE;
		if (build_pipeline(path, g.rpl, &pipeline)) return -1;
		char *copy = strdup(path);
		if (!copy) { vkDestroyPipeline(g.dev, pipeline, NULL); FAIL("image pipeline path", 0); }
		image_pipelines[i].pipeline = pipeline;
		image_pipelines[i].path = copy;
		image_pipelines[i].kind = classify_img_pipeline(path);
		return i;
	}
	FAIL("out of image pipeline slots", 0);
}

int xmx_rec_image_pipeline(int id, const void *push, unsigned bytes,
			   unsigned gx, unsigned gy, unsigned gz)
{
	if (!g.recording) FAIL("image pass is not recording", 0);
	if (id < 0 || id >= MAX_IMAGE_PIPELINES || !image_pipelines[id].pipeline)
		FAIL("image pipeline is not live", 0);
	if (!push || !bytes || bytes > sizeof(struct push) || (bytes & 3) || !gx || !gy || !gz)
		FAIL("invalid image push constants or dispatch", 0);
	if (g.cl_active && nr_cl_img_active() && g.rec_cl != 0 && image_pipelines[id].kind != IMG_UNKNOWN) {
		int kind = image_pipelines[id].kind;
		const unsigned char *pb = (const unsigned char *)push;
		if (kind == IMG_PREP && bytes == 104) {
			uint64_t addrs[4];
			uint32_t params[18];
			memcpy(addrs, pb, 32);
			memcpy(params, pb + 32, 72);
			uint32_t flags = params[10];
			uint64_t off = 0;
			int c_raw = cl_img_buf(addrs[0], 0, NULL, &off);
			int c_hist = (flags & 2u) ? cl_img_buf(addrs[1], 0, NULL, &off) : -1;
			int c_feat = cl_img_buf(addrs[2], 1, NULL, &off);
			int c_noise = !(flags & 8u) ? cl_img_buf(addrs[3], 0, NULL, &off) : -1;
			if (c_raw < 0 || c_feat < 0 || ((flags & 2u) && c_hist < 0) || (!(flags & 8u) && c_noise < 0))
				FAIL("OpenCL image_preprocess operand unavailable", -1);
			if (ensure_cl_rec() || nr_cl_rec_img_preprocess(c_raw, c_hist, c_feat, c_noise, params, gx, gy))
				FAIL(nr_cl_error(), -1);
			g.recorded++;
			return 0;
		} else if (kind == IMG_COMPOSE && bytes == 128) {
			uint64_t b[8];
			uint32_t p[16];
			memcpy(b, pb, 64);
			memcpy(p, pb + 64, 64);
			uint32_t flags = p[10];
			int r_h = -1;
			uint64_t off = 0, mot_off = 0;
			int ca = -1, cb = -1, cc = -1, cd = -1, ce = -1, cf = -1, cg = -1, ch = -1, cmot = -1, cmask = -1;
			if (flags & (1024u | 2048u)) {
				if (flags & 1024u) {
					cc = cl_img_buf(b[2], 1, NULL, &off);
					cf = cl_img_buf(b[5], 0, NULL, &off);
					cg = cl_img_buf(b[6], 0, NULL, &off);
				} else {
					ca = cl_img_buf(b[0], 0, NULL, &off);
					cc = cl_img_buf(b[2], 0, NULL, &off);
					ce = cl_img_buf(b[4], 1, NULL, &off);
					cf = cl_img_buf(b[5], 0, NULL, &off);
					cg = cl_img_buf(b[6], 1, NULL, &off);
					if (cg >= 0) (void)cl_img_buf(b[6], 0, NULL, &off);
					ch = cl_img_buf(b[7], 0, &r_h, &off);
					if (flags & 16384u) {
						if (r_h >= 0 && rbufs[r_h].has_head64) {
							uint64_t maddr = (uint64_t)rbufs[r_h].head64[12] | ((uint64_t)rbufs[r_h].head64[13] << 32);
							cmask = cl_img_buf(maddr, 0, NULL, &off);
						}
						if (cmask < 0) FAIL("OpenCL image_compose detail mask unavailable", -1);
					}
				}
			} else {
				ca = cl_img_buf(b[0], 0, NULL, &off);
				cb = cl_img_buf(b[1], 0, NULL, &off);
				cc = (flags & 2u) ? cl_img_buf(b[2], 0, NULL, &off) : -1;
				if (flags & 4u) cd = cl_img_buf(b[3], 0, NULL, &off);
				if (flags & 32768u) {
					int cd_w = cl_img_buf(b[3], 1, NULL, &off);
					if (cd < 0) cd = cd_w;
				}
				ce = cl_img_buf(b[4], 1, NULL, &off);
				cf = (flags & 8u) ? cl_img_buf(b[5], 1, NULL, &off) : -1;
				cg = (flags & (32u | 4096u)) ? cl_img_buf(b[6], 1, NULL, &off) : -1;
				ch = cl_img_buf(b[7], 0, &r_h, &off);
				if (flags & 64u) {
					uint64_t maddr = (uint64_t)p[12] | ((uint64_t)p[13] << 32);
					cmot = cl_img_buf(maddr, 0, NULL, &mot_off);
					if (cmot < 0) FAIL("OpenCL image_compose motion unavailable", -1);
				}
				if (flags & 16384u) {
					if (r_h >= 0 && rbufs[r_h].has_head64) {
						uint64_t maddr = (uint64_t)rbufs[r_h].head64[12] | ((uint64_t)rbufs[r_h].head64[13] << 32);
						cmask = cl_img_buf(maddr, 0, NULL, &off);
					}
					if (cmask < 0) FAIL("OpenCL image_compose mask unavailable", -1);
				}
			}
			if (ensure_cl_rec() || nr_cl_rec_img_compose(ca, cb, cc, cd, ce, cf, cg, ch,
								     cmot, mot_off / 4u, cmask, p, gx, gy))
				FAIL(nr_cl_error(), -1);
			g.recorded++;
			return 0;
		} else if (kind == IMG_STATS && bytes == 56) {
			uint64_t addrs[3];
			uint32_t p[8];
			memcpy(addrs, pb, 24);
			memcpy(p, pb + 24, 32);
			uint32_t mode = p[2];
			uint64_t off = 0;
			int ca = cl_img_buf(addrs[0], 0, NULL, &off);
			if (mode == 6u && ca >= 0) (void)cl_img_buf(addrs[0], 1, NULL, &off);
			int cb = (mode == 1u || mode == 7u) ? cl_img_buf(addrs[1], 0, NULL, &off) : -1;
			int co = (mode != 6u) ? cl_img_buf(addrs[2], 1, NULL, &off) : -1;
			if (ca < 0 || ((mode == 1u || mode == 7u) && cb < 0) || (mode != 6u && co < 0))
				FAIL("OpenCL image_stats operand unavailable", -1);
			if (ensure_cl_rec() || nr_cl_rec_img_stats(ca, cb, co, p, gx, gy))
				FAIL(nr_cl_error(), -1);
			g.recorded++;
			return 0;
		} else if (kind == IMG_HISTORY && bytes == 128) {
			uint64_t b[8];
			uint32_t p[16];
			memcpy(b, pb, 64);
			memcpy(p, pb + 64, 64);
			uint64_t off = 0, mot_off = 0;
			int cmot = cl_img_buf(b[0], 0, NULL, &mot_off);
			int cb = cl_img_buf(b[1], 0, NULL, &off);
			int cc = cl_img_buf(b[2], 0, NULL, &off);
			int cd = cl_img_buf(b[3], 0, NULL, &off);
			int ce = cl_img_buf(b[4], 1, NULL, &off);
			int cf = cl_img_buf(b[5], 1, NULL, &off);
			int cg = cl_img_buf(b[6], 1, NULL, &off);
			if (cmot < 0 || cb < 0 || cc < 0 || cd < 0 || ce < 0 || cf < 0 || cg < 0)
				FAIL("OpenCL image_history operand unavailable", -1);
			if (ensure_cl_rec() || nr_cl_rec_img_history(cmot, mot_off / 4u, cb, cc, cd, ce, cf, cg, p, gx))
				FAIL(nr_cl_error(), -1);
			g.recorded++;
			return 0;
		}
	}
	if (ensure_vk_rec()) return -1;
	VkPhysicalDeviceProperties props;
	vkGetPhysicalDeviceProperties(g.pd, &props);
	if (gx > props.limits.maxComputeWorkGroupCount[0] ||
	    gy > props.limits.maxComputeWorkGroupCount[1] ||
	    gz > props.limits.maxComputeWorkGroupCount[2]) FAIL("image dispatch exceeds device limits", 0);
	barrier();
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, image_pipelines[id].pipeline);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, bytes, push);
	vkCmdDispatch(g.rcb, gx, gy, gz);
	stamp(PK_ROW, 31);
	g.recorded++;
	return 0;
}

/* Copy a skip without a host fence. Both barriers cover execution dependencies
 * (including write-after-read), and make writes visible between compute/transfer. */
int xmx_rec_copy(int source, int target, unsigned long long bytes,
		 unsigned long long source_offset, unsigned long long target_offset)
{
	if (!g.recording) FAIL("not recording", 0);
	if (source < 0 || source >= MAX_RBUF || !rbufs[source].live ||
	    target < 0 || target >= MAX_RBUF || !rbufs[target].live)
		FAIL("copy buffer is not live", 0);
	struct rbuf *a = &rbufs[source], *b = &rbufs[target];
	if (g.cl_active && (g.rec_cl == 1 || !a->b || !b->b)) {
		if (ensure_cl_rec()) return -1;
		int cs = cl_buf_in(source), ct = cl_buf_out(target);
		if (cs < 0 || ct < 0) FAIL("OpenCL copy buffer unavailable", -1);
		if (nr_cl_rec_copy(cs, ct, source_offset, target_offset, bytes) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	if (ensure_vk_rec()) return -1;
	if (!addr_any(source) || !addr_any(target)) FAIL("copy buffer is not live", 0);
	if (!bytes || ((bytes | source_offset | target_offset) & 3) ||
	    source_offset > a->size || bytes > a->size - source_offset ||
	    target_offset > b->size || bytes > b->size - target_offset)
		FAIL("copy range must be aligned and within both buffers", 0);
	if (source == target && source_offset < target_offset + bytes &&
	    target_offset < source_offset + bytes) FAIL("overlapping copy", 0);
	VkMemoryBarrier before = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
		.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
		.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
	vkCmdPipelineBarrier(g.rcb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, NULL, 0, NULL);
	VkBufferCopy region = { .srcOffset = source_offset, .dstOffset = target_offset, .size = bytes };
	vkCmdCopyBuffer(g.rcb, a->b, b->b, 1, &region);
	VkMemoryBarrier after = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
		.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
				 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
	vkCmdPipelineBarrier(g.rcb, VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 1, &after, 0, NULL, 0, NULL);
	stamp(PK_COPY, 0);
	g.recorded++;
	return 0;
}

/* Suppress or restore the barrier between dispatches. Restoring emits one, closing the
 * independent run. */
int xmx_sync(int on)
{
	if (!g.recording) FAIL("not recording", 0);
	int was = g.syncing;
	g.syncing = on;
	if (on && !was) barrier();
	return 0;
}

/* The QKV epilogue's other operands: K and V targets, the query scale, and the layout
 * the three targets share, (window, head, token, 32). */
struct qkv_targets { int k, v, scale; unsigned tokens, heads; };

static int record_gemm(int a, int b, int c, unsigned M, unsigned N, unsigned K,
		       unsigned batch, unsigned sa, unsigned sb, unsigned sc, unsigned bt,
		       unsigned lda, unsigned ldb, unsigned ldc,
		       unsigned oa, unsigned ob, unsigned oc,
		       int skip, int cosine, const uint32_t *window,
		       const struct qkv_targets *qkv, int half_copy, const uint32_t *window_a,
		       int pooled)
{
	if (!g.recording) FAIL("not recording", 0);
	/* B as E4M3 bytes (xmx_buf_mark_e4m3): bit 0x4000000 of gemm_staged.comp */
	int e4m3_b = b >= 0 && b < MAX_RBUF && rbufs[b].live && rbufs[b].e4m3;
	if (e4m3_b) bt |= 0x4000000u;
	/* B kept by column (xmx_buf_mark_by_column): N x K. Which bit says so is decided below,
	 * once the kernel is known. */
	int column_b = b >= 0 && b < MAX_RBUF && rbufs[b].live && rbufs[b].by_column;
	if (column_b && (bt & 1u)) FAIL("a B kept by column is not transposed again", 0);
	if (column_b && ldb) FAIL("a B kept by column takes no row stride of its own", 0);
	struct push p = { .a = addr_of(a), .b = addr_any(b), .c = addr_of(c),
			  .m = M, .n = N, .k = K, .batch = batch,
			  .sa = sa, .sb = sb, .sc = sc, .flags = bt,
			  .lda = lda, .ldb = ldb, .ldc = ldc };
	if (!p.a || !p.b || !p.c) FAIL("gemm operand is not a live buffer", 0);
	if (skip >= 0) {
		p.d = addr_of(skip); p.residual_cos = addr_of(cosine);
		if (!p.d || !p.residual_cos) FAIL("residual operand is not a live buffer", 0);
	}
	if (window) {
		p.image_h = window[0]; p.image_w = window[1];
		p.window_cols = window[2]; p.window_pad = window[3];
	}
	if (half_copy >= 0 && !(p.d = addr_of(half_copy)))
		FAIL("GEMM half copy is not a live buffer", 0);
	if (window_a) {
		/* A gathered from the image in window order (gemm_staged.comp, 0x400000):
		 * the batch strides have no use with one batch, so they carry the geometry */
		p.sa = window_a[0]; p.sb = window_a[1]; p.sc = window_a[2];
		p.window_pad = window_a[3];
	}
	/* Bit 0x800000 (gemm_staged.comp): block 0's window residual pooled and published in
	 * its own epilogue — `c` takes the published skip as half, and the pool rides in the
	 * slot only the QKV epilogue uses. A block is one window across all its channels. */
	if (bt & 0x800000u) {
		if (!window || N != 32u || (bt & ~0x8e0000u) || pooled < 0
		    || window[0] % 2u || window[1] % 2u || (window[3] >> 16) % 2u
		    || (window[3] & 0xffffu) % 2u)
			FAIL("a pooled window residual needs even geometry, 32 channels, no publish", 0);
		if (!(p.qkv_scale = addr_of(pooled)))
			FAIL("pooled output is not a live buffer", 0);
	}
	if (qkv) {
		/* c is Q; K, V and the scale ride in slots only the residual modes use */
		p.d = addr_of(qkv->k); p.residual_cos = addr_of(qkv->v);
		p.qkv_scale = addr_of(qkv->scale);
		p.image_h = qkv->tokens; p.image_w = qkv->heads;
		if (!p.d || !p.residual_cos || !p.qkv_scale)
			FAIL("QKV epilogue operand is not a live buffer", 0);
	}
	/* Element offsets are folded into the addresses, so a sub-matrix needs no shader
	 * support: A and B are half, and C is float unless the epilogue narrows it. */
	p.a += (uint64_t)oa * 2; p.b += (uint64_t)ob * (e4m3_b ? 1u : 2u);
	p.c += (uint64_t)oc * ((bt & 0x1000u) ? 2 : 4);
	/* The register-tiled kernel keeps a 16x32 block of the output in one subgroup's
	 * registers, which needs both extents to be a whole block; the 8x16 kernel takes
	 * everything else. Slice writes make the N test exact rather than conservative —
	 * a tile past the slice would land in the neighbouring one.
	 *
	 * 16x32 and not larger: a 32x32 block halves the workgroup count again and is
	 * *slower* in a frame, because the shapes here then stop having enough workgroups
	 * to fill the machine. It still wins in isolation, which is why the two disagree.
	 * The environment overrides exist so that trade can be re-measured. */
	/* Operand staging pays only where there is reuse to amortise it. It wins up to
	 * 24 % on a deep-K shape in isolation and loses half as much again on the shallow-K
	 * ones that dominate this graph, where the output write is the cost and there is
	 * nothing to reuse; K >= 128 is where it stops losing. Over a whole frame the two
	 * are indistinguishable — see notes/phase22-staging-and-storage.md.
	 * That was the staged kernel on half its threads, waiting on its loads one at a time.
	 * Given all of them (notes/improve-shared-memory.md, improve-fusions.md) it wins at
	 * every depth it takes: K >= 32 is 1 ms of the 320x320 graph (32.2 -> 31.2) and 4 ms at
	 * 1280x720, the same bytes. What stays tiled is K = 16, the stem. */
	/* A last, partial 64-row block is the staged kernel's own business (its rows past M are
	 * neither read out of bounds nor stored), so with `staged_partial` M need not be whole
	 * blocks. The QKV epilogue was the exception until its store learned to skip them too:
	 * the bottleneck's projection at 96 tokens (a 576x352 network, 1920x1080 at 0.3) ran on
	 * the tiled kernel at 0.255 ms a call. */
	/* A bottleneck of 32 tokens or fewer — 16 at 256x128, 32 at 320x192, network extents
	 * only `min_extent` below 320 reaches — is padded to 32 rows, not 64, and takes a
	 * 32-row build of the same kernel: its GEMMs wait on the K loop, so the pad was half of
	 * every step's work for nothing. Where N is 1024 or less there are 32 blocks or fewer,
	 * and a 64-deep step halves the trips round the loop. Bit-identical — a row's sums are
	 * its own — and 0.7-1.2 ms of a 12-20 ms graph (notes/improve-b.md). */
	int small = g.staged32 && g.rstaged32[0] && M <= 32 && !(bt & 0x400000u)
		    && (M == 32 || g.staged_partial);
	/* A bottleneck of 64 tokens — 320x320, the vendor's minimum — has two GEMMs with
	 * N = 1024 and 32 blocks of 64 rows between eight cores; two 32-row blocks with the
	 * 64-deep step each take them from 184 to 160 us and from 50 to 46 (improve-b.md). */
	if (g.staged32 && g.rstaged32[1] && M == 64 && N <= 1024 && K % 64 == 0 && K >= 1024
	    && !(bt & 0x500000u))
		small = 1;
	int staged = (M % 64 == 0 || small || g.staged_partial)
		     && N % 32 == 0 && K % 32 == 0 && K >= g.staging;
	/* Where plain GEMMs go tiled (`prefer_tiled`, xmx_init), the staged kernel keeps only what
	 * no other one does: the pooled window residual here, the window gather and an E4M3 B
	 * below. */
	if (g.prefer_tiled && !(bt & 0x800000u))
		staged = 0;
	/* the window gather lives in the staged kernel's A loader, at any depth of K */
	if (bt & 0x400000u) {
		if (!window_a || M % 64 || N % 32 || K % 32 || batch > 1 || (bt & 1u))
			FAIL("a window-gathered A needs its geometry, whole blocks and one batch", 0);
		staged = 1;
	}
	/* an E4M3 B is the staged kernel's to read (gemm_staged.comp), whatever M and the depth
	 * of K: its last block may be partial, and no other kernel reads bytes */
	if (e4m3_b && N % 32 == 0 && K % 32 == 0) staged = 1;
	int tiled = M % g.tilem == 0 && N % g.tilen == 0 && K >= g.tiling;
	if ((bt & 0x10000u) && (bt & 0x20000u))
		FAIL("compact head and fused residual are exclusive", 0);
	if (bt & 0x10000u) {
		if (N != 16 || ldc != 4 || (bt & 0x1f00u))
			FAIL("compact head requires N=16, ldc=4 and plain FP32 output", 0);
		staged = tiled = 0;  /* its shared-memory scatter is one 8x16 tile */
	}
	/* A B kept by column: the staged kernel reads it by its packed loads, a column's K
	 * eight to a load, where B is aligned for them (0x8000000); any other kernel, and the
	 * staged one on a B it cannot load so, takes the same bytes as a transposed B (bit 1).
	 * The staged kernel's by-column loader is beside both of its A loaders, so a gathered
	 * or unaligned A does not matter here. */
	if (column_b) {
		if (staged && !(p.b & (e4m3_b ? 7u : 15u)) && !(K & 7u)
		    && (batch <= 1 || !(sb & 7u)))
			bt |= 0x8000000u;
		else
			bt |= 1u;
		p.flags = bt;
	}
	/* The QKV epilogue normalises a head inside one workgroup, so the column block must
	 * be one head exactly: 32 wide, which the staged block always is and the tiled one
	 * is unless XMX_TILE_N moved it. The 8x16 kernel never qualifies. A B kept by column
	 * is the same projection, whichever bit says so. */
	if ((bt & 0x100000u) && !(qkv && (bt & ~(0x440e000u | (column_b ? 0x8000001u : 0u))) == 0x100000u
				  && (staged || (tiled && g.tilen == 32))))
		FAIL("QKV epilogue needs its targets, no other flag, and a 32-column block", 0);
	if ((bt & 0x4000u) && !(bt & 0x400000u))
		FAIL("an A published on the way in is a window-gathered one", 0);
	/* the half copy lives in gemm_resident.comp's plain-store path only */
	if ((bt & 0x200000u) && !(half_copy >= 0 && bt == 0x200000u && !staged))
		FAIL("a GEMM half copy needs its target, no other flag, and the resident kernel", 0);
	if ((bt & 0x800000u) && (!staged || small))
		FAIL("a pooled window residual runs on the 64-row staged kernel", 0);
	small = small && staged;
	/* An E4M3 B is read by the staged kernel's packed loader alone, which needs both operands
	 * aligned, one batch and B not transposed (gemm_staged.comp), and A not gathered unless
	 * constant 12 puts the window gather on those loads. Kept by column its row stride is K. */
	if (e4m3_b && !(staged && g.staged_packed && !(bt & (g.staged_window_packed ? 1u : 0x400001u))
			&& batch <= 1
			&& !(p.a & 15u) && !(p.b & 7u) && !((lda ? lda : K) & 7u)
			&& !((ldb ? ldb : (column_b ? K : N)) & 7u)))
		FAIL("an E4M3 B needs the staged kernel's packed loads: aligned, one batch, "
		     "not transposed", 0);
	int deep = small && N <= 1024 && K % 64 == 0;
	int wide = staged && !small && g.staged_wide && g.rpaths[14]
		   && M >= 128u && N % 64u == 0u && K >= 256u && K % 64u == 0u
		   && (((M + 127u) / 128u) * (N / 64u)) >= 48u
		   && !(bt & 0x800000u) && (!(bt & 0x100000u) || N % 192u == 0u);
	if (wide && !g.rstaged_wide && build_pipeline(g.rpaths[14], g.rpl, &g.rstaged_wide))
		return -1;
	VkPipeline pipeline;
	if (small) {
		if (resident_pipeline(6 + deep, bt, g.rstaged32[deep], &pipeline)) return -1;
	} else if (resident_pipeline(staged ? (wide ? 14 : 2) : (tiled ? 1 : 0), bt,
				     staged ? (wide ? g.rstaged_wide : g.rstaged)
					    : (tiled ? g.rtiled : g.rgemm), &pipeline)) {
		return -1;
	}
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	g.staged32_calls += small;
	g.staged_calls += staged;
	if (staged) {
		unsigned rows = small ? 32u : (wide ? 128u : 64u);
		unsigned cols = wide ? 64u : 32u;
		vkCmdDispatch(g.rcb, N / cols, (M + rows - 1) / rows, batch ? batch : 1);
	} else {
		if (tiled) vkCmdDispatch(g.rcb, N / g.tilen, M / g.tilem, batch ? batch : 1);
		else       vkCmdDispatch(g.rcb, (N + 15) / 16, (M + 7) / 8, batch ? batch : 1);
	}
	barrier();
	stamp(staged ? PK_STAGED : (tiled ? PK_TILED : PK_GEMM), bt);
	g.recorded++;
	return 0;
}

int xmx_rec_gemm(int a, int b, int c, unsigned M, unsigned N, unsigned K, unsigned batch,
		 unsigned sa, unsigned sb, unsigned sc, unsigned bt,
		 unsigned lda, unsigned ldb, unsigned ldc,
		 unsigned oa, unsigned ob, unsigned oc)
{
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("not recording", 0);
		if (ensure_cl_rec()) return -1;
		int e4 = 0;
		int ca = cl_buf_in(a), cb = cl_weight_of(b, K, N, &e4), cc = cl_buf_out(c);
		if (ca < 0 || cb < 0 || cc < 0) FAIL("OpenCL GEMM buffer unavailable", -1);
		if (nr_cl_rec_gemm(ca, cb, cc, e4, M, N, K, batch, sa, sb, sc, bt,
				   lda, ldb, ldc, oa, ob, oc) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	return record_gemm(a, b, c, M, N, K, batch, sa, sb, sc, bt,
			   lda, ldb, ldc, oa, ob, oc, -1, -1, NULL, NULL, -1, NULL, -1);
}

/* A dense projection whose epilogue adds `skip * cosine` before the publish: the
 * `branch + skip * per_channel_cosine` of the residual, without writing the float32
 * branch out and reading it back in a pass of its own. Ported from ProjectsCodex's
 * phase38; bit-identical to the two-pass path (`src/gpu/test_gemm_residual.py`).
 * A half skip is the caller's to flag with 0x40000. */
int xmx_rec_gemm_residual(int a, int b, int c, int skip, int cosine,
			  unsigned M, unsigned N, unsigned K, unsigned flags)
{
	if (skip < 0 || cosine < 0) FAIL("invalid residual buffer", 0);
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("not recording", 0);
		if (ensure_cl_rec()) return -1;
		int e4 = 0;
		int ca = cl_buf_in(a), cb = cl_weight_of(b, K, N, &e4), cc = cl_buf_out(c);
		int csk = cl_buf_in(skip), cco = cl_buf_in(cosine);
		if (ca < 0 || cb < 0 || cc < 0 || csk < 0 || cco < 0)
			FAIL("OpenCL residual GEMM buffer unavailable", -1);
		if (nr_cl_rec_gemm_residual(ca, cb, cc, csk, cco, e4, M, N, K, flags) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	return record_gemm(a, b, c, M, N, K, 1, M * K, K * N, M * N,
			   flags | 0x20000u, 0, 0, 0, 0, 0, 0, skip, cosine, NULL, NULL, -1, NULL, -1);
}

/* The same, for a window block's output projection: its rows are in window order,
 * padded, and the result is written straight back into the unpadded image, which is
 * where the residual stream lives. `across` is windows per row, `pad` packs the top
 * and left padding as (top << 16) | left. ProjectsCodex's phase39. */
int xmx_rec_gemm_window_residual(int a, int b, int c, int skip, int cosine,
				 unsigned M, unsigned N, unsigned K, unsigned flags,
				 unsigned height, unsigned width, unsigned across, unsigned pad)
{
	if (skip < 0 || cosine < 0 || !height || !width || !across)
		FAIL("invalid window residual", 0);
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("not recording", 0);
		if (ensure_cl_rec()) return -1;
		int e4 = 0;
		int ca = cl_buf_in(a), cb = cl_weight_of(b, K, N, &e4), cc = cl_buf_out(c);
		int csk = cl_buf_in(skip), cco = cl_buf_in(cosine);
		if (ca < 0 || cb < 0 || cc < 0 || csk < 0 || cco < 0)
			FAIL("OpenCL window residual GEMM buffer unavailable", -1);
		if (nr_cl_rec_gemm_window_residual(ca, cb, cc, csk, cco, e4, M, N, K, flags,
						   height, width, across, pad) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	uint32_t window[] = { height, width, across, pad };
	return record_gemm(a, b, c, M, N, K, 1, M * K, K * N, M * N,
			   flags | 0xa0000u, 0, 0, 0, 0, 0, 0, skip, cosine, window, NULL, -1, NULL, -1);
}

/* The same for block 0, whose output has exactly two readers: the encoder, which pools
 * it 2x2 and publishes the pool, and the last block, which reads it published. Both come
 * out of this epilogue (gemm_staged.comp, 0x800000) — `skip_out` takes every value
 * published, as half, `pooled` the published pool — so the float32 output itself is
 * never stored, nor read back by a pass of its own. */
int xmx_rec_gemm_window_residual_pool(int a, int b, int skip_out, int skip, int cosine,
				      int pooled, unsigned M, unsigned N, unsigned K,
				      unsigned flags, unsigned height, unsigned width,
				      unsigned across, unsigned pad)
{
	if (skip < 0 || cosine < 0 || !height || !width || !across)
		FAIL("invalid window residual", 0);
	uint32_t window[] = { height, width, across, pad };
	return record_gemm(a, b, skip_out, M, N, K, 1, M * K, K * N, M * N,
			   flags | 0x8a0000u, 0, 0, 0, 0, 0, 0, skip, cosine, window, NULL, -1,
			   NULL, pooled);
}

/* The QKV projection with Q and K normalised and V published in its own epilogue
 * (`qkv_epilogue.glsl`), so the float32 projection never goes to memory and the two
 * cosine publishes and the V split that read it back are not recorded at all. `M` rows
 * of `channels` in, (window, head, token, 32) E4M3 halves out, `tokens` per window. */
static int record_gemm_qkv(int a, int weight, int q, int k, int v, int scale,
			   unsigned M, unsigned channels, unsigned heads, unsigned tokens,
			   const uint32_t *window_a, unsigned flags)
{
	if (q < 0 || k < 0 || v < 0 || scale < 0 || !heads || !tokens || channels != heads * 32u
	    || M % tokens)
		FAIL("invalid QKV projection", 0);
	struct qkv_targets targets = { k, v, scale, tokens, heads };
	unsigned N = 3u * channels;
	return record_gemm(a, weight, q, M, N, channels, 1, M * channels, channels * N, M * N,
			   0x100000u | flags, 0, 0, 0, 0, 0, 0, -1, -1, NULL, &targets, -1, window_a, -1);
}

/* `vit`: the ViT's normalisation and query scale (qkv_epilogue.glsl, flag 0x2000). */
int xmx_rec_gemm_qkv(int a, int weight, int q, int k, int v, int scale,
		     unsigned M, unsigned channels, unsigned heads, unsigned tokens, unsigned vit)
{
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("not recording", 0);
		if (ensure_cl_rec()) return -1;
		int e4 = 0;
		int ca = cl_buf_in(a), cw = cl_weight_of(weight, channels, channels * 3u, &e4);
		int cq = cl_buf_out(q), ck = cl_buf_out(k), cv = cl_buf_out(v), cs = cl_buf_in(scale);
		if (ca < 0 || cw < 0 || cq < 0 || ck < 0 || cv < 0 || cs < 0)
			FAIL("OpenCL QKV buffer unavailable", -1);
		if (nr_cl_rec_gemm_qkv(ca, cw, cq, ck, cv, cs, e4, M, channels, heads, tokens, vit) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	return record_gemm_qkv(a, weight, q, k, v, scale, M, channels, heads, tokens, NULL,
			       vit ? 0x2000u : 0u);
}

/* The same, with A gathered from the image — `width` x `height`, `channels` deep, float32
 * or (bit 0 of `image`, 0x8000) half, and with bit 1 (0x4000) published to E4M3 as it
 * is loaded — in the window order of `across` windows a row and `pad` as
 * (top << 16) | left: the partition folded into the projection's own loads. */
int xmx_rec_gemm_qkv_window(int image, int weight, int q, int k, int v, int scale,
			    unsigned M, unsigned channels, unsigned heads, unsigned tokens,
			    unsigned width, unsigned height, unsigned across, unsigned pad,
			    unsigned image_mode)
{
	if (!width || !height || !across || tokens != 64u || image_mode > 3u)
		FAIL("invalid window-gathered QKV projection", 0);
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("not recording", 0);
		if (ensure_cl_rec()) return -1;
		int e4 = 0;
		int ci = cl_buf_in(image), cw = cl_weight_of(weight, channels, channels * 3u, &e4);
		int cq = cl_buf_out(q), ck = cl_buf_out(k), cv = cl_buf_out(v), cs = cl_buf_in(scale);
		if (ci < 0 || cw < 0 || cq < 0 || ck < 0 || cv < 0 || cs < 0)
			FAIL("OpenCL window QKV buffer unavailable", -1);
		if (nr_cl_rec_gemm_qkv_window(ci, cw, cq, ck, cv, cs, e4, M, channels, heads,
					      width, height, across, pad, image_mode) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	uint32_t window_a[] = { width, height, across, pad };
	return record_gemm_qkv(image, weight, q, k, v, scale, M, channels, heads, tokens,
			       window_a, 0x400000u | ((image_mode & 1u) ? 0x8000u : 0u)
			       | ((image_mode & 2u) ? 0x4000u : 0u));
}

/* A plain GEMM whose float32 result is also stored as half into `half_copy`: for a
 * value the graph needs both ways, as a residual and as the next GEMM's operand. */
int xmx_rec_gemm_dual(int a, int b, int c, int half_copy, unsigned M, unsigned N, unsigned K)
{
	if (half_copy < 0) FAIL("invalid GEMM half copy", 0);
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("not recording", 0);
		if (ensure_cl_rec()) return -1;
		int ca = cl_buf_in(a), cb = cl_buf_in(b), cc = cl_buf_out(c), ch = cl_buf_out(half_copy);
		if (ca < 0 || cb < 0 || cc < 0 || ch < 0) FAIL("OpenCL dual GEMM buffer unavailable", -1);
		if (nr_cl_rec_gemm_dual(ca, cb, cc, ch, M, N, K) != 0) FAIL(nr_cl_error(), -1);
		g.recorded += 2;
		return 0;
	}
	return record_gemm(a, b, c, M, N, K, 1, M * K, K * N, M * N,
			   0x200000u, 0, 0, 0, 0, 0, 0, -1, -1, NULL, NULL, half_copy, NULL, -1);
}

static int record_unary(unsigned kind, int a, int b, int c, int d, int second,
			unsigned n, unsigned channels, float p0, unsigned batch,
			unsigned sa, unsigned sb, unsigned sc, unsigned k)
{
	if (!g.recording) FAIL("not recording", 0);
	if (g.cl_active && g.rec_cl != 0) {
		if (ensure_cl_rec()) return -1;
		int ca = cl_buf_in(a), cb = cl_buf_in(b), cc = cl_buf_out(c), cd = cl_buf_in(d);
		int cs = second >= 0 ? cl_buf_out(second) : -1;
		if (ca < 0 || cc < 0 || (second >= 0 && cs < 0))
			FAIL("OpenCL unary buffer unavailable", -1);
		if (nr_cl_rec_unary(kind, ca, cb, cc, cd, cs, n, channels, p0, batch, sa, sb, sc, k) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	struct push p = { .a = addr_of(a), .b = addr_of(b), .c = addr_of(c), .d = addr_of(d),
			  .m = n, .n = channels, .flags = kind, .p0 = p0,
			  .batch = batch, .sa = sa, .sb = sb, .sc = sc, .k = k };
	if (!p.a || !p.c) FAIL("unary operand is not a live buffer", 0);
	/* a pass that writes two outputs finds the second at offset 96, which only the
	 * GEMMs' residual epilogue uses otherwise */
	if (second >= 0 && !(p.residual_cos = addr_of(second)))
		FAIL("second unary output is not a live buffer", 0);
	VkPipeline pipeline;
	if (resident_pipeline(3, kind, g.runary, &pipeline)) return -1;
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	vkCmdDispatch(g.rcb, (n + 255) / 256, 1, 1);
	barrier();
	stamp(PK_UNARY, kind);
	g.recorded++;
	return 0;
}

int xmx_rec_unary(unsigned kind, int a, int b, int c, int d, unsigned n, unsigned channels,
		  float p0, unsigned batch, unsigned sa, unsigned sb, unsigned sc, unsigned k)
{
	return record_unary(kind, a, b, c, d, -1, n, channels, p0, batch, sa, sb, sc, k);
}

int xmx_rec_unary2(unsigned kind, int a, int b, int c, int d, int second, unsigned n,
		   unsigned channels, float p0, unsigned batch, unsigned sa, unsigned sb,
		   unsigned sc, unsigned k)
{
	if (second < 0) FAIL("a two-output pass needs its second output", 0);
	return record_unary(kind, a, b, c, d, second, n, channels, p0, batch, sa, sb, sc, k);
}

/* Row-wise passes: the cosine publish reduces 32 channels through the kernel's own
 * fragment tree, the softmax reduces a window's tokens. One invocation per row. */
int xmx_rec_row(unsigned kind, int a, int b, int c, int d, unsigned rows, unsigned width,
		unsigned heads, unsigned scaled, unsigned stride, float cap)
{
	if (!g.recording) FAIL("not recording", 0);
	struct push p = { .a = addr_of(a), .b = addr_of(b), .c = addr_of(c), .d = addr_of(d),
			  .m = rows, .n = width, .k = scaled, .batch = heads, .flags = kind,
			  .sa = stride, .p0 = cap };
	if (!p.a || !p.c) FAIL("row operand is not a live buffer", 0);
	/* A softmax over rows too wide to stage 32 at a time takes as many whole rows as fit in
	 * the pass's 8 KB of shared memory, `stride + 1` floats apart below the last 32, on the
	 * 256-lane build (attention.comp, softmax_rows); anything wider keeps one row a lane. */
	unsigned row_stride = stride ? stride : width, groups = (rows + 31) / 32;
	int whole = (kind & 0xFFu) == 1u && (row_stride != width || row_stride > 64u)
		    && row_stride + 1u <= 2016u;
	if (whole) {
		unsigned per = 2016u / (row_stride + 1u);
		if (per > 32u) per = 32u;       /* the last 32 floats hold one reciprocal a row */
		groups = (rows + per - 1u) / per;
	}
	VkPipeline pipeline;
	if (whole && g.rrows) {
		if (resident_pipeline(8, kind, g.rrows, &pipeline)) return -1;
	} else if (resident_pipeline(4, kind, g.rrow, &pipeline)) {
		return -1;
	}
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	vkCmdDispatch(g.rcb, groups, 1, 1);
	barrier();
	stamp(PK_ROW, kind);
	g.recorded++;
	return 0;
}

/* Window attention's QK^T, softmax and PV in one dispatch (ProjectsCodex's phase42,
 * `window_attention.comp`): one subgroup takes eight query rows against a window's 64
 * keys, and the scores and probabilities stay in shared memory instead of making two
 * round trips through device buffers. Built on first use, so a graph that keeps the
 * three-pass path never compiles it. The bias pointer rides in the residual epilogue's
 * slot, `residual_cos` at offset 96, which is why that field was appended rather than
 * inserted.
 *
 * `merged` selects the same shader with `MERGED_OUTPUT` specialised on: it also does the
 * head merge's work, publishing E4M3 in (window, token, C) order, so neither the FP32
 * context nor the merge_heads pass that read it back is needed. */
int xmx_window_init(const char *path, unsigned merged)
{
	if (!g.rready) FAIL("resident runtime not initialised", 0);
	if (merged > 1) FAIL("invalid window attention output mode", 0);
	if (g.rwindow[merged]) return 0;
	/* a bool specialization constant is a VkBool32, which is what `merged` already is */
	VkSpecializationMapEntry entry = { .constantID = 0, .offset = 0, .size = sizeof merged };
	VkSpecializationInfo info = { .mapEntryCount = 1, .pMapEntries = &entry,
				      .dataSize = sizeof merged, .pData = &merged };
	return build_pipeline_spec(path, g.rpl, &g.rwindow[merged], &info);
}

int xmx_rec_window_attention(int q, int k, int v, int bias, int out,
			     unsigned batches, unsigned heads, unsigned merged)
{
	if (g.cl_active && g.rec_cl != 0) {
		if (merged > 1 || !g.recording) FAIL("window attention not ready for recording", 0);
		if (!batches || !heads || batches % heads) FAIL("invalid attention batch/head count", 0);
		if (ensure_cl_rec()) return -1;
		int cq = cl_buf_in(q), ck = cl_buf_in(k), cv = cl_buf_in(v), co = cl_buf_out(out);
		int cb = bias >= 0 ? cl_buf_in(bias) : -1;
		if (cq < 0 || ck < 0 || cv < 0 || co < 0 || (bias >= 0 && cb < 0))
			FAIL("OpenCL window attention buffer unavailable", -1);
		if (nr_cl_rec_window_attention(cq, ck, cv, cb, co, batches, heads, merged) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	if (merged > 1 || !g.recording || !g.rwindow[merged])
		FAIL("window attention not ready for recording", 0);
	if (!batches || !heads || batches % heads) FAIL("invalid attention batch/head count", 0);
	struct push p = { .a = addr_of(q), .b = addr_of(k), .c = addr_of(out), .d = addr_of(v),
			  .n = heads, .batch = batches, .flags = bias >= 0,
			  .residual_cos = bias >= 0 ? addr_of(bias) : 0 };
	if (!p.a || !p.b || !p.c || !p.d || (bias >= 0 && !p.residual_cos))
		FAIL("window attention operand is not a live buffer", 0);
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, g.rwindow[merged]);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	/* one 256-lane workgroup a window and head: its eight subgroups share K and V */
	vkCmdDispatch(g.rcb, 1, batches < 65535u ? batches : 65535u,
		      1u + (batches - 1u) / 65535u);
	barrier();
	stamp(PK_ROW, 3);        /* WINDOW_ATTENTION, as window_attention.comp names it */
	g.recorded++;
	return 0;
}

/* A 32-channel block's whole feed-forward in one dispatch (`ffn_fused.comp`): the expand,
 * its gate and publish, the projection and the residual, with the hidden layer kept in
 * shared memory instead of written out as half and read back. One subgroup per 16 rows,
 * on the x axis of the grid, whose limit is 2^31-1 rather than y's 65535. Its profile
 * stamp is the base GEMM family's kind 31, which no plain GEMM's flags can reach. */
static int sibling_spv_path(const char *path, const char *name, char *out, size_t cap)
{
	const char *slash = NULL;
	for (const char *p = path; *p; p++)
		if (*p == '/' || *p == '\\') slash = p;
	size_t dir_len = slash ? (size_t)(slash - path + 1) : 0;
	size_t name_len = strlen(name);
	if (dir_len + name_len + 1 > cap) return -1;
	if (dir_len) memcpy(out, path, dir_len);
	memcpy(out + dir_len, name, name_len + 1);
	return 0;
}

static int probe_window_layout(const char *probe_path)
{
	VkPipeline pipe = VK_NULL_HANDLE;
	VkBuffer buf = VK_NULL_HANDLE;
	VkDeviceMemory mem = VK_NULL_HANDLE;
	VkCommandBuffer cb = VK_NULL_HANDLE;
	VkFence fence = VK_NULL_HANDLE;
	void *mapped = NULL;
	int rc = -1;

	VkBufferCreateInfo bi = {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 16,
		.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT };
	VkResult r = vkCreateBuffer(g.dev, &bi, NULL, &buf);
	if (r) FAIL("window layout probe buffer", r);
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(g.dev, buf, &mr);
	uint32_t mt = memtype(mr.memoryTypeBits,
			      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
	if (mt == UINT32_MAX) { snprintf(g.err, sizeof g.err, "no host-visible memory for layout probe"); goto cleanup; }
	VkMemoryAllocateFlagsInfo fl = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
					 .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
	VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &fl,
				    .allocationSize = mr.size, .memoryTypeIndex = mt };
	if ((r = vkAllocateMemory(g.dev, &ai, NULL, &mem))) { snprintf(g.err, sizeof g.err, "layout probe mem (%d)", (int)r); goto cleanup; }
	if ((r = vkBindBufferMemory(g.dev, buf, mem, 0))) { snprintf(g.err, sizeof g.err, "layout probe bind (%d)", (int)r); goto cleanup; }
	if ((r = vkMapMemory(g.dev, mem, 0, 16, 0, &mapped))) { snprintf(g.err, sizeof g.err, "layout probe map (%d)", (int)r); goto cleanup; }
	memset(mapped, 0, 16);

	if (build_pipeline(probe_path, g.rpl, &pipe)) goto cleanup;

	VkCommandBufferAllocateInfo cba = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
					    .commandPool = g.cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
					    .commandBufferCount = 1 };
	if ((r = vkAllocateCommandBuffers(g.dev, &cba, &cb))) { snprintf(g.err, sizeof g.err, "layout probe cb (%d)", (int)r); goto cleanup; }
	VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	if ((r = vkCreateFence(g.dev, &fi, NULL, &fence))) { snprintf(g.err, sizeof g.err, "layout probe fence (%d)", (int)r); goto cleanup; }

	VkBufferDeviceAddressInfo bda = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf };
	struct push p = { .a = (uint64_t)vkGetBufferDeviceAddress(g.dev, &bda) };

	VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
					 .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	if ((r = vkBeginCommandBuffer(cb, &cbi))) { snprintf(g.err, sizeof g.err, "layout probe begin (%d)", (int)r); goto cleanup; }
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
	vkCmdPushConstants(cb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	vkCmdDispatch(cb, 1, 1, 1);
	if ((r = vkEndCommandBuffer(cb))) { snprintf(g.err, sizeof g.err, "layout probe end (%d)", (int)r); goto cleanup; }

	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
	if ((r = vkQueueSubmit(g.q, 1, &si, fence))) { snprintf(g.err, sizeof g.err, "layout probe submit (%d)", (int)r); goto cleanup; }
	if ((r = vkWaitForFences(g.dev, 1, &fence, VK_TRUE, 10ull * 1000000000ull))) {
		if (r == VK_ERROR_DEVICE_LOST) g.lost = 1;
		snprintf(g.err, sizeof g.err, "layout probe wait (%d)", (int)r);
		goto cleanup;
	}

	const uint32_t *out = (const uint32_t *)mapped;
	g.window_probed = 1;
	g.window_layout_ok = (out[0] == 1u && out[1] == 32u) ? 1 : 0;
	rc = 0;

cleanup:
	if (fence) vkDestroyFence(g.dev, fence, NULL);
	if (cb) vkFreeCommandBuffers(g.dev, g.cpool, 1, &cb);
	if (pipe) vkDestroyPipeline(g.dev, pipe, NULL);
	if (mapped) vkUnmapMemory(g.dev, mem);
	if (buf) vkDestroyBuffer(g.dev, buf, NULL);
	if (mem) vkFreeMemory(g.dev, mem, NULL);
	return rc;
}

static int ensure_window_layout_probed(const char *sibling_path, int explicit_in_regs,
				       const char *err_pin, const char *err_spv)
{
	char probe_buf[1024];
	if (explicit_in_regs == 0 || g.window_probed) return 0;
	if (explicit_in_regs < 0 && g.driver != VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS) {
		g.window_probed = 1;   /* not asked for, and off by default on this driver: no probe */
		g.window_layout_ok = 0;
		return 0;
	}
	if (!(g.pin32 & 1)) {
		if (explicit_in_regs == 1) FAIL(err_pin, 0);
		g.window_probed = 1;
		g.window_layout_ok = 0;
		return 0;
	}
	if (!sibling_spv_path(sibling_path, "window_layout_probe.spv", probe_buf, sizeof probe_buf)) {
		FILE *pf = fopen(probe_buf, "rb");
		if (pf) {
			fclose(pf);
			if (probe_window_layout(probe_buf) != 0) {
				if (explicit_in_regs == 1) return -1;
				g.window_probed = 1;
				g.window_layout_ok = 0;
			}
		} else {
			if (explicit_in_regs == 1) FAIL(err_spv, 0);
			g.window_probed = 1;
			g.window_layout_ok = 0;
		}
	}
	return 0;
}

static int resolve_window_in_regs(const char *path, const char *who)
{
	int explicit_in_regs = g.window_in_regs;
	char msg_pin[128], msg_spv[160];
	snprintf(msg_pin, sizeof msg_pin, "XMX_WINDOW_IN_REGS=1 requires subgroupSizeControl for 32 lanes");
	snprintf(msg_spv, sizeof msg_spv, "XMX_WINDOW_IN_REGS=1 requires window_layout_probe.spv beside %s", who);
	if (ensure_window_layout_probed(path, explicit_in_regs, msg_pin, msg_spv))
		return -1;
	if (explicit_in_regs < 0)
		g.window_in_regs = (g.driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS && (g.pin32 & 1)
			   && g.window_layout_ok) ? 1 : 0;
	else if (explicit_in_regs == 1 && !((g.pin32 & 1) && g.window_layout_ok))
		FAIL("XMX_WINDOW_IN_REGS=1 failed the driver fragment layout probe", 0);
	return 0;
}

static int resolve_window_b16(const char *path, const char *b16_name, const char *env_name,
			      char *buf, size_t buf_size, const char **out)
{
	const char *env_spv = getenv(env_name);
	*out = path;
	if (g.window_bits16 != 0 && !(env_spv && *env_spv)
	    && !sibling_spv_path(path, b16_name, buf, buf_size)) {
		FILE *bf = fopen(buf, "rb");
		if (bf) {
			fclose(bf);
			g.window_bits16 = 1;
			*out = buf;
			return 0;
		} else if (g.window_bits16 == 1) {
			FAIL("XMX_WINDOW_BITS16=1 requested, but _b16 shader was not found", 0);
		} else {
			g.window_bits16 = 0;
		}
	} else if (g.window_bits16 < 0 && !(env_spv && *env_spv)) {
		g.window_bits16 = 0;
	}
	return 0;
}

int xmx_window_block_init(const char *path)
{
	if (!g.rready) FAIL("resident runtime not initialised", 0);
	if (g.rblock) return 0;
	char b16_buf[1024];
	if (resolve_window_in_regs(path, "window_block.spv"))
		return -1;
	if (g.window_slm_mode < 0)
		g.window_slm_mode = g.window_in_regs ? 2 : 0;
	if (g.window_slm_mode > 0 && !g.window_in_regs)
		FAIL("XMX_WINDOW_SLM_MODE > 0 requires XMX_WINDOW_IN_REGS=1", 0);

	const char *chosen = NULL;
	if (resolve_window_b16(path, "window_block_b16.spv", "XMX_WINDOW_BLOCK_SPV",
			       b16_buf, sizeof b16_buf, &chosen))
		return -1;

	free(g.rpaths[10]);
	if (!(g.rpaths[10] = strdup(chosen))) FAIL("pipeline path allocation", 0);
	return build_pipeline(chosen, g.rpl, &g.rblock);
}

/* A 32-channel window block's attention half, one 8x8 window a workgroup
 * (window_block.comp): the QKV projection gathering its rows from `image`, window
 * attention, and the output projection with the residual into `target`. `image` is also
 * the residual's skip, as it is in the graph. */
int xmx_rec_window_block(int image, int qkv, int projection, int target, int bias,
			 int cosine, int scale, int pooled, unsigned windows, unsigned height,
			 unsigned width, unsigned across, unsigned pad, unsigned flags)
{
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("window block not ready for recording", 0);
		if (ensure_cl_rec()) return -1;
		int ci = cl_buf_in(image), cq = cl_buf_in(qkv), cp = cl_buf_in(projection);
		int ct = cl_buf_out(target), cb = cl_buf_in(bias), cc = cl_buf_in(cosine);
		int cs = cl_buf_in(scale);
		int cpl = pooled >= 0 ? ((flags & 0x800000u) ? cl_buf_out(pooled) : cl_buf_in(pooled)) : -1;
		if (ci < 0 || cq < 0 || cp < 0 || ct < 0 || cb < 0 || cc < 0 || cs < 0 ||
		    ((flags & 0x1800000u) && cpl < 0))
			FAIL("OpenCL window block buffer unavailable", -1);
		if (nr_cl_rec_window_block(ci, cq, cp, ct, cb, cc, cs, cpl,
					   windows, height, width, across, pad, flags) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	if (!g.recording || !g.rblock) FAIL("window block not ready for recording", 0);
	if (!windows || !height || !width || !across || windows % across)
		FAIL("invalid window block geometry", 0);
	if (flags & ~0x3809f00u)
		FAIL("the window block takes a publish, a half target, a half image, a pool or a head", 0);
	if ((flags & 0x2000000u) && !(flags & 0x1000000u))
		FAIL("all sixteen head columns without the head", 0);
	/* the head (0x1000000) is block 70's: `pooled` carries the head's weights, and the
	 * target is the compact head, four float32 columns a pixel */
	if ((flags & 0x1000000u) && (pooled < 0 || (flags & 0x801f00u)))
		FAIL("a window block with the head needs its weights, no publish and no pool", 0);
	/* the pool (0x800000) is block 0's: the target takes the published skip as half */
	if ((flags & 0x800000u) && (pooled < 0 || (flags & 0x1f00u) || height % 2u || width % 2u
				    || (pad >> 16) % 2u || (pad & 0xffffu) % 2u))
		FAIL("a pooled window block needs its pool, no publish, even extents and pads", 0);
	int col_w = check_fused_weights_by_column(qkv, projection,
			"window block weights must share layout",
			"window block does not take E4M3 weights");
	if (col_w < 0) return -1;
	if (col_w) flags |= 0x8000000u;
	struct push p = { .a = addr_of(image), .b = addr_any(qkv), .c = addr_of(target),
			  .d = addr_of(bias), .m = windows, .n = 32u, .k = 32u, .batch = 1u,
			  .flags = flags, .residual_cos = addr_of(cosine), .image_h = height,
			  .image_w = width, .window_cols = across, .window_pad = pad,
			  .qkv_scale = addr_of(scale) };
	/* the shader reads p0-p1 and p2-p3 as 64-bit addresses: the output projection and
	 * the pool */
	uint64_t weights = addr_any(projection), pool = pooled >= 0 ? addr_of(pooled) : 0;
	memcpy(&p.p0, &weights, sizeof weights);
	memcpy(&p.p2, &pool, sizeof pool);
	if (!p.a || !p.b || !p.c || !p.d || !weights || !p.residual_cos || !p.qkv_scale
	    || ((flags & 0x1800000u) && !pool))
		FAIL("window block operand is not a live buffer", 0);
	VkPipeline pipeline;
	if (resident_pipeline(10, flags, g.rblock, &pipeline)) return -1;
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	vkCmdDispatch(g.rcb, windows < 65535u ? windows : 65535u, (windows + 65534u) / 65535u, 1);
	barrier();
	stamp(PK_ROW, 4);        /* WINDOW_BLOCK, as window_block.comp names it */
	g.recorded++;
	return 0;
}

int xmx_window_block_wide_init(const char *path64, const char *path128)
{
	if (!g.rready) FAIL("resident runtime not initialised", 0);
	if (resolve_window_in_regs(path64, "window_block64.spv"))
		return -1;
	if (g.window_in_regs <= 0) return 0;
	const char *paths[2] = { path64, path128 };
	const char *b16_names[2] = { "window_block64_b16.spv", "window_block128_b16.spv" };
	const char *env_names[2] = { "XMX_WINDOW_BLOCK64_SPV", "XMX_WINDOW_BLOCK128_SPV" };
	char b16_buf[2][1024];
	for (unsigned i = 0; i < 2; i++) {
		if (g.rblock_wide[i]) continue;
		const char *chosen = NULL;
		if (resolve_window_b16(paths[i], b16_names[i], env_names[i],
				       b16_buf[i], sizeof b16_buf[i], &chosen))
			return -1;
		free(g.rpaths[12 + i]);
		if (!(g.rpaths[12 + i] = strdup(chosen))) FAIL("pipeline path allocation", 0);
		if (build_pipeline(chosen, g.rpl, &g.rblock_wide[i])) return -1;
	}
	return 0;
}

int xmx_window_block_wide_ok(void)
{
	if (g.cl_active) return 0;
	return (g.window_in_regs > 0 && g.rblock_wide[0] && g.rblock_wide[1]) ? 1 : 0;
}

int xmx_rec_window_block_wide(int image, int qkv, int projection, int target, int bias,
			      int cosine, int scale, unsigned heads, unsigned windows,
			      unsigned height, unsigned width, unsigned across, unsigned pad,
			      unsigned flags)
{
	if (heads != 2u && heads != 4u) FAIL("wide window block takes 2 or 4 heads", 0);
	unsigned slot = heads == 2u ? 0u : 1u;
	if (!g.recording || !g.rblock_wide[slot] || g.window_in_regs <= 0)
		FAIL("wide window block not ready for recording", 0);
	if (!windows || !height || !width || !across || windows % across)
		FAIL("invalid wide window block geometry", 0);
	if (flags & ~0xdf00u)
		FAIL("wide window block takes publish, narrow, publish_image or image_half", 0);
	int col_w = check_fused_weights_by_column(qkv, projection,
			"window block weights must share layout",
			"window block does not take E4M3 weights");
	if (col_w < 0) return -1;
	if (col_w) flags |= 0x8000000u;
	unsigned channels = heads * 32u;
	struct push p = { .a = addr_of(image), .b = addr_any(qkv), .c = addr_of(target),
			  .d = addr_of(bias), .m = windows, .n = channels, .k = channels,
			  .batch = 1u, .flags = flags, .residual_cos = addr_of(cosine),
			  .image_h = height, .image_w = width, .window_cols = across,
			  .window_pad = pad, .qkv_scale = addr_of(scale) };
	uint64_t weights = addr_any(projection);
	memcpy(&p.p0, &weights, sizeof weights);
	if (!p.a || !p.b || !p.c || !p.d || !weights || !p.residual_cos || !p.qkv_scale)
		FAIL("wide window block operand is not a live buffer", 0);
	VkPipeline pipeline;
	if (resident_pipeline(12u + slot, flags, g.rblock_wide[slot], &pipeline)) return -1;
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	vkCmdDispatch(g.rcb, windows < 65535u ? windows : 65535u, (windows + 65534u) / 65535u, 1);
	barrier();
	stamp(PK_ROW, 4);
	g.recorded++;
	return 0;
}

int xmx_global_attention_init(const char *path)
{
	if (!g.rready) FAIL("resident runtime not initialised", 0);
	if (g.rglobal) return 0;
	free(g.rpaths[11]);
	if (!(g.rpaths[11] = strdup(path))) FAIL("pipeline path allocation", 0);
	return build_pipeline(path, g.rpl, &g.rglobal);
}

/* A bottleneck block's attention in one pass (global_attention.comp): Q, K and V as the
 * QKV epilogue leaves them, (heads, rows, 32) half, into the merged (rows, heads * 32)
 * half — what QK^T, the ViT's softmax over `tokens` of `rows` columns, PV and the scaled
 * merge_heads write. The rows reach no further than the tokens' last 64-block. */
int xmx_rec_global_attention(int q, int k, int v, int merged, unsigned rows,
			     unsigned tokens, unsigned heads)
{
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("global attention not ready for recording", 0);
		if (ensure_cl_rec()) return -1;
		int cq = cl_buf_in(q), ck = cl_buf_in(k), cv = cl_buf_in(v), cm = cl_buf_out(merged);
		if (cq < 0 || ck < 0 || cv < 0 || cm < 0)
			FAIL("OpenCL global attention buffer unavailable", -1);
		if (nr_cl_rec_global_attention(cq, ck, cv, cm, rows, tokens, heads) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	if (!g.recording || !g.rglobal) FAIL("global attention not ready for recording", 0);
	if (!rows || rows % 16u || !tokens || tokens > rows || !heads
	    || (rows + 63u) / 64u != (tokens + 63u) / 64u)
		FAIL("global attention needs rows a multiple of 16 within the tokens' 64-block", 0);
	struct push p = { .a = addr_of(q), .b = addr_of(k), .c = addr_of(merged), .d = addr_of(v),
			  .m = rows, .n = tokens, .batch = heads };
	if (!p.a || !p.b || !p.c || !p.d) FAIL("global attention operand is not a live buffer", 0);
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, g.rglobal);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	vkCmdDispatch(g.rcb, (rows + 63u) / 64u, heads, 1);
	barrier();
	stamp(PK_ROW, 5);        /* GLOBAL_ATTENTION, as global_attention.comp names it */
	g.recorded++;
	return 0;
}

int xmx_ffn_init(const char *path)
{
	if (!g.rready) FAIL("resident runtime not initialised", 0);
	if (g.cl_active) { g.ffn_in_regs = 1; g.ffn_direct_epi = 1; return 0; }
	if (g.rffn) return 0;
	int explicit_in_regs = g.ffn_in_regs;
	if (ensure_window_layout_probed(path, explicit_in_regs,
					"XMX_FFN_IN_REGS=1 requires subgroupSizeControl for 32 lanes",
					"XMX_FFN_IN_REGS=1 requires window_layout_probe.spv beside ffn_fused.spv"))
		return -1;
	if (explicit_in_regs < 0)
		g.ffn_in_regs = (g.driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS && (g.pin32 & 1)
			      && g.window_layout_ok) ? 1 : 0;
	else if (explicit_in_regs == 1 && !((g.pin32 & 1) && g.window_layout_ok))
		FAIL("XMX_FFN_IN_REGS=1 failed the driver fragment layout probe", 0);
	free(g.rpaths[5]);
	if (!(g.rpaths[5] = strdup(path))) FAIL("pipeline path allocation", 0);
	return build_pipeline(path, g.rpl, &g.rffn);
}

int xmx_rec_ffn(int a, int expand, int projection, int out, int skip, int cosine,
		unsigned M, unsigned cin, unsigned hidden, unsigned groups, unsigned flags)
{
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("fused feed-forward not ready for recording", 0);
		if (ensure_cl_rec()) return -1;
		int ca = cl_buf_in(a), ce = cl_buf_in(expand), cp = cl_buf_in(projection), co = cl_buf_out(out);
		int csk = skip >= 0 ? cl_buf_in(skip) : -1, cco = cosine >= 0 ? cl_buf_in(cosine) : -1;
		if (ca < 0 || ce < 0 || cp < 0 || co < 0 || (skip >= 0 && (csk < 0 || cco < 0)))
			FAIL("OpenCL fused FFN buffer unavailable", -1);
		if (nr_cl_rec_ffn(ca, ce, cp, co, csk, cco, M, cin, hidden, groups, flags) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	if (!g.recording || !g.rffn) FAIL("fused feed-forward not ready for recording", 0);
	if (!cin || cin % 16u || !hidden || hidden % 32u || !M || M % 16u || !groups)
		FAIL("fused feed-forward needs channels a multiple of 16, hidden of 32, 16-row blocks", 0);
	if (flags & ~0x41f00u)
		FAIL("fused feed-forward takes an epilogue, a half output and a half skip only", 0);
	/* The residual reads its skip in the output's own layout, which is only the dense
	 * one when there is a single group of 32 channels. */
	int residual = skip >= 0 || cosine >= 0;
	if (residual && (groups != 1u || cin != 32u || skip < 0 || cosine < 0))
		FAIL("the fused residual is for one group of 32 channels, with skip and cosine", 0);
	if (!residual && (flags & 0x40000u)) FAIL("a half skip without a residual", 0);
	int col_w = check_fused_weights_by_column(expand, projection,
			"fused feed-forward weights must share layout",
			"fused feed-forward does not take E4M3 weights");
	if (col_w < 0) return -1;
	/* C=32/64 SLM-staged; C=128/256 chunk-staged */
	int branched_opt = hidden == 128u && col_w && g.ffn_in_regs && g.ffn_direct_epi && !residual;
	int staged32 = cin == 32u && hidden == 128u;
	int staged64 = cin == 64u && branched_opt;
	int chunk128 = cin == 128u && branched_opt && g.fused_by_column;
	int chunk256 = cin == 256u && branched_opt && g.fused_by_column;
	struct push p = { .a = addr_of(a), .b = addr_any(expand), .c = addr_of(out),
			  .m = M, .n = cin, .k = hidden, .batch = groups,
			  .sa = cin * hidden, .sb = hidden * 32u,
			  .ldc = groups > 1u ? groups * 32u : 0u,
			  .flags = flags | (residual ? 0x20000u : 0u)
				   | ((staged32 || staged64) ? 0x800000u : 0u)
				   | (staged64 ? 0x400000u : 0u)
				   | (col_w ? 0x8000000u : 0u)
				   | (chunk128 ? 0x10000000u : 0u)
				   | (chunk256 ? 0x20000000u : 0u),
			  .qkv_scale = addr_any(projection) };
	if (residual) { p.d = addr_of(skip); p.residual_cos = addr_of(cosine); }
	if (!p.a || !p.b || !p.c || !p.qkv_scale || (residual && (!p.d || !p.residual_cos)))
		FAIL("fused feed-forward operand is not a live buffer", 0);
	VkPipeline pipeline;
	if (resident_pipeline(5, p.flags, g.rffn, &pipeline)) return -1;
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	/* sixteen subgroups of 16 rows a workgroup; the last one's surplus subgroups return */
	vkCmdDispatch(g.rcb, (M + 255u) / 256u, groups, 1);
	barrier();
	stamp(PK_GEMM, 31);
	g.recorded++;
	return 0;
}

/* Block 70's feed-forward with its input made in the same pass (ffn_fused.comp, flag
 * 0x1000000): `source` is the level above at half the extent (half), `skip` the
 * full-resolution skip (half), `sincos` the merge's sin then cos, `cosine` the feed-
 * forward residual's. What `UPSAMPLE_MERGE` followed by `xmx_rec_ffn` with a float32
 * skip writes, without the merge ever being stored. */
int xmx_rec_ffn_merge(int source, int skip, int sincos, int expand, int projection, int out,
		      int cosine, unsigned height, unsigned width, unsigned source_width,
		      unsigned flags)
{
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("fused feed-forward not ready for recording", 0);
		if (ensure_cl_rec()) return -1;
		int cs = cl_buf_in(source), csk = cl_buf_in(skip), csc = cl_buf_in(sincos);
		int ce = cl_buf_in(expand), cp = cl_buf_in(projection), co = cl_buf_out(out), cco = cl_buf_in(cosine);
		if (cs < 0 || csk < 0 || csc < 0 || ce < 0 || cp < 0 || co < 0 || cco < 0)
			FAIL("OpenCL merged FFN buffer unavailable", -1);
		if (nr_cl_rec_ffn_merge(cs, csk, csc, ce, cp, co, cco, height, width, source_width, flags) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	if (!g.recording || !g.rffn) FAIL("fused feed-forward not ready for recording", 0);
	unsigned M = height * width;
	if (!M || M % 16u || height % 2u || width % 2u || source_width < width / 2u)
		FAIL("the merged feed-forward needs an even extent in 16-row blocks", 0);
	if (flags & ~0x1f00u)
		FAIL("the merged feed-forward takes an epilogue and a half output only", 0);
	int col_w = check_fused_weights_by_column(expand, projection,
			"fused feed-forward weights must share layout",
			"fused feed-forward does not take E4M3 weights");
	if (col_w < 0) return -1;
	struct push p = { .a = addr_of(source), .b = addr_any(expand), .c = addr_of(out),
			  .d = addr_of(skip), .m = M, .n = 32u, .k = 128u, .batch = 1u,
			  .sa = 32u * 128u, .sb = 128u * 32u, .lda = width, .ldb = source_width,
			  .flags = flags | 0x20000u | 0x800000u | 0x1000000u
				   | (col_w ? 0x8000000u : 0u),
			  .residual_cos = addr_of(cosine), .qkv_scale = addr_any(projection) };
	/* the shader reads p0 and p1 as one 64-bit address, the merge's sin-cos table */
	uint64_t table = addr_of(sincos);
	memcpy(&p.p0, &table, sizeof table);
	if (!p.a || !p.b || !p.c || !p.d || !table || !p.residual_cos || !p.qkv_scale)
		FAIL("merged feed-forward operand is not a live buffer", 0);
	VkPipeline pipeline;
	if (resident_pipeline(5, p.flags, g.rffn, &pipeline)) return -1;
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	vkCmdDispatch(g.rcb, (M + 255u) / 256u, 1, 1);
	barrier();
	stamp(PK_GEMM, 31);
	g.recorded++;
	return 0;
}

/* Block 0's feed-forward with its input made in the same pass (ffn_fused.comp, flag
 * 0x2000000): the stem, `features` (half, rows x 16) times `adapter` (16 x 32), which
 * `xmx_rec_gemm_dual` wrote as float32 and half for this pass to read back. */
int xmx_rec_ffn_stem(int features, int adapter, int expand, int projection, int out,
		     int cosine, unsigned M, unsigned flags)
{
	if (g.cl_active && g.rec_cl != 0) {
		if (!g.recording) FAIL("fused feed-forward not ready for recording", 0);
		if (ensure_cl_rec()) return -1;
		int cf = cl_buf_in(features), cad = cl_buf_in(adapter), ce = cl_buf_in(expand);
		int cp = cl_buf_in(projection), co = cl_buf_out(out), cco = cl_buf_in(cosine);
		if (cf < 0 || cad < 0 || ce < 0 || cp < 0 || co < 0 || cco < 0)
			FAIL("OpenCL stem FFN buffer unavailable", -1);
		if (nr_cl_rec_ffn_stem(cf, cad, ce, cp, co, cco, M, flags) != 0)
			FAIL(nr_cl_error(), -1);
		g.recorded++;
		return 0;
	}
	if (!g.recording || !g.rffn) FAIL("fused feed-forward not ready for recording", 0);
	if (!M || M % 16u) FAIL("the stem feed-forward needs 16-row blocks", 0);
	if (flags & ~0x1f00u)
		FAIL("the stem feed-forward takes an epilogue and a half output only", 0);
	int col_w = check_fused_weights_by_column(expand, projection,
			"fused feed-forward weights must share layout",
			"fused feed-forward does not take E4M3 weights");
	if (col_w < 0) return -1;
	struct push p = { .a = addr_of(features), .b = addr_any(expand), .c = addr_of(out),
			  .m = M, .n = 32u, .k = 128u, .batch = 1u,
			  .sa = 32u * 128u, .sb = 128u * 32u,
			  .flags = flags | 0x20000u | 0x800000u | 0x2000000u
				   | (col_w ? 0x8000000u : 0u),
			  .residual_cos = addr_of(cosine), .qkv_scale = addr_any(projection) };
	/* the shader reads p0 and p1 as one 64-bit address, the adapter */
	uint64_t weights = addr_of(adapter);
	memcpy(&p.p0, &weights, sizeof weights);
	if (!p.a || !p.b || !p.c || !weights || !p.residual_cos || !p.qkv_scale)
		FAIL("stem feed-forward operand is not a live buffer", 0);
	VkPipeline pipeline;
	if (resident_pipeline(5, p.flags, g.rffn, &pipeline)) return -1;
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	vkCmdDispatch(g.rcb, (M + 255u) / 256u, 1, 1);
	barrier();
	stamp(PK_GEMM, 31);
	g.recorded++;
	return 0;
}

/* The temporal path's five-tap reprojection: one invocation per pixel. */
int xmx_rec_history(int history, int motion, int out, unsigned pixels, unsigned channels,
		    unsigned height, unsigned width, unsigned absolute)
{
	if (!g.recording) FAIL("not recording", 0);
	if (ensure_vk_rec()) return -1;
	struct push p = { .a = addr_of(history), .b = addr_of(motion), .c = addr_of(out),
			  .m = pixels, .n = channels, .k = height, .batch = width,
			  .flags = absolute };
	if (!p.a || !p.b || !p.c) FAIL("history operand is not a live buffer", 0);
	vkCmdBindPipeline(g.rcb, VK_PIPELINE_BIND_POINT_COMPUTE, g.rhistory);
	vkCmdPushConstants(g.rcb, g.rpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
	vkCmdDispatch(g.rcb, (pixels + 63) / 64, 1, 1);
	barrier();
	stamp(PK_HISTORY, absolute & 1u);
	g.recorded++;
	return 0;
}

/* Read the timestamps back and add each pass to its kind's running total. Called only
 * once the fence has signalled, so every query is available; WAIT is passed anyway
 * because a driver may still report a query as not-ready immediately after. */
static void collect(unsigned stamps, const unsigned char *kinds)
{
	if (!g.prof || !g.qpool || stamps < 2) return;
	static uint64_t ticks[MAX_STAMPS];
	if (vkGetQueryPoolResults(g.dev, g.qpool, 0, stamps, sizeof ticks[0] * stamps, ticks,
				  sizeof ticks[0],
				  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)
		return;
	for (unsigned i = 1; i < stamps; i++) {
		/* a wrapped counter is not a duration; -1 keeps the order for the caller */
		double ms = ticks[i] < ticks[i - 1] ? -1.0
			  : (double)(ticks[i] - ticks[i - 1]) * g.ts_period * 1e-6;
		if (prof_each_n < MAX_STAMPS) {
			prof_each_kind[prof_each_n] = kinds[i];
			prof_each[prof_each_n++] = ms;
		}
		if (ms < 0) continue;
		prof_ms[kinds[i]] += ms;
		prof_hits[kinds[i]]++;
	}
}

static int submit_commands(VkCommandBuffer commands, int passes)
{
	if (g.lost) FAIL("resident device unavailable", VK_ERROR_DEVICE_LOST);
	VkResult r = vkResetFences(g.dev, 1, &g.rfence);
	if (r) FAIL("reset resident fence", r);
	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
			    .pCommandBuffers = &commands };
	if ((r = vkQueueSubmit(g.q, 1, &si, g.rfence))) FAIL("resident submit", r);
	g.resident_pending = 1;
	if ((r = vkWaitForFences(g.dev, 1, &g.rfence, VK_TRUE, 60ull * 1000000000ull))) {
		g.lost = 1;
		FAIL("resident fence wait", r);
	}
	g.resident_pending = 0;
	cl_mark_all_shadows_dirty();
	return passes;
}

int xmx_submit(void)
{
	if (!g.recording) FAIL("not recording", 0);
	g.recording = 0;
	if (g.rec_cl == 1) {
		g.rec_cl = 0;
		vkResetCommandBuffer(g.rcb, 0);
		if (cl_sync_id_list_in(g.rec_sh_in, g.rec_n_sh_in)) { rec_shadows_clear(); return -1; }
		int passes = 0;
		if (nr_cl_submit(&passes) < 0) { rec_shadows_clear(); FAIL(nr_cl_error(), -1); }
		if (cl_sync_id_list_out(g.rec_sh_out, g.rec_n_sh_out)) { rec_shadows_clear(); return -1; }
		rec_shadows_clear();
		return passes;
	}
	rec_shadows_clear();
	g.rec_cl = 0;
	VkResult r = vkEndCommandBuffer(g.rcb);
	if (r) FAIL("end resident recording", r);
	int passes = submit_commands(g.rcb, g.recorded);
	if (passes >= 0) collect(g.prof_n, stamp_kind);
	return passes;
}

/* A graph owns its command buffer; later recording (including temporal history)
 * uses a different one. Callers keep referenced buffers alive until graph_destroy. */
int xmx_graph_capture(void)
{
	if (!g.recording) FAIL("not recording", 0);
	int id;
	for (id = 0; id < MAX_GRAPHS && (graphs[id].commands || graphs[id].cl_id_plus1); id++);
	if (id == MAX_GRAPHS) FAIL("out of graph slots", 0);
	if (g.rec_cl == 1) {
		int passes = 0;
		int cid = nr_cl_graph_capture(&passes);
		g.recording = 0;
		g.rec_cl = 0;
		vkResetCommandBuffer(g.rcb, 0);
		if (cid < 0) FAIL(nr_cl_error(), -1);
		graphs[id].commands = VK_NULL_HANDLE;
		graphs[id].cl_id_plus1 = cid + 1;
		graphs[id].passes = passes;
		graphs[id].stamps = 0;
		free(graphs[id].kinds);
		graphs[id].kinds = NULL;
		free(graphs[id].sh_in); free(graphs[id].sh_out);
		graphs[id].sh_in = graphs[id].sh_out = NULL;
		graphs[id].n_sh_in = g.rec_n_sh_in;
		graphs[id].n_sh_out = g.rec_n_sh_out;
		if (g.rec_n_sh_in > 0 && (graphs[id].sh_in = malloc((size_t)g.rec_n_sh_in * sizeof(int))))
			memcpy(graphs[id].sh_in, g.rec_sh_in, (size_t)g.rec_n_sh_in * sizeof(int));
		if (g.rec_n_sh_out > 0 && (graphs[id].sh_out = malloc((size_t)g.rec_n_sh_out * sizeof(int))))
			memcpy(graphs[id].sh_out, g.rec_sh_out, (size_t)g.rec_n_sh_out * sizeof(int));
		rec_shadows_clear();
		return id;
	}
	rec_shadows_clear();
	g.rec_cl = 0;
	VkCommandBuffer replacement;
	VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = g.cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
	VkResult r = vkAllocateCommandBuffers(g.dev, &ai, &replacement);
	if (r) FAIL("graph command buffer", r);
	r = vkEndCommandBuffer(g.rcb);
	if (r) { vkFreeCommandBuffers(g.dev, g.cpool, 1, &replacement); FAIL("end graph recording", r); }
	graphs[id].commands = g.rcb;
	graphs[id].cl_id_plus1 = 0;
	graphs[id].passes = g.recorded;
	graphs[id].stamps = g.prof_n;
	free(graphs[id].kinds);
	graphs[id].kinds = NULL;
	if (g.prof_n) {
		graphs[id].kinds = malloc(g.prof_n);
		if (graphs[id].kinds) memcpy(graphs[id].kinds, stamp_kind, g.prof_n);
		else graphs[id].stamps = 0;
	}
	g.rcb = replacement;
	g.recording = 0;
	return id;
}

int xmx_graph_run(int id)
{
	if (g.recording) FAIL("cannot replay during recording", 0);
	if (id < 0 || id >= MAX_GRAPHS || (!graphs[id].commands && !graphs[id].cl_id_plus1))
		FAIL("graph is not live", 0);
	if (graphs[id].cl_id_plus1 > 0) {
		if (cl_sync_id_list_in(graphs[id].sh_in, graphs[id].n_sh_in)) return -1;
		int passes = nr_cl_graph_run(graphs[id].cl_id_plus1 - 1);
		if (passes < 0) FAIL(nr_cl_error(), -1);
		if (cl_sync_id_list_out(graphs[id].sh_out, graphs[id].n_sh_out)) return -1;
		return passes;
	}
	int passes = submit_commands(graphs[id].commands, graphs[id].passes);
	if (passes >= 0 && graphs[id].kinds) collect(graphs[id].stamps, graphs[id].kinds);
	return passes;
}

/* Turn GPU-side profiling on or off.
 *
 * Off by default and free when off: `stamp()` returns on the first test. On, every
 * recorded pass gains one timestamp query, which is a command-buffer write and not a
 * synchronisation point, so the frame it measures is the frame that would have run.
 *
 * Returns 0, or -1 if the queue family cannot timestamp at all — some do not, and a
 * silent zero would be worse than a refusal.
 */
int xmx_profile(int on)
{
	if (!on) { g.prof = 0; return 0; }
	if (!g.dev) FAIL("profiling needs an initialised device", 0);
	if (!g.qpool) {
		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties(g.pd, &props);
		if (props.limits.timestampPeriod == 0.0f)
			FAIL("this device does not support timestamps", 0);
		uint32_t families = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(g.pd, &families, NULL);
		VkQueueFamilyProperties *qf = malloc(families * sizeof *qf);
		if (!qf) FAIL("queue family properties", 0);
		vkGetPhysicalDeviceQueueFamilyProperties(g.pd, &families, qf);
		uint32_t bits = g.qi < families ? qf[g.qi].timestampValidBits : 0;
		free(qf);
		if (!bits) FAIL("this queue family cannot write timestamps", 0);
		g.ts_period = props.limits.timestampPeriod;
		VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
					     .queryType = VK_QUERY_TYPE_TIMESTAMP,
					     .queryCount = MAX_STAMPS };
		VkResult r = vkCreateQueryPool(g.dev, &qi, NULL, &g.qpool);
		if (r) FAIL("timestamp query pool", r);
	}
	g.prof = 1;
	return 0;
}

void xmx_profile_reset(void)
{
	memset(prof_ms, 0, sizeof prof_ms);
	memset(prof_hits, 0, sizeof prof_hits);
	prof_each_n = 0;
}

/* Milliseconds and pass count for one kind, where a kind is `family * 32 + subkind`.
 * Reading a kind that never ran gives 0, which is the honest answer. */
unsigned xmx_profile_each_count(void) { return prof_each_n; }
double xmx_profile_each_ms(unsigned i) { return i < prof_each_n ? prof_each[i] : -1.0; }
unsigned xmx_profile_each_kind(unsigned i) { return i < prof_each_n ? prof_each_kind[i] : 0u; }

double xmx_profile_ms(unsigned kind)
{
	return kind < PROF_KINDS ? prof_ms[kind] : 0.0;
}

unsigned xmx_profile_count(unsigned kind)
{
	return kind < PROF_KINDS ? prof_hits[kind] : 0u;
}

int xmx_external_available(void) { return g.ready && g.external; }

int xmx_device_ids(void *output)
{
	if (!g.ready || !output) FAIL("device identity unavailable", 0);
	memcpy(output,g.device_uuid,VK_UUID_SIZE);
	memcpy((unsigned char *)output+VK_UUID_SIZE,g.driver_uuid,VK_UUID_SIZE);
	return 0;
}

/* The adapter's LUID, as ID3D12Device::GetAdapterLuid gives it: a D3D12 client is matched by
 * this, since D3D12 knows nothing of Vulkan's UUIDs. */
int xmx_device_luid(void *output)
{
	if (!g.ready || !output) FAIL("device identity unavailable", 0);
	if (!g.luid_valid) FAIL("the device reports no LUID", 0);
	memcpy(output,g.device_luid,VK_LUID_SIZE);
	return 0;
}

#define MAX_EXTERNAL_SEMAPHORES 32
static VkSemaphore external_semaphores[MAX_EXTERNAL_SEMAPHORES];
static unsigned char external_timeline[MAX_EXTERNAL_SEMAPHORES];   /* a D3D12 fence's, waited at a value */
#ifdef _WIN32
static uint64_t external_last_reached[MAX_EXTERNAL_SEMAPHORES];
#endif

#ifdef _WIN32
static VkSemaphore fence_of(int id)
{
	return id>=0 && id<MAX_EXTERNAL_SEMAPHORES && external_timeline[id] ? external_semaphores[id] : VK_NULL_HANDLE;
}

static HANDLE duplicate_gpu_handle(unsigned pid, unsigned long long value)
{
	if(!pid || !value) return NULL;
	HANDLE copy=NULL;
	if(pid==(unsigned)GetCurrentProcessId()) {
		BOOL ok=DuplicateHandle(GetCurrentProcess(),(HANDLE)(uintptr_t)value,GetCurrentProcess(),&copy,
					0,FALSE,DUPLICATE_SAME_ACCESS);
		return ok?copy:NULL;
	}
	HANDLE process=OpenProcess(PROCESS_DUP_HANDLE,FALSE,pid);
	if(!process) return NULL;
	BOOL ok=DuplicateHandle(process,(HANDLE)(uintptr_t)value,GetCurrentProcess(),&copy,
				0,FALSE,DUPLICATE_SAME_ACCESS);
	CloseHandle(process);
	return ok?copy:NULL;
}

/* A dedicated buffer over another process's memory: Vulkan's own export (OPAQUE_WIN32), with
 * the exporter's memory type and allocation size, or a committed D3D12 resource
 * (D3D12_RESOURCE), whose memory type the driver names and whose size it reads itself. */
static int import_buffer(unsigned pid, unsigned long long handle, unsigned long long bytes,
	unsigned long long allocation_size, unsigned memory_type, VkExternalMemoryHandleTypeFlagBits type)
{
	int d3d12=type==VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
	if(!g.rready || !g.external || g.recording) FAIL("GPU import is unavailable while recording",0);
	if(!bytes || bytes>allocation_size || allocation_size>(1ull<<30)) FAIL("invalid GPU import size",0);
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(g.pd,&mp);
	if(!d3d12 && (memory_type>=mp.memoryTypeCount ||
	   !(mp.memoryTypes[memory_type].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))
		FAIL("GPU import is not device-local memory",0);
	int id=-1;
	for(int i=0;i<MAX_RBUF;i++) if(!rbufs[i].live){id=i;break;}
	if(id<0) FAIL("out of GPU import buffer slots",0);
	HANDLE copy=duplicate_gpu_handle(pid,handle);
	if(!copy) FAIL("DuplicateHandle for GPU memory",GetLastError());
	struct rbuf *rb=&rbufs[id];
	VkExternalMemoryBufferCreateInfo external={.sType=VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
		.handleTypes=type};
	VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.pNext=&external,.size=bytes,
		.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT|
		       VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
	VkResult r=vkCreateBuffer(g.dev,&bi,NULL,&rb->b);
	const char *failure="create imported GPU buffer";
	if(r) goto import_failed;
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(g.dev,rb->b,&mr);
	if(d3d12) {
		/* The first device-local type that both the handle and the buffer allow. */
		PFN_vkGetMemoryWin32HandlePropertiesKHR properties=(PFN_vkGetMemoryWin32HandlePropertiesKHR)
			vkGetDeviceProcAddr(g.dev,"vkGetMemoryWin32HandlePropertiesKHR");
		VkMemoryWin32HandlePropertiesKHR hp={.sType=VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
		failure="D3D12 memory properties";
		if(!properties) {r=VK_ERROR_EXTENSION_NOT_PRESENT;goto import_failed;}
		if((r=properties(g.dev,type,copy,&hp))) goto import_failed;
		memory_type=UINT32_MAX;
		for(uint32_t i=0;i<mp.memoryTypeCount && memory_type==UINT32_MAX;i++)
			if((mr.memoryTypeBits&hp.memoryTypeBits&(1u<<i)) &&
			   (mp.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) memory_type=i;
		if(memory_type==UINT32_MAX) {
			failure="no device-local memory type takes the D3D12 buffer";r=VK_ERROR_INVALID_EXTERNAL_HANDLE;
			goto import_failed;
		}
		allocation_size=mr.size;
	} else if(mr.size>allocation_size || !(mr.memoryTypeBits&(1u<<memory_type))) {
		failure="incompatible exported GPU allocation";r=VK_ERROR_INVALID_EXTERNAL_HANDLE;goto import_failed;
	}
	VkMemoryDedicatedAllocateInfo dedicated={.sType=VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,.buffer=rb->b};
	VkImportMemoryWin32HandleInfoKHR imported={.sType=VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
		.pNext=&dedicated,.handleType=type,.handle=copy};
	VkMemoryAllocateFlagsInfo flags={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
		.pNext=&imported,.flags=VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
	VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.pNext=&flags,
		.allocationSize=allocation_size,.memoryTypeIndex=memory_type};
	failure=d3d12?"import D3D12 GPU memory":"import Win32 GPU memory";
	if((r=vkAllocateMemory(g.dev,&ai,NULL,&rb->m))) goto import_failed;
	failure="bind imported GPU memory";
	if((r=vkBindBufferMemory(g.dev,rb->b,rb->m,0))) goto import_failed;
	VkBufferDeviceAddressInfo address={.sType=VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,.buffer=rb->b};
	rb->addr=vkGetBufferDeviceAddress(g.dev,&address);
	if(!rb->addr){failure="imported buffer has no device address";r=VK_ERROR_UNKNOWN;goto import_failed;}
	rb->size=bytes;rb->mapped=0;rb->gen=++g.next_buf_gen;rb->live=1;
	if (g.cl_active && nr_cl_has_ext_mem() == 1
	    && (d3d12 || type == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT)) {
		int cid = nr_cl_buf_import_win32((void *)copy, (uint64_t)bytes);
		if (cid >= 0) {
			rb->cl_buf_plus1 = cid + 1;
			rb->cl_shadow = 0;
		}
	}
	CloseHandle(copy);
	return id;
import_failed:
	CloseHandle(copy);
	if(rb->b) vkDestroyBuffer(g.dev,rb->b,NULL);
	if(rb->m) vkFreeMemory(g.dev,rb->m,NULL);
	*rb=(struct rbuf){0};
	FAIL(failure,r);
}

/* A binary semaphore exported by a Vulkan client, or a D3D12 fence as a timeline semaphore. */
static int import_semaphore(unsigned pid, unsigned long long handle, int timeline)
{
	if(!g.rready || !g.external_semaphore || g.recording) FAIL("GPU semaphore import unavailable",0);
	if(timeline && !g.timeline) FAIL("the device has no timeline semaphores for a D3D12 fence",0);
	int id=-1;
	for(int i=0;i<MAX_EXTERNAL_SEMAPHORES;i++) if(!external_semaphores[i]){id=i;break;}
	if(id<0) FAIL("out of imported GPU semaphore slots",0);
	HANDLE copy=duplicate_gpu_handle(pid,handle);
	if(!copy) FAIL("DuplicateHandle for GPU semaphore",GetLastError());
	VkSemaphoreTypeCreateInfo kind={.sType=VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
		.semaphoreType=VK_SEMAPHORE_TYPE_TIMELINE};
	VkSemaphoreCreateInfo si={.sType=VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,.pNext=timeline?&kind:NULL};
	VkResult r=vkCreateSemaphore(g.dev,&si,NULL,&external_semaphores[id]);
	PFN_vkImportSemaphoreWin32HandleKHR import_sem=(PFN_vkImportSemaphoreWin32HandleKHR)
		vkGetDeviceProcAddr(g.dev,"vkImportSemaphoreWin32HandleKHR");
	if(!r && import_sem) {
		VkImportSemaphoreWin32HandleInfoKHR info={.sType=VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR,
			.semaphore=external_semaphores[id],
			.handleType=timeline?VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT
					    :VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
			.handle=copy};
		r=import_sem(g.dev,&info);
	} else if(!r) r=VK_ERROR_EXTENSION_NOT_PRESENT;
	CloseHandle(copy);
	if(r) {
		if(external_semaphores[id]) vkDestroySemaphore(g.dev,external_semaphores[id],NULL);
		external_semaphores[id]=VK_NULL_HANDLE;FAIL(timeline?"import D3D12 fence":"import Win32 GPU semaphore",r);
	}
	external_timeline[id]=(unsigned char)timeline;
	external_last_reached[id]=0;
	return id;
}
#else
/* A dedicated buffer over a Vulkan client's memory, by the file descriptor of its OPAQUE_FD export
 * that came over the daemon's socket, with the exporter's memory type and allocation size, as the
 * Win32 import takes them. The descriptor is libxmx's from the call on: the memory keeps it once
 * imported, and it is closed here otherwise, so no path leaks it. */
static int import_buffer_fd(int fd, unsigned long long bytes, unsigned long long allocation_size,
	unsigned memory_type)
{
	if(fd<0) FAIL("no file descriptor for GPU memory",0);
	if(!g.rready || !g.external || g.recording) { close(fd); FAIL("GPU import is unavailable while recording",0); }
	if(!bytes || bytes>allocation_size || allocation_size>(1ull<<30)) { close(fd); FAIL("invalid GPU import size",0); }
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(g.pd,&mp);
	if(memory_type>=mp.memoryTypeCount ||
	   !(mp.memoryTypes[memory_type].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
		close(fd); FAIL("GPU import is not device-local memory",0);
	}
	int id=-1;
	for(int i=0;i<MAX_RBUF;i++) if(!rbufs[i].live){id=i;break;}
	if(id<0) { close(fd); FAIL("out of GPU import buffer slots",0); }
	struct rbuf *rb=&rbufs[id];
	int cl_fd = -1;
	VkExternalMemoryBufferCreateInfo external={.sType=VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
		.handleTypes=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
	VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.pNext=&external,.size=bytes,
		.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT|
		       VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
	VkResult r=vkCreateBuffer(g.dev,&bi,NULL,&rb->b);
	const char *failure="create imported GPU buffer";
	if(r) goto import_failed;
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(g.dev,rb->b,&mr);
	if(mr.size>allocation_size || !(mr.memoryTypeBits&(1u<<memory_type))) {
		failure="incompatible exported GPU allocation";r=VK_ERROR_INVALID_EXTERNAL_HANDLE;goto import_failed;
	}
	VkMemoryDedicatedAllocateInfo dedicated={.sType=VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,.buffer=rb->b};
	VkImportMemoryFdInfoKHR imported={.sType=VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
		.pNext=&dedicated,.handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,.fd=fd};
	VkMemoryAllocateFlagsInfo flags={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
		.pNext=&imported,.flags=VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
	VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.pNext=&flags,
		.allocationSize=allocation_size,.memoryTypeIndex=memory_type};
	cl_fd = (g.cl_active && nr_cl_has_ext_mem() == 1) ? dup(fd) : -1;
	failure="import file-descriptor GPU memory";
	if((r=vkAllocateMemory(g.dev,&ai,NULL,&rb->m))) goto import_failed;
	fd=-1;   /* the memory's now */
	failure="bind imported GPU memory";
	if((r=vkBindBufferMemory(g.dev,rb->b,rb->m,0))) goto import_failed;
	VkBufferDeviceAddressInfo address={.sType=VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,.buffer=rb->b};
	rb->addr=vkGetBufferDeviceAddress(g.dev,&address);
	if(!rb->addr){failure="imported buffer has no device address";r=VK_ERROR_UNKNOWN;goto import_failed;}
	rb->size=bytes;rb->mapped=0;rb->gen=++g.next_buf_gen;rb->live=1;
	if (cl_fd >= 0) {
		int cid = nr_cl_buf_import_fd(cl_fd, (uint64_t)bytes);
		close(cl_fd);
		cl_fd = -1;
		if (cid >= 0) {
			rb->cl_buf_plus1 = cid + 1;
			rb->cl_shadow = 0;
		}
	}
	return id;
import_failed:
	if(cl_fd>=0) close(cl_fd);
	if(fd>=0) close(fd);
	if(rb->b) vkDestroyBuffer(g.dev,rb->b,NULL);
	if(rb->m) vkFreeMemory(g.dev,rb->m,NULL);
	*rb=(struct rbuf){0};
	FAIL(failure,r);
}

/* A binary semaphore a Vulkan client exported as OPAQUE_FD, by the descriptor that came over the
 * socket, which is libxmx's from the call on as above. */
static int import_semaphore_fd(int fd)
{
	if(fd<0) FAIL("no file descriptor for a GPU semaphore",0);
	if(!g.rready || !g.external_semaphore || g.recording) { close(fd); FAIL("GPU semaphore import unavailable",0); }
	int id=-1;
	for(int i=0;i<MAX_EXTERNAL_SEMAPHORES;i++) if(!external_semaphores[i]){id=i;break;}
	if(id<0) { close(fd); FAIL("out of imported GPU semaphore slots",0); }
	VkSemaphoreCreateInfo si={.sType=VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	VkResult r=vkCreateSemaphore(g.dev,&si,NULL,&external_semaphores[id]);
	PFN_vkImportSemaphoreFdKHR import_sem=(PFN_vkImportSemaphoreFdKHR)
		vkGetDeviceProcAddr(g.dev,"vkImportSemaphoreFdKHR");
	if(!r && import_sem) {
		VkImportSemaphoreFdInfoKHR info={.sType=VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
			.semaphore=external_semaphores[id],.handleType=VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
			.fd=fd};
		r=import_sem(g.dev,&info);
		if(!r) fd=-1;   /* the semaphore's now */
	} else if(!r) r=VK_ERROR_EXTENSION_NOT_PRESENT;
	if(fd>=0) close(fd);
	if(r) {
		if(external_semaphores[id]) vkDestroySemaphore(g.dev,external_semaphores[id],NULL);
		external_semaphores[id]=VK_NULL_HANDLE;FAIL("import file-descriptor GPU semaphore",r);
	}
	external_timeline[id]=0;
	return id;
}
#endif

int xmx_buf_import_win32(unsigned pid, unsigned long long handle,
	unsigned long long bytes, unsigned long long allocation_size, unsigned memory_type)
{
#ifdef _WIN32
	return import_buffer(pid,handle,bytes,allocation_size,memory_type,VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT);
#else
	(void)pid;(void)handle;(void)bytes;(void)allocation_size;(void)memory_type;
	FAIL("Win32 GPU memory import is unavailable",0);
#endif
}

/* Linux's import of a Vulkan client's dedicated allocation, by the file descriptor of its OPAQUE_FD
 * export (nr_gpu_bridge.h), which came over the daemon's socket: libxmx's from the call on, kept by
 * the import or closed. */
int xmx_buf_import_fd(int fd, unsigned long long bytes, unsigned long long allocation_size,
	unsigned memory_type)
{
#ifdef _WIN32
	(void)fd;(void)bytes;(void)allocation_size;(void)memory_type;
	FAIL("file-descriptor GPU memory import is Linux's",0);
#else
	return import_buffer_fd(fd,bytes,allocation_size,memory_type);
#endif
}

/* ... and of its binary semaphore, the same way. */
int xmx_sem_import_fd(int fd)
{
#ifdef _WIN32
	(void)fd;FAIL("file-descriptor GPU semaphore import is Linux's",0);
#else
	return import_semaphore_fd(fd);
#endif
}

/* A committed D3D12 buffer made with D3D12_HEAP_FLAG_SHARED, by its NT handle in process
 * `pid`: the first `bytes` of it, unmapped. */
int xmx_buf_import_d3d12(unsigned pid, unsigned long long handle, unsigned long long bytes)
{
#ifdef _WIN32
	return import_buffer(pid,handle,bytes,bytes,0,VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT);
#else
	(void)pid;(void)handle;(void)bytes;FAIL("D3D12 GPU memory import is unavailable",0);
#endif
}

int xmx_sem_import_win32(unsigned pid, unsigned long long handle)
{
#ifdef _WIN32
	return import_semaphore(pid,handle,0);
#else
	(void)pid;(void)handle;FAIL("Win32 GPU semaphore import is unavailable",0);
#endif
}

/* A fence made with D3D12_FENCE_FLAG_SHARED, by its NT handle in process `pid`, as a timeline
 * semaphore whose value is the fence's. */
int xmx_sem_import_d3d12(unsigned pid, unsigned long long handle)
{
#ifdef _WIN32
	return import_semaphore(pid,handle,1);
#else
	(void)pid;(void)handle;FAIL("D3D12 fence import is unavailable",0);
#endif
}

int xmx_sem_destroy(int id)
{
	if(id<0 || id>=MAX_EXTERNAL_SEMAPHORES) return 0;
	if(g.recording || g.lost) FAIL("cannot destroy external semaphore with pending/lost device",0);
	if(external_semaphores[id]) vkDestroySemaphore(g.dev,external_semaphores[id],NULL);
	external_semaphores[id]=VK_NULL_HANDLE;
	external_timeline[id]=0;
#ifdef _WIN32
	external_last_reached[id]=0;
#endif
	return 0;
}

/* Wait on the host until an imported D3D12 fence reaches `value`: 0 once it has, 1 if
 * `timeout_ns` ran out first. Nothing is submitted, so a client that never signals pins
 * nothing here. */
int xmx_sem_wait(int fence, unsigned long long value, unsigned long long timeout_ns)
{
#ifdef _WIN32
	VkSemaphore sem=fence_of(fence);
	if(!sem || g.lost) FAIL("not an imported D3D12 fence",0);
	if(value <= external_last_reached[fence]) return 0;
	uint64_t at=value;
	VkSemaphoreWaitInfo wait={.sType=VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,.semaphoreCount=1,
		.pSemaphores=&sem,.pValues=&at};
	VkResult r=vkWaitSemaphores(g.dev,&wait,timeout_ns);
	if(r==VK_TIMEOUT) return 1;
	if(r) FAIL("wait for a D3D12 fence",r);
	if(value > external_last_reached[fence]) external_last_reached[fence]=value;
	return 0;
#else
	(void)fence;(void)value;(void)timeout_ns;FAIL("D3D12 fences are unavailable",0);
#endif
}

/* An imported D3D12 fence's value now. */
int xmx_sem_value(int fence, unsigned long long *value)
{
#ifdef _WIN32
	VkSemaphore sem=fence_of(fence);
	if(!sem || !value) FAIL("not an imported D3D12 fence",0);
	uint64_t now=0;
	VkResult r=vkGetSemaphoreCounterValue(g.dev,sem,&now);
	if(r) FAIL("read a D3D12 fence",r);
	if(now > external_last_reached[fence]) external_last_reached[fence]=now;
	*value=now;
	return 0;
#else
	(void)fence;(void)value;FAIL("D3D12 fences are unavailable",0);
#endif
}

/* The private transfer fence bounds lifetime. No pixels are mapped/read by the host.
 * Semaphore -1 is protocol v2: the caller establishes release-before-acquire
 * execution ordering with completed private fences and the control-channel ACK.
 * A D3D12 fence (protocol v3) is waited for, or signalled, at `value`, and a release
 * can first write `stamp_bytes` of `stamp` at `stamp_offset` in `b`, which the client
 * then sees with the rest of it. */
static int external_ownership(int a,int b,int semaphore,int release,uint64_t value,
	uint64_t stamp_offset,const void *stamp,unsigned stamp_bytes)
{
	if(g.recording || g.lost || !g.external || !addr_of(a) || !addr_of(b) || a==b ||
	   semaphore < -1 || semaphore>=MAX_EXTERNAL_SEMAPHORES ||
	   (semaphore >= 0 && !external_semaphores[semaphore]))
		FAIL("invalid external ownership operation",0);
	int timeline=semaphore>=0 && external_timeline[semaphore];
	if(timeline ? !value : value!=0) FAIL("a D3D12 fence takes a value, and nothing else does",0);
	if(stamp && (!release || !stamp_bytes || stamp_bytes>64 || stamp_bytes%4 || stamp_offset%4 ||
	   stamp_offset+stamp_bytes>rbufs[b].size))
		FAIL("invalid external ownership stamp",0);
	VkResult r=vkResetCommandBuffer(g.tcb,0);
	if(r) FAIL("external command reset",r);
	VkCommandBufferBeginInfo begin={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
	if((r=vkBeginCommandBuffer(g.tcb,&begin))) FAIL("external command begin",r);
	/* Ahead of the release barrier, whose first scope holds this write as it holds the frame's. */
	if(stamp) vkCmdUpdateBuffer(g.tcb,rbufs[b].b,stamp_offset,stamp_bytes,stamp);
	VkBufferMemoryBarrier barriers[2];
	int ids[]={a,b};
	for(int i=0;i<2;i++) barriers[i]=(VkBufferMemoryBarrier){.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
		.srcAccessMask=release?(VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT|
			VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_TRANSFER_WRITE_BIT):0,
		.dstAccessMask=release?0:(VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT|
			VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_TRANSFER_WRITE_BIT),
		.srcQueueFamilyIndex=release?g.qi:VK_QUEUE_FAMILY_EXTERNAL,
		.dstQueueFamilyIndex=release?VK_QUEUE_FAMILY_EXTERNAL:g.qi,
		.buffer=rbufs[ids[i]].b,.offset=0,.size=VK_WHOLE_SIZE};
	vkCmdPipelineBarrier(g.tcb,release?VK_PIPELINE_STAGE_ALL_COMMANDS_BIT:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		release?VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT:VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		0,0,NULL,2,barriers,0,NULL);
	if((r=vkEndCommandBuffer(g.tcb))) FAIL("external command end",r);
	if((r=vkResetFences(g.dev,1,&g.tfence))) FAIL("external fence reset",r);
	VkPipelineStageFlags stage=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	VkSemaphore sem=semaphore >= 0 ? external_semaphores[semaphore] : VK_NULL_HANDLE;
	VkTimelineSemaphoreSubmitInfo values={.sType=VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
		.waitSemaphoreValueCount=release ? 0 : 1,.pWaitSemaphoreValues=&value,
		.signalSemaphoreValueCount=release ? 1 : 0,.pSignalSemaphoreValues=&value};
	VkSubmitInfo submit={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.pNext=timeline ? &values : NULL,
		.commandBufferCount=1,.pCommandBuffers=&g.tcb,
		.waitSemaphoreCount=!release && sem ? 1 : 0,.pWaitSemaphores=!release && sem ? &sem : NULL,
		.pWaitDstStageMask=!release && sem ? &stage : NULL,.signalSemaphoreCount=release && sem ? 1 : 0,
		.pSignalSemaphores=release && sem ? &sem : NULL};
	if((r=vkQueueSubmit(g.q,1,&submit,g.tfence))) FAIL("external queue submit",r);
	g.external_pending=1;
	r=vkWaitForFences(g.dev,1,&g.tfence,VK_TRUE,10000000000ull);
	if(r) { g.lost=1; FAIL("external ownership wait failed; resources pinned",r); }
	g.external_pending=0;
	cl_mark_all_shadows_dirty();
	return 0;
}

int xmx_external_acquire(int a,int b,int ready) { return external_ownership(a,b,ready,0,0,0,NULL,0); }
int xmx_external_release(int a,int b,int done) { return external_ownership(a,b,done,1,0,0,NULL,0); }
/* The same for a D3D12 client, whose fence is waited for, or signalled, at `value`. */
int xmx_external_acquire_at(int a,int b,int fence,unsigned long long value)
{
	return external_ownership(a,b,fence,0,value,0,NULL,0);
}
int xmx_external_release_at(int a,int b,int fence,unsigned long long value,
	unsigned long long stamp_offset,const void *stamp,unsigned stamp_bytes)
{
	return external_ownership(a,b,fence,1,value,stamp_offset,stamp,stamp_bytes);
}

/* A D3D12 frame declined after its client queued it: nothing is touched, and the fence moves
 * on from `wait` to `signal` on the device, so the client's queue goes on. The caller has
 * seen `wait` reached (xmx_sem_wait), so nothing here can be left waiting. */
int xmx_sem_pass(int fence, unsigned long long wait, unsigned long long signal)
{
#ifdef _WIN32
	VkSemaphore sem=fence_of(fence);
	if(!sem || g.recording || g.lost || !wait || signal<=wait) FAIL("invalid D3D12 fence pass",0);
	VkResult r=vkResetFences(g.dev,1,&g.tfence);
	if(r) FAIL("external fence reset",r);
	uint64_t from=wait,to=signal;
	VkTimelineSemaphoreSubmitInfo values={.sType=VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
		.waitSemaphoreValueCount=1,.pWaitSemaphoreValues=&from,
		.signalSemaphoreValueCount=1,.pSignalSemaphoreValues=&to};
	VkPipelineStageFlags stage=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	VkSubmitInfo submit={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.pNext=&values,
		.waitSemaphoreCount=1,.pWaitSemaphores=&sem,.pWaitDstStageMask=&stage,
		.signalSemaphoreCount=1,.pSignalSemaphores=&sem};
	if((r=vkQueueSubmit(g.q,1,&submit,g.tfence))) FAIL("D3D12 fence pass submit",r);
	g.external_pending=1;
	r=vkWaitForFences(g.dev,1,&g.tfence,VK_TRUE,10000000000ull);
	if(r) { g.lost=1; FAIL("D3D12 fence pass wait failed; resources pinned",r); }
	g.external_pending=0;
	return 0;
#else
	(void)fence;(void)wait;(void)signal;FAIL("D3D12 fences are unavailable",0);
#endif
}

/* A frame's commands in one submission (2026-11-26). The GPU path ran a frame as six submissions,
 * each waited for on the CPU, and the GPU stood idle 1.3 ms a frame between them, in a game too:
 * the CPU waking after each fence, the next submission starting, and the daemon's Python between
 * (work/gpuidle-1126). Here the recordings cut off with `xmx_batch_cut`, a captured graph added
 * with `xmx_batch_graph` and the recording in hand go to the queue in that order in one
 * vkQueueSubmit, behind a client's semaphore and ahead of the one it waits on, with one fence wait
 * for them all. `xmx_rec_external` records the shared buffers' hand-over into them, which
 * `external_ownership` submits alone, and `xmx_rec_timestamp` the times of their parts. */
#define MAX_BATCH 8
#define BATCH_STAMPS 8
static struct {
	VkCommandBuffer cb[MAX_BATCH]; int cl_id_plus1[MAX_BATCH]; int graph_id[MAX_BATCH];
	int *tmp_sh_in[MAX_BATCH], tmp_n_sh_in[MAX_BATCH];
	int *tmp_sh_out[MAX_BATCH], tmp_n_sh_out[MAX_BATCH];
	unsigned char owned[MAX_BATCH]; int n, passes;
	VkCommandBuffer spare[MAX_BATCH]; int spares;
	VkQueryPool stamps; float period;
	double last_cl_ms;
} batch;

/* Parts that were cut and are not pending go back to the spares. */
static void batch_clear(void)
{
	for (int i = 0; i < batch.n; i++) {
		batch.graph_id[i] = -1;
		if (batch.owned[i] == 2) {
			if (batch.cl_id_plus1[i] > 0) nr_cl_graph_destroy(batch.cl_id_plus1[i] - 1);
			free(batch.tmp_sh_in[i]);
			free(batch.tmp_sh_out[i]);
			batch.tmp_sh_in[i] = batch.tmp_sh_out[i] = NULL;
			batch.tmp_n_sh_in[i] = batch.tmp_n_sh_out[i] = 0;
			continue;
		}
		if (!batch.owned[i]) continue;
		if (batch.spares < MAX_BATCH) batch.spare[batch.spares++] = batch.cb[i];
		else vkFreeCommandBuffers(g.dev, g.cpool, 1, &batch.cb[i]);
	}
	batch.n = batch.passes = 0;
}

/* End the recording in hand as the next part of one submission. Recording goes on, from
 * `xmx_begin`, in another command buffer. */
int xmx_batch_cut(void)
{
	if (!g.recording) FAIL("no recording to cut", 0);
	if (g.prof) FAIL("a profiled recording is submitted alone", 0);
	if (batch.n >= MAX_BATCH) FAIL("too many parts for one submission", 0);
	if (g.rec_cl == 1) {
		int passes = 0;
		int cid = nr_cl_graph_capture(&passes);
		g.recording = 0;
		g.rec_cl = 0;
		vkResetCommandBuffer(g.rcb, 0);
		if (cid < 0) { rec_shadows_clear(); FAIL(nr_cl_error(), -1); }
		int slot = batch.n++;
		batch.cb[slot] = VK_NULL_HANDLE;
		batch.cl_id_plus1[slot] = cid + 1;
		batch.graph_id[slot] = -1;
		batch.owned[slot] = 2;
		batch.tmp_sh_in[slot] = batch.tmp_sh_out[slot] = NULL;
		batch.tmp_n_sh_in[slot] = g.rec_n_sh_in;
		batch.tmp_n_sh_out[slot] = g.rec_n_sh_out;
		if (g.rec_n_sh_in > 0 && (batch.tmp_sh_in[slot] = malloc((size_t)g.rec_n_sh_in * sizeof(int))))
			memcpy(batch.tmp_sh_in[slot], g.rec_sh_in, (size_t)g.rec_n_sh_in * sizeof(int));
		if (g.rec_n_sh_out > 0 && (batch.tmp_sh_out[slot] = malloc((size_t)g.rec_n_sh_out * sizeof(int))))
			memcpy(batch.tmp_sh_out[slot], g.rec_sh_out, (size_t)g.rec_n_sh_out * sizeof(int));
		batch.passes += passes;
		rec_shadows_clear();
		return 0;
	}
	VkCommandBuffer next;
	VkResult r;
	if (batch.spares) next = batch.spare[--batch.spares];
	else {
		VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
			.commandPool = g.cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
		if ((r = vkAllocateCommandBuffers(g.dev, &ai, &next))) FAIL("command buffer for one submission", r);
	}
	if ((r = vkEndCommandBuffer(g.rcb))) {
		batch.spare[batch.spares++] = next;
		FAIL("end a part of one submission", r);
	}
	batch.cb[batch.n] = g.rcb;
	batch.cl_id_plus1[batch.n] = 0;
	batch.graph_id[batch.n] = -1;
	batch.owned[batch.n++] = 1;
	batch.passes += g.recorded;
	g.rcb = next;
	g.recording = 0;
	g.rec_cl = 0;
	rec_shadows_clear();
	return 0;
}

/* A captured graph as the next part, between two cut recordings. */
int xmx_batch_graph(int id)
{
	if (g.recording) FAIL("cut the recording before a graph joins it", 0);
	if (id < 0 || id >= MAX_GRAPHS || (!graphs[id].commands && !graphs[id].cl_id_plus1))
		FAIL("graph is not live", 0);
	if (batch.n >= MAX_BATCH) FAIL("too many parts for one submission", 0);
	batch.cb[batch.n] = graphs[id].commands;
	batch.cl_id_plus1[batch.n] = graphs[id].cl_id_plus1;
	batch.graph_id[batch.n] = id;
	batch.owned[batch.n++] = 0;
	batch.passes += graphs[id].passes;
	return 0;
}

static double frame_ms(void);

static int submit_vk_slice(const VkCommandBuffer *cbs, int count,
			   VkSemaphore wait_sem, int wait_tl, uint64_t wait_val,
			   VkSemaphore sig_sem, int sig_tl, uint64_t sig_val)
{
	VkTimelineSemaphoreSubmitInfo tv = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
		.waitSemaphoreValueCount = wait_sem ? 1 : 0, .pWaitSemaphoreValues = &wait_val,
		.signalSemaphoreValueCount = sig_sem ? 1 : 0, .pSignalSemaphoreValues = &sig_val };
	VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.pNext = (wait_tl || sig_tl) ? &tv : NULL,
		.waitSemaphoreCount = wait_sem ? 1 : 0, .pWaitSemaphores = wait_sem ? &wait_sem : NULL,
		.pWaitDstStageMask = wait_sem ? &stage : NULL,
		.commandBufferCount = (uint32_t)count, .pCommandBuffers = count ? cbs : NULL,
		.signalSemaphoreCount = sig_sem ? 1 : 0, .pSignalSemaphores = sig_sem ? &sig_sem : NULL };
	VkResult r = vkResetFences(g.dev, 1, &g.rfence);
	if (r) { batch_clear(); FAIL("reset the fence of one submission", r); }
	if ((r = vkQueueSubmit(g.q, 1, &si, g.rfence))) { batch_clear(); FAIL("one submission", r); }
	g.resident_pending = 1;
	r = vkWaitForFences(g.dev, 1, &g.rfence, VK_TRUE, wait_sem ? 10000000000ull : 60ull * 1000000000ull);
	if (r) { g.lost = 1; batch.n = batch.passes = 0; FAIL("wait for one submission failed; resources pinned", r); }
	g.resident_pending = 0;
	if (count > 0) cl_mark_all_shadows_dirty();
	return 0;
}

/* The parts and the recording in hand, in one submission: behind external semaphore `wait`, and
 * signalling `signal` (-1 for none; a D3D12 fence at its value). Waited for once; returns the
 * passes. */
int xmx_batch_submit(int wait, unsigned long long wait_value, int signal, unsigned long long signal_value)
{
	if (g.lost) { xmx_abort(); FAIL("resident device unavailable", VK_ERROR_DEVICE_LOST); }
	if (g.recording && xmx_batch_cut()) return -1;
	if (!batch.n) FAIL("nothing to submit", 0);
	VkSemaphore semaphores[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
	int timeline[2] = { 0, 0 };
	uint64_t values[2] = { wait_value, signal_value };
	int ids[2] = { wait, signal };
	for (int i = 0; i < 2; i++) {
		if (ids[i] < -1 || ids[i] >= MAX_EXTERNAL_SEMAPHORES || (ids[i] >= 0 && !external_semaphores[ids[i]])) {
			batch_clear();
			FAIL("invalid semaphore for one submission", 0);
		}
		if (ids[i] >= 0) { semaphores[i] = external_semaphores[ids[i]]; timeline[i] = external_timeline[ids[i]]; }
	}
	for (int i = 0; i < 2; i++)
		if (semaphores[i] ? (timeline[i] ? !values[i] : values[i] != 0) : values[i] != 0) {
			batch_clear();
			FAIL("a D3D12 fence takes a value, and nothing else does", 0);
		}
	int has_cl = 0;
	for (int i = 0; i < batch.n; i++)
		if (batch.cl_id_plus1[i] > 0) { has_cl = 1; break; }
	if (!has_cl) {
		if (submit_vk_slice(batch.cb, batch.n,
				    semaphores[0], timeline[0], values[0],
				    semaphores[1], timeline[1], values[1]))
			return -1;
		int passes = batch.passes;
		batch_clear();
		return passes;
	}
	/* Mixed Vulkan + OpenCL Xe2 batch (e.g. pre -> OpenCL net -> post -> handover):
	 * flush Vulkan prefix, execute OpenCL graph on CCS zero-copy, submit Vulkan suffix. */
	int wait_consumed = 0, sig_emitted = 0;
	int i = 0;
	while (i < batch.n) {
		if (batch.cl_id_plus1[i] > 0) {
			if (semaphores[0] && !wait_consumed) {
				if (timeline[0] && !xmx_sem_wait(ids[0], values[0], 10000000000ull)) {
					wait_consumed = 1;
				} else {
					if (submit_vk_slice(NULL, 0, semaphores[0], timeline[0], values[0],
							    VK_NULL_HANDLE, 0, 0))
						return -1;
					wait_consumed = 1;
				}
			}
			int start = i;
			while (i < batch.n && batch.cl_id_plus1[i] > 0) i++;
			int sh_in[128], n_in = 0, sh_out[128], n_out = 0;
			for (int j = start; j < i; j++) {
				int gid = batch.graph_id[j];
				const int *pin = (gid >= 0) ? graphs[gid].sh_in : batch.tmp_sh_in[j];
				int nin = (gid >= 0) ? graphs[gid].n_sh_in : batch.tmp_n_sh_in[j];
				const int *pout = (gid >= 0) ? graphs[gid].sh_out : batch.tmp_sh_out[j];
				int nout = (gid >= 0) ? graphs[gid].n_sh_out : batch.tmp_n_sh_out[j];
				for (int k = 0; k < nin; k++) add_unique_id(sh_in, &n_in, 128, pin[k]);
				for (int k = 0; k < nout; k++) add_unique_id(sh_out, &n_out, 128, pout[k]);
			}
			if (cl_sync_id_list_in(sh_in, n_in)) { batch_clear(); return -1; }
			double cl_t0 = frame_ms();
			for (int j = start; j < i; j++) {
				if (i - start > 1) nr_cl_mark_time_start();
				if (nr_cl_graph_enqueue(batch.cl_id_plus1[j] - 1) < 0) {
					batch_clear();
					FAIL(nr_cl_error(), -1);
				}
				if (i - start > 1) nr_cl_mark_time_end();
			}
			if (nr_cl_finish() < 0) { batch_clear(); FAIL(nr_cl_error(), -1); }
			double mms = nr_cl_last_mark_ms();
			batch.last_cl_ms = (mms > 0.0) ? mms : (frame_ms() - cl_t0);
			if (cl_sync_id_list_out(sh_out, n_out)) { batch_clear(); return -1; }
		} else {
			int start = i;
			while (i < batch.n && !batch.cl_id_plus1[i]) i++;
			int is_last = (i == batch.n);
			VkSemaphore ws = (!wait_consumed) ? semaphores[0] : VK_NULL_HANDLE;
			int wt = (!wait_consumed) ? timeline[0] : 0;
			uint64_t wv = (!wait_consumed) ? values[0] : 0;
			VkSemaphore ss = is_last ? semaphores[1] : VK_NULL_HANDLE;
			int st = is_last ? timeline[1] : 0;
			uint64_t sv = is_last ? values[1] : 0;
			if (submit_vk_slice(&batch.cb[start], i - start, ws, wt, wv, ss, st, sv))
				return -1;
			if (ws) wait_consumed = 1;
			if (ss) sig_emitted = 1;
		}
	}
	if (semaphores[1] && !sig_emitted) {
		if (submit_vk_slice(NULL, 0, VK_NULL_HANDLE, 0, 0,
				    semaphores[1], timeline[1], values[1]))
			return -1;
	}
	int passes = batch.passes;
	batch_clear();
	return passes;
}

/* `external_ownership`'s barriers, and a release's stamp ahead of them, recorded into `cb`. */
static int record_external(VkCommandBuffer cb, int a, int b, int release, unsigned long long stamp_offset,
			   const void *stamp, unsigned stamp_bytes)
{
	if (g.lost || !g.external || !addr_of(a) || !addr_of(b) || a == b)
		FAIL("invalid recorded external ownership", 0);
	if (stamp && (!release || !stamp_bytes || stamp_bytes > 64 || stamp_bytes % 4 || stamp_offset % 4 ||
	    stamp_offset + stamp_bytes > rbufs[b].size))
		FAIL("invalid external ownership stamp", 0);
	if (stamp) vkCmdUpdateBuffer(cb, rbufs[b].b, stamp_offset, stamp_bytes, stamp);
	VkBufferMemoryBarrier barriers[2];
	int ids[] = { a, b };
	for (int i = 0; i < 2; i++) barriers[i] = (VkBufferMemoryBarrier){ .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
		.srcAccessMask = release ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
			VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT) : 0,
		.dstAccessMask = release ? 0 : (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
			VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT),
		.srcQueueFamilyIndex = release ? g.qi : VK_QUEUE_FAMILY_EXTERNAL,
		.dstQueueFamilyIndex = release ? VK_QUEUE_FAMILY_EXTERNAL : g.qi,
		.buffer = rbufs[ids[i]].b, .offset = 0, .size = VK_WHOLE_SIZE };
	vkCmdPipelineBarrier(cb, release ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		release ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		0, 0, NULL, 2, barriers, 0, NULL);
	return 0;
}

/* The same into the recording in hand: an acquire first in a frame's first submission, a release
 * last in its last. */
int xmx_rec_external(int a, int b, int release, unsigned long long stamp_offset, const void *stamp,
		     unsigned stamp_bytes)
{
	if (!g.recording) FAIL("invalid recorded external ownership", 0);
	if (g.rec_cl == 1) {
		if (xmx_batch_cut() || xmx_begin()) return -1;
	}
	if (ensure_vk_rec()) return -1;
	return record_external(g.rcb, a, b, release, stamp_offset, stamp, stamp_bytes);
}

/* A timestamp, once everything recorded before it has finished, into one of eight queries for the
 * parts of one submission. Slot 0 resets all eight first, so it is the first one written. */
int xmx_rec_timestamp(int slot)
{
	if (!g.recording) FAIL("timestamp outside a recording", 0);
	if (slot < 0 || slot >= BATCH_STAMPS) FAIL("timestamp slot out of range", 0);
	if (g.cl_active && nr_cl_img_active() && g.rec_cl != 0) {
		if (ensure_cl_rec() || nr_cl_rec_timestamp(slot)) FAIL(nr_cl_error(), -1);
		g.rec_has_ts = 1;
		return 0;
	}
	if (ensure_vk_rec()) return -1;
	if (!batch.stamps) {
		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties(g.pd, &props);
		if (props.limits.timestampPeriod == 0.0f) FAIL("this device does not support timestamps", 0);
		VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
			.queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = BATCH_STAMPS };
		VkResult r = vkCreateQueryPool(g.dev, &qi, NULL, &batch.stamps);
		if (r) FAIL("timestamp pool", r);
		batch.period = props.limits.timestampPeriod;
	}
	if (slot == 0) vkCmdResetQueryPool(g.rcb, batch.stamps, 0, BATCH_STAMPS);
	vkCmdWriteTimestamp(g.rcb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, batch.stamps, (uint32_t)slot);
	return 0;
}

/* The first `count` timestamps of the last submission that wrote them, in nanoseconds. */
int xmx_timestamps(double *out, int count)
{
	if (!out || count < 1 || count > BATCH_STAMPS) FAIL("no timestamps to read", 0);
	if (g.cl_active && nr_cl_img_active()) {
		unsigned need = (1u << count) - 1u;
		if ((nr_cl_timestamps_mask() & need) == need)
			return nr_cl_timestamps(out, count);
	}
	if (!batch.stamps) FAIL("no timestamps to read", 0);
	uint64_t ticks[BATCH_STAMPS];
	VkResult r = vkGetQueryPoolResults(g.dev, batch.stamps, 0, (uint32_t)count, sizeof ticks[0] * (size_t)count,
					   ticks, sizeof ticks[0], VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
	if (r) FAIL("timestamp read", r);
	for (int i = 0; i < count; i++) out[i] = (double)ticks[i] * batch.period;
	return 0;
}

/* ---- The GPU path's frame in C (2026-11-26) ------------------------------------------------
 *
 * A frame whose image passes the daemon captured beforehand as graphs (gpu_image_pipeline,
 * `_FrameGraphs`): the letterbox's check, the decode and the cut test in the first; the history,
 * prep and the timestamps around the network in `pre`, the head's check, the composition, the
 * frame's bytes kept and the change metric in `post`, each for a history kept and one dropped.
 * Here the frame runs from the acquire to the release without the daemon's Python: the first
 * submission behind the client's semaphore, the bars' check and the cut test's decision read
 * from their words, then pre, the network and post in one submission ahead of the client's
 * signal, and the head's check. The same commands as the joined frame's, so the same bytes. What
 * is rare goes back to the caller: bars that moved (status 1), and a cut test whose compensated
 * sum cannot decide (status 3), which only its float64 sum can, as `GPUImageStats` does it. */
#include <math.h>
#include <float.h>
#ifndef _WIN32
#include <time.h>
#endif

struct xmx_frame_args {
	int first, pre[2], post[2], net;         /* captured graphs; pre and post by history kept */
	int a, b, wait, signal;                  /* the shared buffers and the client's semaphores, -1: none */
	unsigned long long wait_value, signal_value, stamp_offset;
	unsigned stamp_bytes;
	unsigned char stamp[64];                 /* a D3D12 client's, written ahead of the release */
	int region, cut, nonfinite, change;      /* the words: the bars' 8, the cut's 3, the head's 1, the change's 3 */
	unsigned cut_count, change_count;        /* the reductions' partial sums */
	unsigned long long cut_elements, change_elements;
	double cut_limit;
	int temporal, history_frames, game_reset;   /* game_reset: -1 none, 0, 1 */
	/* A frame whose history follows the client's motion (a D3D12 client's, 2026-11-29): the cut
	 * test is `GPUImageFollower._cut`'s, over the share of the network's pixels whose motion is known
	 * (`share`'s 3 words), and `cut` holds how far this frame lies from the last one moved here. */
	int follow, share;
	unsigned share_count;
	unsigned long long share_elements;
};

struct xmx_frame_result {
	int status;             /* 0 answered, 1 the bars moved, 2 the head not finite, 3 the cut needs its float64 sum */
	int history, change_exact;
	int stage;              /* even on a failure: 1 once the first submission took the buffers, 2 once the second gave them back */
	double cut, change;
	double stamps[4];       /* ns: before pre, after it, after the network, after post */
	double first_ms, second_ms;   /* host, each submission from its call to its wake-up */
};

/* What the daemon's ctypes structures must match. */
int xmx_frame_sizes(void) { return (int)(sizeof(struct xmx_frame_args) * 1000 + sizeof(struct xmx_frame_result)); }

static VkCommandBuffer frame_cb[2];   /* the hand-over's own: the acquire, and the stamp and release */

static double frame_ms(void)
{
#ifdef _WIN32
	static LARGE_INTEGER f; LARGE_INTEGER t;
	if (!f.QuadPart) QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
#else
	struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}

static int batch_add(VkCommandBuffer cb, int passes)
{
	if (batch.n >= MAX_BATCH) { batch_clear(); FAIL("too many parts for one submission", 0); }
	batch.cb[batch.n] = cb;
	batch.cl_id_plus1[batch.n] = 0;
	batch.graph_id[batch.n] = -1;
	batch.owned[batch.n++] = 0;
	batch.passes += passes;
	return 0;
}

static int batch_add_graph(int id)
{
	if (id < 0 || id >= MAX_GRAPHS || (!graphs[id].commands && !graphs[id].cl_id_plus1)) {
		batch_clear();
		FAIL("a frame's graph is not live", 0);
	}
	if (batch.n >= MAX_BATCH) { batch_clear(); FAIL("too many parts for one submission", 0); }
	batch.cb[batch.n] = graphs[id].commands;
	batch.cl_id_plus1[batch.n] = graphs[id].cl_id_plus1;
	batch.graph_id[batch.n] = id;
	batch.owned[batch.n++] = 0;
	batch.passes += graphs[id].passes;
	return 0;
}

static int frame_handover(int release, const struct xmx_frame_args *f)
{
	VkResult r;
	if (!frame_cb[0]) {
		VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
			.commandPool = g.cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2 };
		if ((r = vkAllocateCommandBuffers(g.dev, &ai, frame_cb))) {
			frame_cb[0] = frame_cb[1] = VK_NULL_HANDLE;
			FAIL("the frame's hand-over commands", r);
		}
	}
	VkCommandBuffer cb = frame_cb[release ? 1 : 0];
	if ((r = vkResetCommandBuffer(cb, 0))) FAIL("reset the frame's hand-over", r);
	VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	if ((r = vkBeginCommandBuffer(cb, &bi))) FAIL("begin the frame's hand-over", r);
	int bad = record_external(cb, f->a, f->b, release, release ? f->stamp_offset : 0,
				  release && f->stamp_bytes ? f->stamp : NULL, release ? f->stamp_bytes : 0);
	r = vkEndCommandBuffer(cb);
	if (bad) return -1;
	if (r) FAIL("end the frame's hand-over", r);
	return 0;
}

static int read_words(int id, uint32_t *out, unsigned n)
{
	if (id < 0 || id >= MAX_RBUF || !rbufs[id].live || !rbufs[id].mapped || rbufs[id].size < 4ull * n)
		FAIL("a frame's metadata is not readable by the host", 0);
	memcpy(out, rbufs[id].p, 4u * n);
	return 0;
}

/* `GPUImageStats._delta_value`: the mean from a reduction's three words. -1 where only the float64
 * sum of its partials can say it, as there: its status says so, or the compensated sum's error
 * bound straddles `threshold`. */
static int delta_value(const uint32_t w[3], unsigned long long elements, unsigned count, int decide,
		       double threshold, double *value)
{
	if (w[2] == 1) { *value = NAN; return 0; }
	if (w[2] == 2) { *value = INFINITY; return 0; }
	float hi, lo;
	memcpy(&hi, &w[0], 4);
	memcpy(&lo, &w[1], 4);
	double v = ((double)hi + (double)lo) / (double)elements;
	double u32 = FLT_EPSILON / 2, u64 = DBL_EPSILON / 2;
	double relative = 16.0 * count * u32 * u32 + 4.0 * count * u64;
	double tiny = 16.0 * count * (double)FLT_MIN / (double)elements;
	double bound = relative < 1 ? relative / (1 - relative) * fabs(v) + tiny : INFINITY;
	*value = v;
	return w[2] == 3 || (decide && fabs(v - threshold) <= bound) ? -1 : 0;
}

static int frame_all_cl(const struct xmx_frame_args *f)
{
	if (!g.cl_active || !nr_cl_img_active() || !f) return 0;
	if (f->a >= 0) {
		if (f->wait < 0 || f->signal < 0 || !external_timeline[f->wait] || !external_timeline[f->signal])
			return 0;
		if (rbufs[f->a].cl_buf_plus1 <= 0 || rbufs[f->a].cl_shadow ||
		    rbufs[f->b].cl_buf_plus1 <= 0 || rbufs[f->b].cl_shadow)
			return 0;
	}
	if (f->first < 0 || f->net < 0 || !graphs[f->first].cl_id_plus1 || !graphs[f->net].cl_id_plus1)
		return 0;
	if (f->pre[0] < 0 || f->post[0] < 0 || !graphs[f->pre[0]].cl_id_plus1 || !graphs[f->post[0]].cl_id_plus1)
		return 0;
	if (f->temporal && (f->pre[1] < 0 || f->post[1] < 0 || !graphs[f->pre[1]].cl_id_plus1 || !graphs[f->post[1]].cl_id_plus1))
		return 0;
	return 1;
}

static int signal_timeline_sem(int sem_id, uint64_t value)
{
#ifdef _WIN32
	VkSemaphore sem = external_semaphores[sem_id];
	VkSemaphoreSignalInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
				     .semaphore = sem, .value = value };
	VkResult r = vkSignalSemaphore(g.dev, &si);
	if (r == VK_SUCCESS) return 0;
	return submit_vk_slice(NULL, 0, VK_NULL_HANDLE, 0, 0, sem, 1, value);
#else
	(void)sem_id; (void)value;
	return 0;
#endif
}

/* The second submission, its history decided: pre (unless speculatively run in the first
 * submission for an OpenCL graph), the network and post, then the release. */
static int frame_second_impl(const struct xmx_frame_args *f, int history, int pre_done,
			     struct xmx_frame_result *out)
{
	if (!f || !out) FAIL("no frame", 0);
	if (g.recording || batch.n) FAIL("a frame cannot run inside a recording or a submission", 0);
	out->status = out->change_exact = 0;      /* after a status 3, the caller decided the history */
	out->change = NAN;
	int h = out->history = history ? 1 : 0;
	int skipped_pre = (pre_done == h);
	if (frame_all_cl(f)) {
		double t0 = frame_ms();
		int sh_in[128], n_in = 0, sh_out[128], n_out = 0;
		int gids[3]; int ng = 0;
		if (!skipped_pre) gids[ng++] = f->pre[h];
		gids[ng++] = f->net;
		gids[ng++] = f->post[h];
		for (int i = 0; i < ng; i++) {
			for (int k = 0; k < graphs[gids[i]].n_sh_in; k++)
				add_unique_id(sh_in, &n_in, 128, graphs[gids[i]].sh_in[k]);
			for (int k = 0; k < graphs[gids[i]].n_sh_out; k++)
				add_unique_id(sh_out, &n_out, 128, graphs[gids[i]].sh_out[k]);
		}
		if (cl_sync_id_list_in(sh_in, n_in)) return -1;
		if (!skipped_pre && nr_cl_graph_enqueue(graphs[f->pre[h]].cl_id_plus1 - 1) < 0)
			FAIL(nr_cl_error(), -1);
		nr_cl_mark_time_start();
		if (nr_cl_graph_enqueue(graphs[f->net].cl_id_plus1 - 1) < 0)
			FAIL(nr_cl_error(), -1);
		nr_cl_mark_time_end();
		if (nr_cl_graph_enqueue(graphs[f->post[h]].cl_id_plus1 - 1) < 0)
			FAIL(nr_cl_error(), -1);
		if (f->a >= 0 && f->stamp_bytes > 0) {
			if (nr_cl_enqueue_write_stamp(rbufs[f->b].cl_buf_plus1 - 1, f->stamp_offset,
						      f->stamp, f->stamp_bytes) < 0)
				FAIL(nr_cl_error(), -1);
		}
		int deferred[128], n_deferred = 0;
		if (cl_enqueue_shadow_outs(sh_out, n_out, -1, deferred, &n_deferred, 128)) return -1;
		if (nr_cl_finish() < 0) FAIL(nr_cl_error(), -1);
		if (n_deferred > 0 && cl_sync_id_list_out(deferred, n_deferred)) return -1;
		if (f->a >= 0 && signal_timeline_sem(f->signal, f->signal_value) != 0) return -1;
		out->stage = 2;
		out->second_ms = frame_ms() - t0;
		uint32_t w[3];
		if (read_words(f->nonfinite, w, 1)) return -1;
		if (w[0]) out->status = 2;
		if (f->change >= 0) {
			if (read_words(f->change, w, 3)) return -1;
			if (delta_value(w, f->change_elements, f->change_count, 0, 0.0, &out->change) < 0)
				out->change_exact = 1;
		}
		if (nr_cl_timestamps(out->stamps, 4) != 0) return -1;
		double net_ns = nr_cl_last_mark_ms() * 1e6;
		if (net_ns < 0.0) net_ns = 0.0;
		double pre_ns = out->stamps[1] - out->stamps[0];
		if (pre_ns < 0.0) pre_ns = 0.0;
		if (skipped_pre) {
			out->stamps[1] = out->stamps[2] - net_ns;
			out->stamps[0] = out->stamps[1] - pre_ns;
			out->first_ms -= pre_ns / 1e6;
			if (out->first_ms < 0.0) out->first_ms = 0.0;
		} else {
			out->stamps[1] = out->stamps[2] - net_ns;
			out->stamps[0] = out->stamps[1] - pre_ns;
		}
		return 0;
	}
	batch.last_cl_ms = 0.0;
	if ((!skipped_pre && batch_add_graph(f->pre[h])) || batch_add_graph(f->net) || batch_add_graph(f->post[h]))
		return -1;
	if (f->a >= 0 && (frame_handover(1, f) || batch_add(frame_cb[1], 0))) { batch_clear(); return -1; }
	double t0 = frame_ms();
	if (xmx_batch_submit(-1, 0, f->signal, f->signal_value) < 0) return -1;
	out->stage = 2;
	out->second_ms = frame_ms() - t0;
	uint32_t w[3];
	if (read_words(f->nonfinite, w, 1)) return -1;
	if (w[0]) out->status = 2;
	if (f->change >= 0) {
		if (read_words(f->change, w, 3)) return -1;
		if (delta_value(w, f->change_elements, f->change_count, 0, 0.0, &out->change) < 0) out->change_exact = 1;
	}
	if (xmx_timestamps(out->stamps, 4)) return -1;
	if (skipped_pre) {
		double pre_ns = out->stamps[1] - out->stamps[0];
		double net_ns = batch.last_cl_ms * 1e6;
		if (pre_ns < 0.0) pre_ns = 0.0;
		if (net_ns < 0.0) net_ns = 0.0;
		out->stamps[1] = out->stamps[2] - net_ns;
		out->stamps[0] = out->stamps[1] - pre_ns;
		out->first_ms -= pre_ns / 1e6;
		if (out->first_ms < 0.0) out->first_ms = 0.0;
	}
	return 0;
}

int xmx_frame_second(const struct xmx_frame_args *f, int history, struct xmx_frame_result *out)
{
	return frame_second_impl(f, history, -1, out);
}

/* A whole frame: the first submission, the bars' check, the cut test's decision, the second.
 * For OpenCL network graphs, speculatively chain the predicted `pre[h_spec]` onto the first
 * Vulkan submission (saves one Vulkan submit + CPU fence wait on every steady frame). */
int xmx_frame_run(const struct xmx_frame_args *f, struct xmx_frame_result *out)
{
	if (!f || !out) FAIL("no frame", 0);
	memset(out, 0, sizeof *out);
	out->change = NAN;
	if (g.recording || batch.n) FAIL("a frame cannot run inside a recording or a submission", 0);
	if (g.prof) FAIL("a profiled frame is submitted alone", 0);
	if (frame_all_cl(f)) {
		static int single_submit = -1;
		if (single_submit < 0) {
			/* Default 0 avoids longer WDDM slices under async lag=2; set =1 to opt in. */
			const char *e = getenv("XMX_CL_SINGLE_SUBMIT");
			single_submit = (e && !strcmp(e, "1"));
		}
		if (f->a >= 0 && xmx_sem_wait(f->wait, f->wait_value, 10000000000ull))
			FAIL("wait for D3D12 input fence timed out", VK_TIMEOUT);
		nr_cl_timestamps_clear();
		int spec_pre = -1;
		int h_spec = (f->temporal && f->history_frames > 0 && f->game_reset != 1) ? 1 : 0;
		int pid = f->pre[h_spec];
		if (pid >= 0 && pid < MAX_GRAPHS && graphs[pid].cl_id_plus1 > 0)
			spec_pre = h_spec;
		int post_id = (spec_pre >= 0) ? f->post[spec_pre] : -1;
		if (single_submit && f->follow && spec_pre >= 0 &&
		    post_id >= 0 && post_id < MAX_GRAPHS && graphs[post_id].cl_id_plus1 > 0) {
			int sh_in[128], n_in = 0, sh_out[128], n_out = 0;
			int gids[4] = { f->first, pid, f->net, post_id };
			for (int i = 0; i < 4; i++) {
				for (int k = 0; k < graphs[gids[i]].n_sh_in; k++)
					add_unique_id(sh_in, &n_in, 128, graphs[gids[i]].sh_in[k]);
				for (int k = 0; k < graphs[gids[i]].n_sh_out; k++)
					add_unique_id(sh_out, &n_out, 128, graphs[gids[i]].sh_out[k]);
			}
			if (cl_sync_id_list_in(sh_in, n_in)) return -1;
			double t0 = frame_ms();
			if (nr_cl_graph_enqueue(graphs[f->first].cl_id_plus1 - 1) < 0)
				FAIL(nr_cl_error(), -1);
			if (nr_cl_graph_enqueue(graphs[pid].cl_id_plus1 - 1) < 0)
				FAIL(nr_cl_error(), -1);
			nr_cl_mark_time_start();
			if (nr_cl_graph_enqueue(graphs[f->net].cl_id_plus1 - 1) < 0)
				FAIL(nr_cl_error(), -1);
			nr_cl_mark_time_end();
			if (nr_cl_graph_enqueue(graphs[post_id].cl_id_plus1 - 1) < 0)
				FAIL(nr_cl_error(), -1);
			if (f->a >= 0 && f->stamp_bytes > 0) {
				if (nr_cl_enqueue_write_stamp(rbufs[f->b].cl_buf_plus1 - 1, f->stamp_offset,
							      f->stamp, f->stamp_bytes) < 0)
					FAIL(nr_cl_error(), -1);
			}
			int deferred[128], n_deferred = 0;
			if (cl_enqueue_shadow_outs(sh_out, n_out, f->region, deferred, &n_deferred, 128)) return -1;
			if (nr_cl_finish() < 0) FAIL(nr_cl_error(), -1);
			if (n_deferred > 0 && cl_sync_id_list_out(deferred, n_deferred)) return -1;
			double total_ms = frame_ms() - t0;
			uint32_t w[8];
			if (f->region >= 0) {
				if (read_words(f->region, w, 8)) return -1;
				for (int i = 0; i < 8; i++)
					if (w[i] != 0xffffffffu && (w[i] <= 2) != (i < 4)) {
						out->stage = 1;
						out->first_ms = total_ms;
						out->status = 1;
						return 0;
					}
			}
			double share, apart;
			if (read_words(f->share, w, 3)) return -1;
			if (delta_value(w, f->share_elements, f->share_count, 0, 0.0, &share) < 0 || !(share > 0)) {
				out->stage = 1;
				out->first_ms = total_ms;
				out->status = 3;
				return 0;
			}
			if (read_words(f->cut, w, 3)) return -1;
			if (delta_value(w, f->cut_elements, f->cut_count, 1, f->cut_limit * share, &apart) < 0) {
				out->stage = 1;
				out->first_ms = total_ms;
				out->status = 3;
				return 0;
			}
			out->cut = apart / share;
			int history = f->game_reset != 1 && (out->cut <= f->cut_limit || f->game_reset == 0);
			if (history != h_spec) {
				out->stage = 1;
				out->first_ms = total_ms;
				nr_cl_timestamps_clear();
				return frame_second_impl(f, history, -1, out);
			}
			if (f->a >= 0 && signal_timeline_sem(f->signal, f->signal_value) != 0) return -1;
			out->stage = 2;
			out->history = h_spec;
			if (read_words(f->nonfinite, w, 1)) return -1;
			if (w[0]) out->status = 2;
			if (f->change >= 0) {
				if (read_words(f->change, w, 3)) return -1;
				if (delta_value(w, f->change_elements, f->change_count, 0, 0.0, &out->change) < 0)
					out->change_exact = 1;
			}
			if (nr_cl_timestamps(out->stamps, 4) != 0) return -1;
			double net_ns = nr_cl_last_mark_ms() * 1e6;
			if (net_ns < 0.0) net_ns = 0.0;
			double pre_ns = out->stamps[1] - out->stamps[0];
			if (pre_ns < 0.0) pre_ns = 0.0;
			out->stamps[1] = out->stamps[2] - net_ns;
			out->stamps[0] = out->stamps[1] - pre_ns;
			double tail_ms = (out->stamps[3] >= out->stamps[0]) ? (out->stamps[3] - out->stamps[0]) / 1e6 : 0.0;
			out->first_ms = total_ms > tail_ms ? total_ms - tail_ms : 0.0;
			out->second_ms = (out->stamps[3] >= out->stamps[1]) ? (out->stamps[3] - out->stamps[1]) / 1e6 : 0.0;
			return 0;
		}
		int sh_in[128], n_in = 0, sh_out[128], n_out = 0;
		for (int k = 0; k < graphs[f->first].n_sh_in; k++)
			add_unique_id(sh_in, &n_in, 128, graphs[f->first].sh_in[k]);
		for (int k = 0; k < graphs[f->first].n_sh_out; k++)
			add_unique_id(sh_out, &n_out, 128, graphs[f->first].sh_out[k]);
		if (spec_pre >= 0) {
			for (int k = 0; k < graphs[pid].n_sh_in; k++)
				add_unique_id(sh_in, &n_in, 128, graphs[pid].sh_in[k]);
			for (int k = 0; k < graphs[pid].n_sh_out; k++)
				add_unique_id(sh_out, &n_out, 128, graphs[pid].sh_out[k]);
		}
		if (cl_sync_id_list_in(sh_in, n_in)) return -1;
		double t0 = frame_ms();
		if (nr_cl_graph_enqueue(graphs[f->first].cl_id_plus1 - 1) < 0)
			FAIL(nr_cl_error(), -1);
		if (spec_pre >= 0 && nr_cl_graph_enqueue(graphs[pid].cl_id_plus1 - 1) < 0)
			FAIL(nr_cl_error(), -1);
		int deferred[128], n_deferred = 0;
		if (cl_enqueue_shadow_outs(sh_out, n_out, f->region, deferred, &n_deferred, 128)) return -1;
		if (nr_cl_finish() < 0) FAIL(nr_cl_error(), -1);
		if (n_deferred > 0 && cl_sync_id_list_out(deferred, n_deferred)) return -1;
		out->stage = 1;
		out->first_ms = frame_ms() - t0;
		uint32_t w[8];
		if (f->region >= 0) {
			if (read_words(f->region, w, 8)) return -1;
			for (int i = 0; i < 8; i++)
				if (w[i] != 0xffffffffu && (w[i] <= 2) != (i < 4)) { out->status = 1; return 0; }
		}
		int history;
		if (f->follow) {
			double share, apart;
			if (read_words(f->share, w, 3)) return -1;
			if (delta_value(w, f->share_elements, f->share_count, 0, 0.0, &share) < 0 || !(share > 0)) {
				out->status = 3;
				return 0;
			}
			if (read_words(f->cut, w, 3)) return -1;
			if (delta_value(w, f->cut_elements, f->cut_count, 1, f->cut_limit * share, &apart) < 0) {
				out->status = 3;
				return 0;
			}
			out->cut = apart / share;
			history = f->game_reset != 1 && (out->cut <= f->cut_limit || f->game_reset == 0);
		} else {
			if (f->cut >= 0) {
				if (read_words(f->cut, w, 3)) return -1;
				if (delta_value(w, f->cut_elements, f->cut_count, 1, f->cut_limit, &out->cut) < 0) {
					out->status = 3;
					return 0;
				}
			}
			history = f->temporal && f->history_frames > 0 && out->cut <= f->cut_limit && f->game_reset != 1;
		}
		return frame_second_impl(f, history, spec_pre, out);
	}
	if (f->a >= 0 && (frame_handover(0, f) || batch_add(frame_cb[0], 0))) { batch_clear(); return -1; }
	if (batch_add_graph(f->first)) return -1;
	int spec_pre = -1;
	if (f->net >= 0 && f->net < MAX_GRAPHS && graphs[f->net].cl_id_plus1 > 0 && batch.n < MAX_BATCH) {
		int h_spec = (f->temporal && f->history_frames > 0 && f->game_reset != 1) ? 1 : 0;
		int pid = f->pre[h_spec];
		if (pid >= 0 && pid < MAX_GRAPHS && (graphs[pid].commands != VK_NULL_HANDLE || graphs[pid].cl_id_plus1 > 0)) {
			if (batch_add_graph(pid)) return -1;
			spec_pre = h_spec;
		}
	}
	double t0 = frame_ms();
	if (xmx_batch_submit(f->wait, f->wait_value, -1, 0) < 0) return -1;
	out->stage = 1;
	out->first_ms = frame_ms() - t0;
	uint32_t w[8];
	if (f->region >= 0) {
		if (read_words(f->region, w, 8)) return -1;
		for (int i = 0; i < 8; i++)
			if (w[i] != 0xffffffffu && (w[i] <= 2) != (i < 4)) { out->status = 1; return 0; }
	}
	int history;
	if (f->follow) {
		/* `GPUImageFollower._cut`: the share of the network's pixels whose motion is known, then this
		 * frame against the last one moved here over that share. A share only its float64 sum can say,
		 * a share of none (its test reads one more reduction) and an uncertain decision are the
		 * caller's (status 3). A game that said it did not start over keeps its history past the
		 * limit; one that said it did, never. */
		double share, apart;
		if (read_words(f->share, w, 3)) return -1;
		if (delta_value(w, f->share_elements, f->share_count, 0, 0.0, &share) < 0 || !(share > 0)) {
			out->status = 3;
			return 0;
		}
		if (read_words(f->cut, w, 3)) return -1;
		if (delta_value(w, f->cut_elements, f->cut_count, 1, f->cut_limit * share, &apart) < 0) {
			out->status = 3;
			return 0;
		}
		out->cut = apart / share;
		history = f->game_reset != 1 && (out->cut <= f->cut_limit || f->game_reset == 0);
	} else {
		if (f->cut >= 0) {
			if (read_words(f->cut, w, 3)) return -1;
			if (delta_value(w, f->cut_elements, f->cut_count, 1, f->cut_limit, &out->cut) < 0) {
				out->status = 3;
				return 0;
			}
		}
		history = f->temporal && f->history_frames > 0 && out->cut <= f->cut_limit && f->game_reset != 1;
	}
	return frame_second_impl(f, history, spec_pre, out);
}

/* ---- The steady frame's pipe in C (2026-11-28) ---------------------------------------------
 *
 * After the frame itself, what was left of the daemon's Python on a frame's path: taking the
 * request off the named pipe, checking it, picking the frame's graphs, keeping the history's state,
 * the reply and the log line. Once the daemon has answered a client's FRAME through the frame
 * in C, every request that is the same 144 bytes (the header and the packet: the same session, the
 * same shared buffers, the same extent; a D3D12 client's but for its fence value, its motion's frame
 * and its word on resets, 2026-11-29) asks for the same frame again, and nothing the daemon's
 * Python decides for it can have changed while the settings' files keep their stamps. So this
 * takes the daemon's pipe as `nr_pipe.NamedPipeServer.accept` uses it and answers such requests
 * here: it checks what the daemon checks each frame (the pipe's client is the packet's process,
 * that process still runs, the device is not lost, the settings' files are as the daemon read
 * them), picks the captured graphs by the history's parity as `_frame_in_c` does, runs the frame,
 * keeps the history's state, writes the reply and the daemon's own log line, and waits for the
 * next. Anything else goes back to the daemon with the bytes read so far: another request, a frame
 * that needs Python (the bars moved, the head not finite, the cut's float64 sum, a failure), and a
 * reply that could not be written. The daemon's one piece of work between requests, the clean-up
 * of a session whose process ended (`cleanup_stale`), is watched here too: between two frames, with
 * nothing read, the pipe goes back to the daemon only when one of `others` has ended, so no frame
 * waits on Python for it (2026-11-29; until then the first request after a second went back). The
 * layer's protocol is unchanged. */
struct xmx_serve_args {
	struct xmx_frame_args frame;          /* the frame's constant part; graphs and history set each frame */
	int first[2][2];                      /* by parity and by a history behind the frame; -1: Python's */
	int pre[2][2], post[2][2];            /* by parity and by the history kept */
	int cut_words, parity, history_frames;   /* the cut test's words; the history's state */
	unsigned char request[144];           /* the session's FRAME: its header and packet */
	unsigned pid;                         /* the packet's process, which must be the pipe's client */
	void *process;                        /* a SYNCHRONIZE handle of that process */
	const void *settings[2];              /* the settings' files (wide paths), or NULL */
	long long stamps[2];                  /* their last writes as os.stat's st_mtime_ns; -1: absent */
	const void *name;                     /* the pipe's name, for its next instances */
	unsigned backlog, buffer_size;
	void *listening;                      /* in and out: the instance the next client connects to */
	void *log;                            /* the daemon's standard output, or NULL */
	char head[128], middle[192], newline[4];   /* the log line around its numbers */
	void *others[2];                      /* SYNCHRONIZE handles of the daemon's other sessions' processes, or NULL */
	/* Protocol 3, a D3D12 client (2026-11-29). Each FRAME carries its fence value V (the packet's
	 * done_sem, request bytes 104-111), the frame its motion leads back to (driver_uuid's first 8,
	 * bytes 128-135) and its game's word on resets (byte 136); the rest of the 144 bytes is the
	 * session's, as a Vulkan client's are. The frame waits for V, signals V + 1 and stamps V. */
	int d3d12, motion_session, resets;    /* resets: the game's word decides its frames' history */
	int follow, share_words;              /* the table's frames with a history behind them follow the motion */
	unsigned long long value, answered;   /* in and out: the fence as the daemon last moved it, the frame last answered */
	int reason;                           /* out: 0 a request for the daemon, 1 a frame handed back by its status,
					       * 2 a frame answered whose reply was lost, 3 a frame whose own call failed,
					       * 4 between frames, nothing read: one of `others` has ended */
	unsigned got;                         /* the bytes of that request read here, in `bytes` */
	unsigned char bytes[144];
	void *connection;                     /* its connected instance, now the daemon's */
	unsigned served, error;               /* frames answered here; the reply's Win32 error */
	struct xmx_frame_result result;       /* the last frame's, answered or handed back */
	double last_total_ms, last_prep_ms;   /* the last answered frame's, as the daemon's line has them */
};

int xmx_serve_sizes(void) { return (int)sizeof(struct xmx_serve_args); }

/* One steady frame: 0 answered, 1 for the daemon before anything ran (a graph not captured), 2 handed
 * back after it began (`result`), -1 a failure inside it (`result.stage` says how far it got). */
static int serve_frame(struct xmx_serve_args *s)
{
	int p = s->parity & 1, behind = s->history_frames > 0;
	struct xmx_frame_args *f = &s->frame;
	if (s->first[p][behind] < 0 || s->pre[p][0] < 0 || s->post[p][0] < 0
	    || (f->temporal && (s->pre[p][1] < 0 || s->post[p][1] < 0))) return 1;
	f->first = s->first[p][behind];
	f->pre[0] = s->pre[p][0], f->pre[1] = s->pre[p][1];
	f->post[0] = s->post[p][0], f->post[1] = s->post[p][1];
	f->cut = behind ? s->cut_words : -1;
	f->follow = s->follow && behind && f->temporal;
	f->share = s->share_words;
	f->history_frames = s->history_frames;
	if (xmx_frame_run(f, &s->result)) return -1;
	if (s->result.status) return 2;
	/* As `_frame_in_c` after an answered frame: the buffers trade places, the history counts on. */
	if (!s->result.history) s->history_frames = 0;
	if (f->temporal) s->parity ^= 1, s->history_frames++;
	else s->history_frames = 0;
	return 0;
}

/* The same frame without the pipe, for the tests: as `serve_frame`. */
int xmx_serve_frame(struct xmx_serve_args *s)
{
	if (!s) FAIL("no frame to serve", 0);
	return serve_frame(s);
}

#ifdef _WIN32
static HANDLE serve_instance(const struct xmx_serve_args *s, int attempts)
{
	/* As `NamedPipeServer._make`: busy means every instance is in use for now. */
	for (int i = 0; i < attempts; i++) {
		HANDLE h = CreateNamedPipeW((LPCWSTR)s->name, PIPE_ACCESS_DUPLEX,
					    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
					    s->backlog, s->buffer_size, s->buffer_size, 0, NULL);
		if (h != INVALID_HANDLE_VALUE) return h;
		if (GetLastError() != ERROR_PIPE_BUSY) return NULL;
		Sleep(20u * (DWORD)(i + 1));
	}
	return NULL;
}

/* Up to `want` bytes; *got says how many came before the end of the request or an error. */
static void serve_read(HANDLE pipe, unsigned char *into, unsigned want, unsigned *got)
{
	*got = 0;
	while (*got < want) {
		DWORD n = 0;
		if (!ReadFile(pipe, into + *got, want - *got, &n, NULL) || !n) return;
		*got += n;
	}
}

/* os.stat's st_mtime_ns for a file, or -1 where there is none. */
static long long serve_stamp(const void *path)
{
	WIN32_FILE_ATTRIBUTE_DATA a;
	if (!GetFileAttributesExW((LPCWSTR)path, GetFileExInfoStandard, &a)) return -1;
	unsigned long long t = ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
	return (long long)(t - 116444736000000000ull) * 100;
}

/* The request is the session's FRAME again: its 144 bytes, but for a D3D12 client's own per frame. */
static int serve_same(const struct xmx_serve_args *s)
{
	if (!s->d3d12) return !memcmp(s->bytes, s->request, 144);
	return !memcmp(s->bytes, s->request, 104) && !memcmp(s->bytes + 112, s->request + 112, 16)
	       && !memcmp(s->bytes + 137, s->request + 137, 7);
}

/* A D3D12 client's FRAME as `unpack_packet` and `_frame_d3d12` take it, up to its fence value reached:
 * 1 with the frame's fence, stamp and game's word set, 0 where it is the daemon's (a value that does
 * not rise, a frame whose motion is not the table's, a queue that does not reach V in time). */
static int serve_d3d12(struct xmx_serve_args *s, int *reset_here)
{
	struct xmx_frame_args *f = &s->frame;
	unsigned long long v, before;
	memcpy(&v, s->bytes + 104, 8);
	memcpy(&before, s->bytes + 128, 8);
	unsigned flags = s->bytes[136], word = flags & ~4u;
	/* SHRUNK (4): the proxy made the frame smaller itself (its `shrink`), and the daemon ran the frame
	 * that armed these at render scale 1 with the graphs for it; a frame that says otherwise is of
	 * another kind, and the daemon's (2026-12-01). */
	if (!v || v >= 1ull << 62 || v <= s->value || (word != 0 && word != 2 && word != 3)
	    || (flags & 4u) != (s->request[136] & 4u))
		return 0;
	if (before && (before >= v || !s->motion_session)) return 0;
	/* The history follows the motion only onto the frame answered last (`_frame_d3d12`), and the
	 * table holds one kind of frame with a history behind it. */
	int moving = s->motion_session && before && before == s->answered;
	if (s->history_frames > 0 && f->temporal && moving != s->follow) return 0;
	if (xmx_sem_wait(f->wait, v, 10000000000ull)) return 0;
	f->wait_value = v, f->signal_value = v + 1;
	uint32_t stamp[4] = {0x5453524Eu, (uint32_t)v, (uint32_t)(v >> 32), 0};
	memcpy(f->stamp, stamp, sizeof stamp);
	f->stamp_bytes = sizeof stamp;
	f->game_reset = s->resets && (flags & 2) ? (int)(flags & 1) : -1;
	*reset_here = flags & 1;
	return 1;
}

/* What the daemon checks of a request before its frame, past its bytes. */
static int serve_steady(const struct xmx_serve_args *s, HANDLE pipe)
{
	ULONG client = 0;
	if (!GetNamedPipeClientProcessId(pipe, &client) || client != s->pid) return 0;
	if (!s->process || WaitForSingleObject((HANDLE)s->process, 0) != WAIT_TIMEOUT) return 0;
	if (g.lost) return 0;
	for (int i = 0; i < 2; i++)
		if (s->settings[i] && serve_stamp(s->settings[i]) != s->stamps[i]) return 0;
	return 1;
}
#endif

int xmx_serve(struct xmx_serve_args *s)
{
	if (!s) FAIL("no pipe to serve", 0);
	s->reason = 0, s->got = 0, s->served = 0, s->error = 0;
	s->connection = NULL;
#ifndef _WIN32
	FAIL("the steady frame's pipe is Windows' own", 0);
#else
	if (!s->name) FAIL("no pipe to serve", 0);
	for (;;) {
		/* Between frames: another session's process that ended is the daemon's to clean up. A handle
		 * the wait cannot read is the daemon's to judge, at its next request. */
		for (int i = 0; i < 2; i++)
			if (s->others[i] && WaitForSingleObject((HANDLE)s->others[i], 0) == WAIT_OBJECT_0) {
				s->reason = 4;
				return 0;
			}
		HANDLE pipe = (HANDLE)s->listening;
		s->listening = NULL;
		/* As `accept`: an instance made now when none was left listening, and its top-up after. */
		if (!pipe && !(pipe = serve_instance(s, 50))) FAIL("CreateNamedPipeW", (int)GetLastError());
		if (!ConnectNamedPipe(pipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
			DWORD e = GetLastError();
			CloseHandle(pipe);
			FAIL("ConnectNamedPipe", (int)e);
		}
		s->listening = serve_instance(s, 1);
		s->connection = pipe;
		s->got = 0;
		serve_read(pipe, s->bytes, 144, &s->got);
		if (!s->got) {
			/* Connected and closed without a byte: a status probe, as `receive` lets it be. */
			CloseHandle(pipe);
			s->connection = NULL;
			continue;
		}
		if (s->got < 144 || !serve_same(s) || !serve_steady(s, pipe)) return 0;
		double t0 = frame_ms();
		int reset_here = 0;
		if (s->d3d12 && !serve_d3d12(s, &reset_here)) return 0;
		/* The game's D3D12 queue signals input readiness after rendering and
		 * copying. Separate that wait from the daemon's work on a ready frame. */
		double ready = s->d3d12 && s->log ? frame_ms() : t0;
		int r = serve_frame(s);
		if (r == 1) return 0;
		if (r) { s->reason = r < 0 ? 3 : 1; return 0; }
		if (s->d3d12) s->value = s->frame.signal_value, s->answered = s->frame.wait_value;
		double t1 = frame_ms();
		const struct xmx_frame_result *res = &s->result;
		double pre = (res->stamps[1] - res->stamps[0]) / 1e6, net = (res->stamps[2] - res->stamps[1]) / 1e6;
		double post = (res->stamps[3] - res->stamps[2]) / 1e6;
		/* The reply as `GPUSharedTransport._reply`, its detail `network_us`. */
		uint32_t reply[4] = {0, 0, 0, 0};
		if (net > 0) {
			double us = nearbyint(net * 1000.0);
			reply[1] = us > 4294967295.0 ? 0xffffffffu : (uint32_t)us;
		}
		memcpy(&reply[2], s->request + 48, 8);
		DWORD wrote = 0;
		if (!WriteFile(pipe, reply, sizeof reply, &wrote, NULL) || wrote != sizeof reply) {
			s->error = GetLastError();
			s->reason = 2;
			return 0;
		}
		s->last_total_ms = t1 - t0;
		s->last_prep_ms = res->first_ms + pre;
		if (s->log) {
			/* `print_gpu_frame`'s line, its parts around the numbers made by the daemon. */
			char line[640], timing[80] = "";
			if (s->d3d12)
				snprintf(timing, sizeof timing, " ready_wait=%.3fms work=%.3fms", ready - t0, t1 - ready);
			int n = snprintf(line, sizeof line,
					 "%s%.3fs  change off  cut %.4f  gpu 0+%.0f+0ms  %s%.3fms compose=%.3fms history=%s%s%s%s joined c%s%s",
					 s->head, s->last_total_ms / 1000.0, res->cut, net, s->middle, s->last_prep_ms, post,
					 res->history ? (s->frame.follow ? "moved" : "still") : "none",
					 reset_here ? " game-reset" : "",
					 res->history && res->cut > s->frame.cut_limit ? " cut-over" : "",
					 s->d3d12 && (s->request[136] & 4u) ? " shrunk" : "", timing, s->newline);
			if (n > 0 && n < (int)sizeof line) WriteFile((HANDLE)s->log, line, (DWORD)n, &wrote, NULL);
		}
		CloseHandle(pipe);
		s->connection = NULL;
		s->served++;
	}
#endif
}

int xmx_graph_destroy(int id)
{
	if (g.resident_pending || g.external_pending) FAIL("resident submit still pending; graph retained", -1);
	if (id < 0 || id >= MAX_GRAPHS || (!graphs[id].commands && !graphs[id].cl_id_plus1)) return 0;
	if (graphs[id].cl_id_plus1 > 0) {
		nr_cl_graph_destroy(graphs[id].cl_id_plus1 - 1);
		graphs[id].cl_id_plus1 = 0;
	}
	if (graphs[id].commands) {
		vkFreeCommandBuffers(g.dev, g.cpool, 1, &graphs[id].commands);
		graphs[id].commands = VK_NULL_HANDLE;
	}
	free(graphs[id].kinds);
	graphs[id].kinds = NULL;
	free(graphs[id].sh_in);
	free(graphs[id].sh_out);
	graphs[id].sh_in = graphs[id].sh_out = NULL;
	graphs[id].n_sh_in = graphs[id].n_sh_out = 0;
	graphs[id].stamps = 0;
	return 0;
}
