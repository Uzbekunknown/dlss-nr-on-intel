/* nr_inproc.c — in-process D3D12 protocol-3 inference engine (work\nr_inproc.dll).
 * Mirrors src/daemon/nr_daemon.c's D3D12 GPU transport path without named-pipe IPC and
 * without writing to stdout/stderr. The GPU is checked before this is loaded, by
 * nr_daemon.exe --device-probe (nr_xess.c, inproc_gpu_passes). */
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef _CRT_SECURE_NO_WARNINGS
#    define _CRT_SECURE_NO_WARNINGS
#  endif
#  include <windows.h>
#endif

#include "nr_daemon_core.h"
#include "nr_image_c.h"
#include "nr_inproc.h"
#include "nr_net_c.h"
#include "nr_safetensors.h"
#include "nr_weights_c.h"
#include "xmx.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NR_INPROC_MAX_CTX 16
#define NR_INPROC_WAIT_NS 10000000000ULL

static volatile LONG g_inproc_live = 0;

struct inproc_ctx {
	int active;
	uint32_t pid;
	uint64_t session;
	uint32_t version;
	uint32_t width;
	uint32_t height;
	uint32_t format;
	uint64_t input_alloc;
	uint64_t output_alloc;
	uint64_t bytes;
	uint64_t input_memory;
	uint64_t output_memory;
	uint64_t ready_handle;
	int input_buf;
	int output_buf;
	int ready_sem;
	uint64_t input_addr;
	int motion_session;
	int resets;
	int usable;
	uint64_t value;
	uint64_t answered;
};

struct nr_inproc_engine {
	char work_dir[1024];
	char device_desc[256];
	int quiet;
	int game_resets;
	nr_inproc_log_fn log_cb;
	void *log_user;
	FILE *log_fp;

	struct nr_rt rt;
	struct nr_safetensors weights;
	struct nr_img_pipe img_pipe;
	char loaded_preset;
	int model_loaded;
	int rt_loaded;

	struct nr_settings_watcher watcher;
	uint64_t last_settings_ms;
	struct inproc_ctx contexts[NR_INPROC_MAX_CTX];
	struct inproc_ctx *active;
	char fallback[512];
};

static double now_seconds(void)
{
	static LARGE_INTEGER freq;
	LARGE_INTEGER t;
	if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart / (double)freq.QuadPart;
}

static int file_exists_utf8(const char *path)
{
	if (!path || !*path) return 0;
	wchar_t w[1024];
	if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 1024)) return 0;
	DWORD a = GetFileAttributesW(w);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static void inproc_log(struct nr_inproc_engine *eng, int to_cb, const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	if (n < 0) return;
	if ((size_t)n >= sizeof buf) buf[sizeof buf - 1] = '\0';
	if (to_cb && eng->log_cb) eng->log_cb(buf, eng->log_user);
	if (eng->log_fp) {
		fputs(buf, eng->log_fp);
		fputc('\n', eng->log_fp);
		fflush(eng->log_fp);
	}
}

static uint32_t ms_to_us_u32(double ms)
{
	if (!isfinite(ms) || ms <= 0.0) return 0u;
	double us = ms * 1000.0;
	if (us >= 4294967295.0) return 0xFFFFFFFFu;
	return (uint32_t)llround(us);
}

static const char *short_fmt_name(uint32_t fmt)
{
	switch (fmt) {
	case NR_VK_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
	case NR_VK_FORMAT_R8G8B8A8_SRGB:  return "RGBA8_sRGB";
	case NR_VK_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
	case NR_VK_FORMAT_B8G8R8A8_SRGB:  return "BGRA8_sRGB";
	default: return "FMT";
	}
}

static const char *backend_mode_name(int mode)
{
	if (mode == 2) return "opencl-fast";
	if (mode == 1) return "opencl-exact";
	return "vulkan";
}

static void set_reply(struct nr_gpu_reply *reply, uint64_t session, uint32_t status, uint32_t detail)
{
	reply->status = status;
	reply->detail = detail;
	reply->session_low = (uint32_t)(session & 0xFFFFFFFFu);
	reply->session_high = (uint32_t)(session >> 32);
}

static int load_model_for_preset(struct nr_inproc_engine *eng, char preset, char *err, size_t err_cap)
{
	char path[1200];
	if (nr_preset_weights_path(eng->work_dir, preset, path, sizeof path) != 0) {
		snprintf(err, err_cap, "unknown preset '%c'", preset);
		return -1;
	}
	if (!file_exists_utf8(path)) {
		snprintf(err, err_cap, "weights file not found: %.400s", path);
		return -1;
	}
	if (eng->model_loaded) {
		nr_img_pipe_free(&eng->img_pipe);
		nr_st_close(&eng->weights);
		eng->model_loaded = 0;
		eng->active = NULL;
	}
	if (nr_st_open(path, &eng->weights, err, err_cap) != 0) return -1;
	if (nr_img_pipe_init(&eng->img_pipe, &eng->rt, &eng->weights, err, err_cap) != 0) {
		nr_st_close(&eng->weights);
		return -1;
	}
	eng->loaded_preset = preset;
	eng->model_loaded = 1;
	return 0;
}

static void refresh_model_if_needed(struct nr_inproc_engine *eng)
{
	if (!eng->rt_loaded) return;
	if (eng->model_loaded && eng->watcher.preset == eng->loaded_preset) return;
	char err[512] = "";
	if (load_model_for_preset(eng, eng->watcher.preset, err, sizeof err) != 0) {
		inproc_log(eng, 1, "model: failed to load preset %c (%s); keeping %c",
			   eng->watcher.preset, err, eng->loaded_preset ? eng->loaded_preset : '?');
		eng->watcher.preset = eng->loaded_preset;
	} else if (!eng->quiet) {
		inproc_log(eng, 1, "model: preset %c loaded", eng->loaded_preset);
	}
}

static void print_frame_line(struct nr_inproc_engine *eng, uint32_t w, uint32_t h,
			     uint32_t fmt, float settings_scale, uint32_t version,
			     double total_s, int shrunk, int game_reset, double ready_wait_s)
{
	if (eng->quiet || !eng->log_fp) return;
	const struct nr_img_last *L = &eng->img_pipe.last;
	struct nr_frame_line f;
	memset(&f, 0, sizeof f);
	f.width = w;
	f.height = h;
	f.vk_format = (int)fmt;
	f.total_s = total_s;
	f.has_change = L->has_change;
	f.change = L->change;
	f.cut = L->cut;
	f.network_ms = L->network_ms;
	f.network_w = L->network_w;
	f.network_h = L->network_h;
	f.render_scale = (double)settings_scale;
	f.transport = nr_transport_name(version);
	f.prep_ms = L->preprocess_ms;
	f.compose_ms = L->compose_ms;
	f.history = L->history;
	f.motion = L->motion;
	f.game_reset = game_reset == 1;
	f.cut_over = L->cut_over;
	f.shrunk = shrunk;
	f.joined = L->joined;
	f.in_c = L->in_c;
	f.rows_skipped = (int)h - (L->crop.bottom - L->crop.top);
	f.columns_skipped = (int)w - (L->crop.right - L->crop.left);
	if (eng->img_pipe.interface_area > 0) {
		double share = (double)eng->img_pipe.interface_count / (double)eng->img_pipe.interface_area;
		f.has_interface = share <= NR_MASK_COVERAGE_LIMIT;
		f.interface_share = share;
	}
	char line[640];
	if (nr_format_frame_line(&f, line, sizeof line) >= 0) {
		if (ready_wait_s >= 0)
			fprintf(eng->log_fp, "%s ready_wait=%.3fms work=%.3fms\n",
				line, ready_wait_s * 1000.0, (total_s - ready_wait_s) * 1000.0);
		else
			fprintf(eng->log_fp, "%s\n", line);
		fflush(eng->log_fp);
	}
}

static struct inproc_ctx *find_ctx(struct inproc_ctx contexts[NR_INPROC_MAX_CTX],
				   uint32_t pid, uint64_t session)
{
	for (int i = 0; i < NR_INPROC_MAX_CTX; ++i) {
		if (contexts[i].active && contexts[i].pid == pid && contexts[i].session == session)
			return &contexts[i];
	}
	return NULL;
}

static int close_ctx_resources(struct inproc_ctx *ctx, char *err, size_t err_cap)
{
	int ok = 1;
	if (ctx->input_buf >= 0) {
		if (xmx_buf_destroy(ctx->input_buf) != 0) ok = 0;
		ctx->input_buf = -1;
	}
	if (ctx->output_buf >= 0) {
		if (xmx_buf_destroy(ctx->output_buf) != 0) ok = 0;
		ctx->output_buf = -1;
	}
	if (ctx->ready_sem >= 0) {
		if (xmx_sem_destroy(ctx->ready_sem) != 0) ok = 0;
		ctx->ready_sem = -1;
	}
	if (!ok && err && err_cap)
		snprintf(err, err_cap, "destroy external handle failed: %s", xmx_error());
	ctx->active = 0;
	return ok ? 0 : -1;
}

static int release_ctx(struct nr_inproc_engine *eng, struct inproc_ctx *ctx, char *err, size_t err_cap)
{
	/* Reset captured graphs and history BEFORE destroying imported buffers. */
	if (eng->active == ctx ||
	    (eng->model_loaded && eng->img_pipe.fg_valid &&
	     ((ctx->input_buf >= 0 && eng->img_pipe.fg_raw_buf == ctx->input_buf) ||
	      (ctx->output_buf >= 0 && eng->img_pipe.fg_out_buf == ctx->output_buf)))) {
		if (eng->model_loaded)
			nr_img_pipe_reset_history(&eng->img_pipe);
		if (eng->active == ctx)
			eng->active = NULL;
	}
	return close_ctx_resources(ctx, err, err_cap);
}

static void drop_history(struct nr_inproc_engine *eng)
{
	if (eng->model_loaded)
		nr_img_pipe_reset_history(&eng->img_pipe);
	eng->active = NULL;
}

static void decline_said(struct nr_inproc_engine *eng, const char *reason)
{
	drop_history(eng);
	if (strcmp(eng->fallback, reason) != 0) {
		snprintf(eng->fallback, sizeof eng->fallback, "%s", reason);
		inproc_log(eng, 1, "GPU shared transport fallback: %s", reason);
	}
}

static int d3d12_reached(struct inproc_ctx *ctx, uint64_t v, char *err, size_t err_cap)
{
	if (v <= ctx->value) {
		ctx->usable = 0;
		snprintf(err, err_cap, "a D3D12 frame's fence value must rise");
		return -1;
	}
	int waited = xmx_sem_wait(ctx->ready_sem, v, NR_INPROC_WAIT_NS);
	if (waited) {
		ctx->usable = 0;
		if (waited < 0) snprintf(err, err_cap, "D3D12 fence wait: %s", xmx_error());
		else snprintf(err, err_cap, "the game's queue never reached the frame's fence value");
		return -1;
	}
	return 0;
}

static int d3d12_pass(struct inproc_ctx *ctx, uint64_t v, char *err, size_t err_cap)
{
	if (d3d12_reached(ctx, v, err, err_cap) != 0) return -1;
	if (xmx_sem_pass(ctx->ready_sem, v, v + 1ULL)) {
		ctx->usable = 0;
		snprintf(err, err_cap, "D3D12 fence pass: %s", xmx_error());
		return -1;
	}
	ctx->value = v + 1ULL;
	return 0;
}

static int release_failed_ownership(struct nr_gpu_ownership *own)
{
	if (!own || !own->enabled || !own->acquired || own->released || xmx_device_lost())
		return 0;
	int rc = (own->signal_sem >= 0 && own->signal_value > 0ULL)
		? xmx_external_release_at(own->external_a, own->external_b, own->signal_sem,
					  own->signal_value, 0ULL, NULL, 0u)
		: xmx_external_release(own->external_a, own->external_b, own->signal_sem);
	own->released = 1;
	return rc ? -1 : 0;
}

static void frame_failed(struct nr_inproc_engine *eng, struct inproc_ctx *ctx, uint64_t v,
			 int reached, struct nr_gpu_ownership *own)
{
	ctx->usable = 0;
	ctx->answered = 0ULL;
	drop_history(eng);
	if (own && own->released && ctx->value < v + 1ULL)
		ctx->value = v + 1ULL;
	if (!reached || xmx_device_lost() || ctx->value > v)
		return;
	int rc = (own && own->acquired && !own->released)
		? release_failed_ownership(own)
		: (xmx_sem_pass(ctx->ready_sem, v, v + 1ULL) ? -1 : 0);
	if (rc == 0) ctx->value = v + 1ULL;
}

static int frame_release(struct inproc_ctx *ctx, struct nr_gpu_ownership *own, uint64_t v,
			 char *err, size_t err_cap)
{
	if (own->released) return 0;
	int rc = own->acquired
		? xmx_external_release_at(ctx->input_buf, ctx->output_buf, ctx->ready_sem, v + 1ULL,
					  own->stamp_offset, (const char *)own->stamp,
					  own->stamp_bytes)
		: xmx_sem_pass(ctx->ready_sem, v, v + 1ULL);
	if (rc) {
		snprintf(err, err_cap, "GPU output ownership release: %s", xmx_error());
		return -1;
	}
	own->acquired = 1;
	own->released = 1;
	return 0;
}

static int handle_hello(struct nr_inproc_engine *eng, const struct nr_gpu_packet *pkt,
			struct nr_gpu_reply *reply, char *err, size_t err_cap)
{
	if (!xmx_external_available()) {
		snprintf(err, err_cap, "external Vulkan/D3D12 memory unavailable on this device");
		set_reply(reply, pkt->session, NR_GPU_UNSUPPORTED, 0u);
		return 1;
	}
	uint8_t luid[8];
	if (xmx_device_luid(luid) != 0 || memcmp(luid, pkt->device_uuid, 8) != 0) {
		snprintf(err, err_cap, "D3D12 adapter LUID mismatch");
		set_reply(reply, pkt->session, NR_GPU_UNSUPPORTED, 0u);
		return 1;
	}
	struct nr_live_settings hello_live = eng->watcher.live;
	if (nr_gpu_shrunk(pkt)) hello_live.render_scale = 1.0f;
	if (!nr_img_pipe_supported(&eng->img_pipe, (int)pkt->width, (int)pkt->height,
				   (int)pkt->format, &hello_live, 0, 0, err, err_cap)) {
		set_reply(reply, pkt->session, NR_GPU_UNSUPPORTED, 0u);
		return 1;
	}
	struct inproc_ctx *existing = find_ctx(eng->contexts, pkt->pid, pkt->session);
	if (existing) {
		if (!existing->usable || existing->version != pkt->version ||
		    existing->width != pkt->width || existing->height != pkt->height ||
		    existing->format != pkt->format || existing->input_memory != pkt->input_memory ||
		    existing->output_memory != pkt->output_memory) {
			snprintf(err, err_cap, existing->usable
				 ? "GPU request metadata does not match imported session"
				 : "GPU imported session requires cleanup before reuse");
			set_reply(reply, pkt->session, NR_GPU_FAILURE, 0u);
			return 1;
		}
		set_reply(reply, pkt->session, NR_GPU_SUCCESS, (uint32_t)GetCurrentProcessId());
		return 1;
	}
	int slot_idx = -1;
	for (int i = 0; i < NR_INPROC_MAX_CTX; ++i) {
		if (!eng->contexts[i].active) { slot_idx = i; break; }
	}
	if (slot_idx < 0) {
		snprintf(err, err_cap, "too many active GPU sessions");
		set_reply(reply, pkt->session, NR_GPU_FAILURE, 0u);
		return 1;
	}
	struct inproc_ctx ctx;
	memset(&ctx, 0, sizeof ctx);
	ctx.input_buf = -1;
	ctx.output_buf = -1;
	ctx.ready_sem = -1;
	ctx.pid = pkt->pid;
	ctx.session = pkt->session;
	ctx.version = pkt->version;
	ctx.width = pkt->width;
	ctx.height = pkt->height;
	ctx.format = pkt->format;
	ctx.input_alloc = pkt->input_alloc;
	ctx.output_alloc = pkt->output_alloc;
	ctx.bytes = pkt->bytes;
	ctx.input_memory = pkt->input_memory;
	ctx.output_memory = pkt->output_memory;
	ctx.ready_handle = pkt->ready_sem;
	ctx.usable = 1;

	ctx.input_buf = xmx_buf_import_d3d12(pkt->pid, pkt->input_memory, pkt->input_alloc);
	ctx.output_buf = xmx_buf_import_d3d12(pkt->pid, pkt->output_memory, pkt->output_alloc);
	ctx.ready_sem = xmx_sem_import_d3d12(pkt->pid, pkt->ready_sem);
	if (ctx.input_buf < 0 || ctx.output_buf < 0 || ctx.ready_sem < 0) {
		snprintf(err, err_cap, "D3D12 import failed: %s", xmx_error());
		(void)close_ctx_resources(&ctx, NULL, 0);
		set_reply(reply, pkt->session, xmx_device_lost() ? NR_GPU_FAILURE : NR_GPU_UNSUPPORTED, 0u);
		return xmx_device_lost() ? 0 : 1;
	}
	ctx.input_addr = xmx_buf_address(ctx.input_buf);
	if (nr_gpu_carries_motion(pkt) && ctx.input_addr != 0ULL)
		ctx.motion_session = 1;
	ctx.active = 1;
	if (eng->active == &eng->contexts[slot_idx]) {
		drop_history(eng);
	}
	eng->contexts[slot_idx] = ctx;
	set_reply(reply, pkt->session, NR_GPU_SUCCESS, (uint32_t)GetCurrentProcessId());
	if (!eng->quiet) {
		inproc_log(eng, 1, "gpu: imported in-process D3D12 session %llu (%ux%u %s)",
			   (unsigned long long)pkt->session, pkt->width, pkt->height,
			   short_fmt_name(pkt->format));
	}
	return 1;
}

static int handle_release(struct nr_inproc_engine *eng, const struct nr_gpu_packet *pkt,
			  struct nr_gpu_reply *reply, char *err, size_t err_cap)
{
	struct inproc_ctx *ctx = find_ctx(eng->contexts, pkt->pid, pkt->session);
	if (!ctx) {
		snprintf(err, err_cap, "RELEASE for unknown GPU session %llu",
			 (unsigned long long)pkt->session);
		set_reply(reply, pkt->session, NR_GPU_FAILURE, 0u);
		return 1;
	}
	int rc = release_ctx(eng, ctx, err, err_cap);
	set_reply(reply, pkt->session, rc == 0 ? NR_GPU_SUCCESS : NR_GPU_FAILURE, 0u);
	if (!eng->quiet && rc == 0) {
		inproc_log(eng, 1, "gpu: released in-process session %llu",
			   (unsigned long long)pkt->session);
	}
	return xmx_device_lost() ? 0 : 1;
}

static int handle_frame(struct nr_inproc_engine *eng, const struct nr_gpu_packet *pkt,
			struct nr_gpu_reply *reply, char *err, size_t err_cap)
{
	uint64_t v = pkt->done_sem;
	struct inproc_ctx *ctx = find_ctx(eng->contexts, pkt->pid, pkt->session);
	if (!ctx) {
		snprintf(err, err_cap, "GPU frame has no matching imported session");
		set_reply(reply, pkt->session, NR_GPU_FAILURE, 0u);
		return 1;
	}
	if (ctx->version != pkt->version || ctx->width != pkt->width ||
	    ctx->height != pkt->height || ctx->format != pkt->format ||
	    ctx->input_alloc != pkt->input_alloc || ctx->output_alloc != pkt->output_alloc ||
	    ctx->input_memory != pkt->input_memory || ctx->output_memory != pkt->output_memory ||
	    ctx->ready_handle != pkt->ready_sem) {
		snprintf(err, err_cap, "GPU request metadata does not match imported session");
		set_reply(reply, pkt->session, NR_GPU_FAILURE, 0u);
		return 1;
	}

	struct nr_live_settings frame_live = eng->watcher.live;
	int shrunk = nr_gpu_shrunk(pkt);
	if (shrunk) frame_live.render_scale = 1.0f;
	if (!nr_img_pipe_supported(&eng->img_pipe, (int)pkt->width, (int)pkt->height,
				   (int)pkt->format, &frame_live, 0, 0, err, err_cap)) {
		char reason[512];
		snprintf(reason, sizeof reason, "%s", err);
		if (d3d12_pass(ctx, v, err, err_cap) != 0) {
			set_reply(reply, pkt->session, NR_GPU_FAILURE, 0u);
			return xmx_device_lost() ? 0 : 1;
		}
		decline_said(eng, reason);
		set_reply(reply, pkt->session, NR_GPU_UNSUPPORTED, 0u);
		return 1;
	}
	eng->fallback[0] = '\0';
	if (!ctx->usable) {
		(void)d3d12_pass(ctx, v, err, err_cap);
		snprintf(err, err_cap, "GPU frame has no matching imported session");
		set_reply(reply, pkt->session, NR_GPU_FAILURE, 0u);
		return xmx_device_lost() ? 0 : 1;
	}
	if (eng->active != ctx) {
		drop_history(eng);
		eng->active = ctx;
	}

	double started = now_seconds();
	if (d3d12_reached(ctx, v, err, err_cap) != 0) {
		frame_failed(eng, ctx, v, 0, NULL);
		set_reply(reply, pkt->session, NR_GPU_FAILURE, 0u);
		return xmx_device_lost() ? 0 : 1;
	}
	double ready_wait_s = now_seconds() - started;

	if (!ctx->motion_session && nr_gpu_carries_motion(pkt) && ctx->input_addr != 0ULL)
		ctx->motion_session = 1;
	uint64_t motion_addr = 0ULL;
	uint64_t before = nr_gpu_motion_from(pkt);
	if (ctx->motion_session && before != 0ULL && before == ctx->answered && ctx->input_addr != 0ULL)
		motion_addr = ctx->input_addr + pkt->bytes;
	int game_reset = -1;
	if (eng->game_resets && nr_gpu_tells_resets(pkt)) {
		ctx->resets = 1;
		game_reset = nr_gpu_reset_at(pkt) ? 1 : 0;
	}
	int reset_here = nr_gpu_reset_at(pkt) ? 1 : 0;

	struct nr_gpu_ownership own;
	memset(&own, 0, sizeof own);
	own.enabled = 1;
	own.external_a = ctx->input_buf;
	own.external_b = ctx->output_buf;
	own.wait_sem = ctx->ready_sem;
	own.wait_value = v;
	own.signal_sem = ctx->ready_sem;
	own.signal_value = v + 1ULL;
	struct nr_gpu_stamp stamp;
	stamp.magic = NR_GPU_STAMP_MAGIC;
	stamp.frame_low = (uint32_t)(v & 0xFFFFFFFFu);
	stamp.frame_high = (uint32_t)(v >> 32);
	stamp.reserved = 0u;
	own.stamp_offset = pkt->bytes;
	own.stamp_bytes = (uint32_t)sizeof stamp;
	memcpy(own.stamp, &stamp, sizeof stamp);

	int res_buf = -1;
	int rc = nr_img_pipe_process(&eng->img_pipe, ctx->input_buf,
				     (int)pkt->width, (int)pkt->height, (int)pkt->format,
				     &frame_live, motion_addr, ctx->output_buf,
				     game_reset, ctx->motion_session, &own,
				     &res_buf, err, err_cap);
	if (rc == 0) rc = frame_release(ctx, &own, v, err, err_cap);
	if (rc != 0) {
		frame_failed(eng, ctx, v, 1, &own);
		set_reply(reply, pkt->session, NR_GPU_FAILURE, 0u);
		return xmx_device_lost() ? 0 : 1;
	}
	ctx->value = v + 1ULL;
	ctx->answered = v;
	double total_s = now_seconds() - started;
	uint32_t net_us = ms_to_us_u32(eng->img_pipe.last.network_ms);
	set_reply(reply, pkt->session, NR_GPU_SUCCESS, net_us);
	print_frame_line(eng, pkt->width, pkt->height, pkt->format,
			 eng->watcher.live.render_scale, pkt->version,
			 total_s, shrunk, reset_here, ready_wait_s);
	return 1;
}

NR_INPROC_API nr_inproc_engine *nr_inproc_create(const struct nr_inproc_config *cfg,
						 char *err, size_t err_cap)
{
	if (err && err_cap) err[0] = '\0';
	if (!cfg || cfg->abi_version != NR_INPROC_ABI_VERSION || !cfg->work_dir || !cfg->work_dir[0]) {
		if (err && err_cap) snprintf(err, err_cap, "invalid nr_inproc config");
		return NULL;
	}
	if (InterlockedCompareExchange(&g_inproc_live, 1, 0) != 0) {
		if (err && err_cap) snprintf(err, err_cap, "an in-process engine is already active");
		return NULL;
	}
	struct nr_inproc_engine *eng = (struct nr_inproc_engine *)calloc(1, sizeof *eng);
	if (!eng) {
		InterlockedExchange(&g_inproc_live, 0);
		if (err && err_cap) snprintf(err, err_cap, "out of memory");
		return NULL;
	}
	nr_copy_cut(eng->work_dir, sizeof eng->work_dir, cfg->work_dir);
	eng->quiet = cfg->quiet ? 1 : 0;
	eng->game_resets = cfg->game_resets ? 1 : 0;
	eng->log_cb = cfg->log_cb;
	eng->log_user = cfg->log_user;
	for (int i = 0; i < NR_INPROC_MAX_CTX; ++i) {
		eng->contexts[i].input_buf = -1;
		eng->contexts[i].output_buf = -1;
		eng->contexts[i].ready_sem = -1;
	}
	if (cfg->log_path && cfg->log_path[0]) {
		wchar_t wlog[1024];
		if (MultiByteToWideChar(CP_UTF8, 0, cfg->log_path, -1, wlog, 1024))
			eng->log_fp = _wfopen(wlog, L"ab");
		(void)xmx_log_to(cfg->log_path);   /* libxmx's own lines, as a daemon's stderr has them */
	}

	double load_started = now_seconds();
	char local_err[512] = "";
	if (nr_rt_init(&eng->rt, eng->work_dir, local_err, sizeof local_err) != 0) {
		if (err && err_cap) snprintf(err, err_cap, "%s", local_err);
		inproc_log(eng, 1, "in-process runtime init failed: %s", local_err);
		nr_inproc_destroy(eng);
		return NULL;
	}
	eng->rt_loaded = 1;

	struct nr_live_settings defaults;
	nr_live_settings_default(&defaults);
	char preset = (cfg->default_preset == 'B' || cfg->default_preset == 'b') ? 'B' : 'A';
	const char *settings_path = (cfg->settings_path && cfg->settings_path[0]) ? cfg->settings_path : "";
	nr_settings_watcher_init(&eng->watcher, &defaults, preset, settings_path);
	(void)nr_settings_watcher_refresh(&eng->watcher, 1);
	eng->last_settings_ms = GetTickCount64();

	if (load_model_for_preset(eng, eng->watcher.preset, local_err, sizeof local_err) != 0) {
		if (eng->watcher.preset != 'A' &&
		    load_model_for_preset(eng, 'A', local_err, sizeof local_err) == 0) {
			inproc_log(eng, 1, "model: preset %c unavailable; fell back to A", eng->watcher.preset);
			eng->watcher.preset = 'A';
		} else {
			if (err && err_cap) snprintf(err, err_cap, "%s", local_err);
			inproc_log(eng, 1, "in-process weights/model load failed: %s", local_err);
			nr_inproc_destroy(eng);
			return NULL;
		}
	}

	int cl_mode = xmx_opencl_mode();
	int cl_img = xmx_opencl_image();
	const char *bname = backend_mode_name(cl_mode);
	const char *img_name = cl_img ? "on" : "off";
	if (cl_mode > 0)
		snprintf(eng->device_desc, sizeof eng->device_desc, "%s (%s, img=%s)",
			 xmx_device(), bname, img_name);
	else
		snprintf(eng->device_desc, sizeof eng->device_desc, "%s (vulkan)", xmx_device());

	struct nr_topology topo;
	char topo_err[256] = "";
	inproc_log(eng, 1, "model ready in %.1fs on %s", now_seconds() - load_started, xmx_device());
	if (nr_topology_from_safetensors(&eng->weights, &topo, topo_err, sizeof topo_err) == 0)
		inproc_log(eng, 1, "network preset %c, %d blocks", eng->loaded_preset, topo.block_count);
	inproc_log(eng, 1, "in-process engine: preset %c (%s), backend=%s, img=%s",
		   eng->loaded_preset, eng->watcher.live.profile, bname, img_name);
	return eng;
}

NR_INPROC_API int nr_inproc_exchange(nr_inproc_engine *eng,
				     const struct nr_gpu_packet *pkt,
				     struct nr_gpu_reply *reply)
{
	if (reply) memset(reply, 0, sizeof *reply);
	if (!eng || !pkt || !reply) return 0;
	set_reply(reply, pkt->session, NR_GPU_FAILURE, 0u);

	struct nr_gpu_header hdr = { NR_GPU_MAGIC, pkt->width, pkt->height, pkt->format };
	char err[512] = "";
	if (nr_gpu_packet_validate(&hdr, pkt, err, sizeof err) != 0) {
		inproc_log(eng, 1, "frame rejected/failed; game keeps original: %s", err);
		return 1;
	}
	if (pkt->version != NR_GPU_D3D12_VERSION) {
		inproc_log(eng, 1, "frame rejected/failed; game keeps original: in-process engine supports D3D12 protocol 3 only");
		set_reply(reply, pkt->session, NR_GPU_UNSUPPORTED, 0u);
		return 1;
	}

	uint64_t now_ms = GetTickCount64();
	if (pkt->action == NR_GPU_HELLO || now_ms - eng->last_settings_ms >= 100) {
		eng->last_settings_ms = now_ms;
		if (nr_settings_watcher_refresh(&eng->watcher, 1))
			refresh_model_if_needed(eng);
	}

	int ok = 1;
	if (pkt->action == NR_GPU_HELLO) {
		ok = handle_hello(eng, pkt, reply, err, sizeof err);
	} else if (pkt->action == NR_GPU_RELEASE) {
		ok = handle_release(eng, pkt, reply, err, sizeof err);
	} else if (pkt->action == NR_GPU_FRAME) {
		ok = handle_frame(eng, pkt, reply, err, sizeof err);
	} else {
		snprintf(err, sizeof err, "unknown GPU control action %u", pkt->action);
	}

	if (err[0] && !eng->quiet)
		inproc_log(eng, pkt->action != NR_GPU_FRAME || reply->status == NR_GPU_FAILURE,
			   "frame rejected/failed; game keeps original: %s", err);
	if (!ok) {
		inproc_log(eng, 1, "GPU lost in-process: %s", xmx_error());
		return 0;
	}
	return 1;
}

NR_INPROC_API void nr_inproc_destroy(nr_inproc_engine *eng)
{
	if (!eng) return;
	if (eng->model_loaded) {
		nr_img_pipe_free(&eng->img_pipe);
		nr_st_close(&eng->weights);
		eng->model_loaded = 0;
	}
	eng->active = NULL;
	for (int i = 0; i < NR_INPROC_MAX_CTX; ++i) {
		if (eng->contexts[i].active)
			(void)close_ctx_resources(&eng->contexts[i], NULL, 0);
	}
	nr_settings_watcher_free(&eng->watcher);
	if (eng->log_fp) {
		fclose(eng->log_fp);
		eng->log_fp = NULL;
	}
	free(eng);
	InterlockedExchange(&g_inproc_live, 0);
}

NR_INPROC_API const char *nr_inproc_device(const nr_inproc_engine *eng)
{
	return eng ? eng->device_desc : "";
}
