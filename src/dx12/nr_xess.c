/* nr_xess.c — a libxess.dll in front of Intel's, so that NR works on the game's frame before
 * its interface is drawn, in the game's own D3D12: no DXVK or VKD3D.
 *
 * Where. With mode=after (the default) NR runs on XeSS's output: the scene upscaled, before
 * the game's post-processing and interface. With mode=before it runs on the colour XeSS is
 * about to upscale, where NVIDIA's own pipeline runs the network (notes/phase37), at a
 * fraction of the cost. There, though, XeSS's temporal accumulation takes NR's detail, redrawn
 * a little differently each frame at each jitter, for change it should not trust or for noise
 * it should average: halos and trails round moving edges, worse the further XeSS upscales
 * (Hogwarts, 2026-10-28).
 *
 * How, with mode=after or before. The game calls xessD3D12Execute with a command list it
 * is still recording, and nothing in a D3D12 list can wait for another API. So the list is
 * cut there (nr_xess_split.cpp, after DLSSNR-AMD), after XeSS's work or before it: the first
 * half copies the frame into a buffer the daemon shares (ENCODE in nr_xess.hlsl) and is
 * closed; when the game executes the list, its queue signals a shared fence, the daemon runs
 * the network on that frame on the GPU and signals the next value (protocol 3,
 * src/layer/nr_gpu_wire.h), and the queue waits for it before the continuation, where COMPOSE
 * adds NR's change to the frame: to XeSS's output, or to the colour XeSS then upscales. NR's
 * answer lands on its own frame; nothing is carried along motion.
 *
 * How, with mode=carry, as it was before the cut. The frame does not exist yet when the call
 * is made. Ahead of XeSS's own work on that list this file records a copy of the colour into
 * a buffer the CPU can read, and a marker the GPU writes once the copy is done. A worker
 * thread waits for the marker, sends the frame to the daemon over the layer's own pipe
 * protocol and keeps NR's *change*, its answer minus what it was given. Every later
 * execute adds the newest change to the colour in a compute pass and hands XeSS that
 * instead. The change is a few frames old when it lands, so it is read where the game's
 * own motion vectors say each surface was on the frame NR was given: a tracker per frame
 * in flight follows them back, one frame at a time (nr_xess.hlsl).
 *
 * The scene colour is linear HDR, and the network was trained on a display-referred
 * sRGB picture. The frame NR sees is src/ref/nr_display.py's proxy of it — a soft knee on
 * luminance above 0.75 of `white` — and the change goes back through the same ratio, in
 * nr_xess.hlsl. A game that upscales after its tone map hands over a picture 8 bits a channel,
 * display-referred already: NR is given its bytes, and the answer's take their place
 * (`display_kind`, mode=after and mode=before).
 *
 * Every other export jumps straight to the original, renamed libxess_nr_orig.dll beside
 * this one (gen_xess_exports.py). Settings are read from nr-xess.txt beside it, and what
 * happens is written to nr-xess.log there.
 */
#define _CRT_SECURE_NO_WARNINGS
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../ipc/nr_transport.h"
#include "../ipc/nr_gpu_d3d12.h"
#include "../ipc/nr_gpu_rpc.h"
#include "../ipc/nr_inproc.h"
#include "nr_xess_split.h"
/* nr_xess.hlsl, compiled by fxc once for each pass, each with the root signature */
#include "nr_xess_clear.h"
#include "nr_xess_claim.h"
#include "nr_xess_track.h"
#include "nr_xess_match.h"
#include "nr_xess_reduce.h"
#include "nr_xess_apply.h"
#include "nr_xess_encode.h"
#include "nr_xess_motion.h"
#include "nr_xess_compose.h"
#include "nr_xess_capture.h"
#include "nr_xess_depth.h"
#include "nr_xess_carrier.h"
#include "nr_xess_lay.h"
#include "nr_xess_shrink.h"
#include "nr_xess_spread.h"
#include "nr_xess_shrink_texture.h"
#include "nr_xess_spread_texture.h"
#include "nr_xess_harvest_async.h"
#include "nr_xess_track_async.h"
#include "nr_xess_spread_async.h"
#include "nr_xess_spread_async_texture.h"
#ifndef NR_XESS_TEST
#ifndef NR_PROXY_FFX            /* nr_ffx.c builds this file into a DLL of FidelityFX's exports */
#include "nr_xess_exports.h"
#endif
#ifndef NR_OPTI_PLUGIN          /* nr_opti.c's settings are a tab of OptiScaler's menu, not the panel */
#define NR_PROXY_PANEL
#include "nr_xess_panel.h"
#endif
#endif

/* ---- The XeSS SDK's types, as far as this file reads them (xess.h, xess_d3d12.h) ---- */

typedef struct _xess_context_handle_t *xess_context_handle_t;
typedef int xess_result_t;
#define XESS_RESULT_ERROR_CANT_LOAD_LIBRARY (-11)
typedef struct { uint32_t x, y; } xess_2d_t;

typedef struct {
	xess_2d_t outputResolution;
	int qualitySetting;
	uint32_t initFlags;
	uint32_t creationNodeMask;
	uint32_t visibleNodeMask;
	ID3D12Heap *pTempBufferHeap;
	uint64_t bufferHeapOffset;
	ID3D12Heap *pTempTextureHeap;
	uint64_t textureHeapOffset;
	ID3D12PipelineLibrary *pPipelineLibrary;
} xess_d3d12_init_params_t;

typedef struct {
	ID3D12Resource *pColorTexture;
	ID3D12Resource *pVelocityTexture;
	ID3D12Resource *pDepthTexture;
	ID3D12Resource *pExposureScaleTexture;
	ID3D12Resource *pResponsivePixelMaskTexture;
	ID3D12Resource *pOutputTexture;
	float jitterOffsetX;
	float jitterOffsetY;
	float exposureScale;
	uint32_t resetHistory;
	uint32_t inputWidth;
	uint32_t inputHeight;
	xess_2d_t inputColorBase;
	xess_2d_t inputMotionVectorBase;
	xess_2d_t inputDepthBase;
	xess_2d_t inputResponsiveMaskBase;
	xess_2d_t reserved0;
	xess_2d_t outputColorBase;
	ID3D12DescriptorHeap *pDescriptorHeap;
	uint32_t descriptorHeapOffset;
} xess_d3d12_execute_params_t;

_Static_assert(sizeof(xess_d3d12_execute_params_t) == 136,
	       "xess_d3d12_execute_params_t is 136 bytes in every XeSS SDK since 1.0");

typedef xess_result_t (*execute_fn)(xess_context_handle_t, ID3D12GraphicsCommandList *,
				    const xess_d3d12_execute_params_t *);
typedef xess_result_t (*init_fn)(xess_context_handle_t, const xess_d3d12_init_params_t *);
typedef xess_result_t (*scale_fn)(xess_context_handle_t, float, float);
typedef xess_result_t (*create_context_fn)(ID3D12Device *, xess_context_handle_t *);
typedef xess_result_t (*destroy_context_fn)(xess_context_handle_t);
#define XESS_INIT_FLAG_HIGH_RES_MV 1u
#define XESS_INIT_FLAG_INVERTED_DEPTH 2u
#define XESS_INIT_FLAG_USE_NDC_VELOCITY 16u
#define XESS_INIT_FLAG_JITTERED_MV 128u

static execute_fn real_execute;
static init_fn real_init;
static scale_fn real_velocity_scale, real_jitter_scale;
/* mode=deferred's own context: XeSS's, made beside the game's (NULL where there is no XeSS, as
 * under FSR 3.1) */
static create_context_fn real_create_context;
static destroy_context_fn real_destroy_context;

/* What the game told XeSS about its inputs; one context at a time is all a game uses. */
static struct {
	float velocity[2];   /* xessSetVelocityScale: a motion texel's value to pixels */
	float jitter[2];     /* xessSetJitterScale */
	uint32_t flags;      /* xessD3D12Init */
	xess_2d_t output;
	int quality;
	float multiplier;    /* xessSetExposureMultiplier, where this file knows of it: nr_opti.c's own */
} xess = { { 1, 1 }, { 1, 1 }, 0, { 0, 0 }, 0, 1 };

/* The upscaler this file stands in front of, for the log: XeSS, or FSR 3.1 in nr_ffx.c, which hands
 * the cut what FSR's calls say in XeSS's terms. */
static const char *upscaler = "XeSS";
/* 1 when another of NR's proxies is in this process (`another_proxy`): every call goes on as it is. */
static int passive;

/* ---- The log and the settings, both beside this DLL ---- */

static wchar_t here[MAX_PATH];          /* this DLL's directory, with its backslash */
static wchar_t log_path[MAX_PATH + 16];

static void say(const char *fmt, ...)
{
	char line[1024];
	SYSTEMTIME t;
	GetLocalTime(&t);
	int n = snprintf(line, sizeof line, "%02u:%02u:%02u.%03u ", t.wHour, t.wMinute,
			 t.wSecond, t.wMilliseconds);
	va_list args;
	va_start(args, fmt);
	vsnprintf(line + n, sizeof line - (size_t)n, fmt, args);
	va_end(args);
	if (!log_path[0]) return;
	HANDLE file = CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
				  NULL, OPEN_ALWAYS, 0, NULL);
	if (file == INVALID_HANDLE_VALUE) return;
	DWORD written;
	WriteFile(file, line, (DWORD)strlen(line), &written, NULL);
	CloseHandle(file);
}

enum { CARRY, BEFORE, AFTER, DEFERRED };   /* `mode=`, below */
#define CACHE_LONGEST 8          /* `cache=`'s longest interval */

static struct {
	char pipe[256];
	float white;      /* the scene value shown as display white */
	float strength;   /* how much of NR's change the colour takes, 0-1 */
	int enabled;      /* 0 hands every call straight to XeSS */
	int dump;         /* write one frame in and out beside the log, for a look */
	int warp;         /* 0 adds the change where it was captured, ignoring motion */
	int motion_history; /* 0 sends the daemon no motion, and its history stands still */
	/* How far what NR was given may lie outside the range of the pixel's neighbourhood
	 * now, in nr_xess.hlsl's `likeness`, before its change is refused there: partly from the
	 * first, wholly from the second. */
	float match_from, match_to;
	/* 1 makes the game wait for NR: each frame takes the answer to the frame before it, and
	 * the game runs at NR's rate. 0 lets the game run on, the change carried along motion. */
	int sync;
	/* `record=N` records the next N frames XeSS is handed into `record_dir`, for
	 * replay_nr_xess; each time the file is saved with a nonzero N. */
	int record;
	char record_dir[MAX_PATH];
	/* `mode=after` (AFTER, the default): the list cut after XeSS, NR's answer on XeSS's output
	 * of the same frame, before the game's post-processing and interface. `mode=before`
	 * (BEFORE; `cut` says the same): cut before it, NR on the colour XeSS upscales. `mode=deferred`
	 * (DEFERRED): NR on the colour XeSS upscales, XeSS on the clean colour, and NR's edit
	 * enlarged by an XeSS context of our own and laid on XeSS's output. `mode=carry` (CARRY):
	 * the change to an earlier frame carried along motion. Read once, as the pipe is. */
	int cut;
	/* `env=`: the nr-env.txt Install NR wrote into the game's dlss-nr folder, from which this
	 * starts the daemon when none answers, and whose trigger turns NR on and off. Read once. */
	char env[MAX_PATH * 3];
	/* `cache=N`, the edit cache (mode=after only; nr-game edit-cache's DESIGN.md): NR answers
	 * one execute in up to N and its edit is carried to the others along the game's vectors.
	 * 0 or 1 is off, the default: NR answers every frame. Read as the game runs. */
	int cache;
	/* The camera's speed that shortens the interval, as the mean of the vectors' lengths in
	 * output pixels a frame: past `cache_fast` NR answers every frame, past `cache_slow` every
	 * other one at most. */
	float cache_fast, cache_slow;
	/* 1 fades a refresh's edit in over the interval, the one before it giving way; 0, the default
	 * since 2026-11-21, takes it whole, which shows as a pulse at the refresh. The fade's MATCH
	 * of two edits on every frame took most of the speed-up: Hogwarts Legacy at 1920x1080 and
	 * `cache=2`, 16.7 frames a second with it and 18.8 without, 16.2 with the cache off. The
	 * setup window writes it either way, from a checkbox of its own (the owner, 2026-11-20). */
	int cache_fade;
	/* `cache_profile=1`: GPU timestamps around a carried frame's steps, their means in the log
	 * with the cache's own line. For measuring only: each step then waits for the one before. */
	int cache_profile;
	/* `deferred_neutral=`, mode=deferred: what our XeSS returns for an unchanged carrier, less 0.5.
	 * Intel's XeSS 2.0.2.53 returns 0.5 + 0.000732 everywhere for a flat 0.5, in HDR and LDR mode
	 * alike (2026-11-22): at CARRIER_RANGE's 4 stops, 0.4 % of brightness left unsubtracted. */
	float deferred_neutral;
	/* `shrink`, mode=after, on unless `shrink=0`: below render scale 1 the daemon is given XeSS's
	 * output made smaller here (SHRINK), to the very frame it would make of it at its render scale
	 * (render_frame, from its settings), and takes it at scale 1; its change is laid on the whole
	 * output in the continuation (SPREAD), as the daemon lays its own. The picture is mode=after's,
	 * and the daemon's passes and the frames' way to it run at that frame's extent instead of the
	 * output's: 4.7-7 ms less a frame at 1440p and 12-15 at 4K on the Arc 140V (2026-11-22). Not
	 * with the edit cache, nor an 8-bit output. Read once, as the mode is. */
	int shrink;
	int shrink_texture;  /* direct access to XeSS's FP16 output when typed UAV loads are available */
	/* A session's first frame costs the daemon 0.3 s offline and 1.4 s beside Cyberpunk 2077
	 * (its passes and buffers made for the frame's size; 2026-12-19). With `prime`, that frame is
	 * handed over without the game's queue waiting for the answer, and frames go to the upscaler
	 * whole until the daemon is done with it: NR starts that much later instead of the game
	 * stopping for it. With mode=after or mode=before, not with the edit cache or mode=deferred. */
	int prime;
	/* `async=0|1|N`, mode=after: decoupled non-blocking NR. 0 = sync (wait for V+1 on queue),
	 * 1 = launch whenever daemon is idle, N >= 2 = launch when idle and >= N frames elapsed.
	 * Motion-warps the latest completed shrink-res answer onto the current frame. */
	int async_cadence;
	int async_max_lag;     /* 0 = unbounded; N >= 1 = bounded wait on V+1 after N frames in flight */
	float async_match_from;
	float async_match_to;
	int inproc;            /* 1 = load work\nr_inproc.dll inside this process (no nr_daemon IPC) */
	char inproc_root[MAX_PATH]; /* optional override for work/ or repo root */
} config = { "\\\\.\\pipe\\nr-xess", 1.0f, 1.0f, 1, 0, 1, 1, 0.02f, 0.06f, 0, 0, "", AFTER, "", 0, 60.0f,
	     20.0f, 0, 0, 0.000732f, 1, 1, 1, 0, 2, 0.06f, 0.18f, 0, "" };

static volatile LONG record_asked;      /* frames to record, set by the settings, taken by the hook */

static FILETIME settings_time;

static void read_env_file(void);
static const wchar_t *env_value(const wchar_t *name);
static void read_daemon_scale(int first);

/* key=value lines; re-read by the worker when the file changes, so strength and white
 * can be set while the game runs. The pipe is read once. */
static void read_settings(int first)
{
	wchar_t path[MAX_PATH + 16];
	_snwprintf(path, MAX_PATH + 16, L"%lsnr-xess.txt", here);
	WIN32_FILE_ATTRIBUTE_DATA info;
	if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info)) return;
	if (!first && CompareFileTime(&info.ftLastWriteTime, &settings_time) == 0) return;
	settings_time = info.ftLastWriteTime;
	FILE *file = _wfopen(path, L"r");
	if (!file) return;
	int inproc_seen = 0;
	char line[512];
	while (fgets(line, sizeof line, file)) {
		char *equals = strchr(line, '=');
		if (!equals || line[0] == '#') continue;
		*equals = '\0';
		char *value = equals + 1;
		value[strcspn(value, "\r\n")] = '\0';
		if (!strcmp(line, "pipe") && first)
			snprintf(config.pipe, sizeof config.pipe, "%s", value);
		else if (!strcmp(line, "mode") && first)
			config.cut = !strcmp(value, "carry") ? CARRY : !strcmp(value, "after") ? AFTER
				   : !strcmp(value, "deferred") ? DEFERRED : BEFORE;
		else if (!strcmp(line, "white"))
			config.white = (float)atof(value);
		else if (!strcmp(line, "strength"))
			config.strength = (float)atof(value);
		else if (!strcmp(line, "enabled"))
			config.enabled = atoi(value);
		else if (!strcmp(line, "dump"))
			config.dump = atoi(value);
		else if (!strcmp(line, "warp"))
			config.warp = atoi(value);
		else if (!strcmp(line, "motion_history"))
			config.motion_history = atoi(value);
		else if (!strcmp(line, "match_from"))
			config.match_from = (float)atof(value);
		else if (!strcmp(line, "match_to"))
			config.match_to = (float)atof(value);
		else if (!strcmp(line, "sync"))
			config.sync = atoi(value);
		else if (!strcmp(line, "record"))
			config.record = atoi(value);
		else if (!strcmp(line, "record_dir"))
			snprintf(config.record_dir, sizeof config.record_dir, "%s", value);
		else if (!strcmp(line, "env") && first)
			snprintf(config.env, sizeof config.env, "%s", value);
		else if (!strcmp(line, "cache"))
			config.cache = atoi(value);
		else if (!strcmp(line, "cache_fast"))
			config.cache_fast = (float)atof(value);
		else if (!strcmp(line, "cache_slow"))
			config.cache_slow = (float)atof(value);
		else if (!strcmp(line, "cache_fade"))
			config.cache_fade = atoi(value);
		else if (!strcmp(line, "cache_profile"))
			config.cache_profile = atoi(value);
		else if (!strcmp(line, "deferred_neutral"))
			config.deferred_neutral = (float)atof(value);
		else if (!strcmp(line, "shrink") && first)
			config.shrink = atoi(value) != 0;
		else if (!strcmp(line, "shrink_texture") && first)
			config.shrink_texture = atoi(value) != 0;
		else if (!strcmp(line, "prime") && first)
			config.prime = atoi(value) != 0;
		else if (!strcmp(line, "async"))
			config.async_cadence = atoi(value);
		else if (!strcmp(line, "async_max_lag"))
			config.async_max_lag = atoi(value);
		else if (!strcmp(line, "async_match_from"))
			config.async_match_from = (float)atof(value);
		else if (!strcmp(line, "async_match_to"))
			config.async_match_to = (float)atof(value);
		else if (!strcmp(line, "inproc") && first) {
			config.inproc = atoi(value) != 0;
			inproc_seen = 1;
		}
	}
	if (config.record > 0 && config.record_dir[0]) InterlockedExchange(&record_asked, config.record);
	fclose(file);
	if (first && config.env[0]) read_env_file();
	if (first && !inproc_seen) {
		const wchar_t *env_inproc = env_value(L"NR_INPROC");
		if (env_inproc && !wcscmp(env_inproc, L"1")) config.inproc = 1;
	}
	if (first) read_daemon_scale(1);
	if (!(config.white > 0)) config.white = 1;
	if (!(config.strength >= 0)) config.strength = 0;
	if (!(config.match_from >= 0)) config.match_from = 0;
	if (!(config.match_to > config.match_from)) config.match_to = config.match_from + 0.01f;
	if (config.cache < 2) config.cache = 0;
	if (config.cache > CACHE_LONGEST) config.cache = CACHE_LONGEST;
	if (!(config.cache_fast > 0)) config.cache_fast = 60;
	if (!(config.cache_slow >= 0) || config.cache_slow > config.cache_fast) config.cache_slow = config.cache_fast;
	if (!(config.deferred_neutral > -0.25f && config.deferred_neutral < 0.25f)) config.deferred_neutral = 0;
	if (config.async_cadence < 0) config.async_cadence = 0;
	if (config.async_cadence > 16) config.async_cadence = 16;
	if (config.async_max_lag < 0) config.async_max_lag = 0;
	if (config.async_max_lag > 32) config.async_max_lag = 32;
	if (!(config.async_match_from >= 0)) config.async_match_from = 0;
	if (!(config.async_match_to > config.async_match_from)) config.async_match_to = config.async_match_from + 0.01f;
	say("settings: mode %s, enabled %d, white %g, strength %g, warp %d, motion history %d, "
	    "match %g-%g, sync %d, pipe %s, cache %d (fast %g, slow %g, fade %d), shrink %d\n",
	    config.cut == AFTER ? "after" : config.cut == BEFORE ? "before" : config.cut == DEFERRED ? "deferred"
	    : "carry", config.enabled, config.white,
	    config.strength, config.warp, config.motion_history, config.match_from, config.match_to,
	    config.sync, config.pipe, config.cache, config.cache_fast, config.cache_slow, config.cache_fade,
	    config.shrink);
}

/* ---- The daemon, which this starts when none answers, as the layer does in a Vulkan game ---- */

/* The lines of nr-env.txt, which Install NR writes into the game's dlss-nr folder and names here as
 * `env=`: the daemon's interpreter, script, root, settings file and log, the network (NR_PRESET),
 * and the trigger the setup window's Enable NR makes. vulkan-1.dll beside a Vulkan game gives the
 * layer the same file (nr_vulkan_proxy.c). */
#define ENV_LINES 64
static struct { wchar_t name[64]; wchar_t value[1024]; } env_lines[ENV_LINES];
static int env_count;
/* NR_LAYER_TRIGGER: NR runs while that file exists, as in a Vulkan game. Without `env=` there is
 * none, and `enabled` alone decides (the test scripts). */
static wchar_t trigger[MAX_PATH];
static volatile LONG trigger_on = 1;
static ULONGLONG trigger_checked;

static const wchar_t *env_value(const wchar_t *name)
{
	for (int i = 0; i < env_count; i++)
		if (!_wcsicmp(env_lines[i].name, name)) return env_lines[i].value;
	return NULL;
}

static void read_env_file(void)
{
	wchar_t path[MAX_PATH * 3];
	FILE *file = MultiByteToWideChar(CP_UTF8, 0, config.env, -1, path, MAX_PATH * 3)
		? _wfopen(path, L"rb") : NULL;
	if (!file) {
		say("cannot read %s, which env= names; no daemon is started from here\n", config.env);
		return;
	}
	char line[2048];
	while (env_count < ENV_LINES && fgets(line, sizeof line, file)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *equals = strchr(line, '=');
		if (line[0] == '#' || !equals || equals == line) continue;
		*equals = '\0';
		if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line, -1, env_lines[env_count].name, 64)
		    && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, equals + 1, -1,
					   env_lines[env_count].value, 1024))
			env_count++;
	}
	fclose(file);
	const wchar_t *named = env_value(L"NR_LAYER_TRIGGER");
	if (named && wcslen(named) < MAX_PATH) {
		wcscpy(trigger, named);
		trigger_on = GetFileAttributesW(trigger) != INVALID_FILE_ATTRIBUTES;
	}
	say("%d settings from %s; NR is %s\n", env_count, config.env, !trigger[0] ? "on"
	    : trigger_on ? "on (the setup window's Enable NR)" : "off until the setup window's Enable NR");
}

/* ---- The daemon's render scale, for `shrink` ---- */

/* The render scale and the network's minimum extent the daemon runs at, as nr_daemon.py's
 * Settings.refresh makes them: its settings file (NR_SETTINGS in nr-env.txt) with the panel's
 * preview (the same name and `.live`) over it while the menu that wrote it runs or a Save confirmed
 * it; a value out of the daemon's range leaves the one before. `shrink` hands the daemon the frame it
 * would make at this scale (render_frame), which it then takes at scale 1. Read once a second by the
 * cut's worker; the daemon's own defaults, 1 and 320, until a file says otherwise. */
static struct {
	wchar_t path[MAX_PATH];        /* NR_SETTINGS; empty: none named */
	ULONGLONG read_at;
	int saved_scale, saved_minimum;   /* the saved file's keys: 1 a number, -1 not one, 0 none */
	double saved_scale_value, saved_minimum_value;
	uint64_t refused;              /* the preview last refused, by its bytes' hash, 0 for none */
	volatile double scale, minimum;
} daemon_scale = { .scale = 1.0, .minimum = 320.0 };

/* A key's value in a flat JSON object, as the settings files hold them (numbers, short strings,
 * true and false): 1 with a number (true is 1, false 0), -1 when the value is not one, 0 when the
 * key is not there. */
static int json_number(const char *text, const char *key, double *value)
{
	char quoted[64];
	int length = snprintf(quoted, sizeof quoted, "\"%s\"", key);
	for (const char *at = strstr(text, quoted); at; at = strstr(at + 1, quoted)) {
		const char *p = at + length;
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
		if (*p != ':') continue;   /* a string that says the key, not the key */
		p++;
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
		if (!strncmp(p, "true", 4)) { *value = 1; return 1; }
		if (!strncmp(p, "false", 5)) { *value = 0; return 1; }
		char *end;
		double v = strtod(p, &end);
		if (end == p) return -1;
		*value = v;
		return 1;
	}
	return 0;
}

/* A small file's bytes, ended with a NUL, when they are a JSON object; NULL otherwise */
static char *read_object(const wchar_t *path)
{
	FILE *file = _wfopen(path, L"rb");
	if (!file) return NULL;
	enum { LIMIT = 1 << 16 };
	char *text = malloc(LIMIT + 1);
	size_t n = text ? fread(text, 1, LIMIT, file) : 0;
	int whole = text && !ferror(file) && n < LIMIT;
	fclose(file);
	if (!whole) {
		free(text);
		return NULL;
	}
	text[n] = '\0';
	const char *first = text;
	while (*first == ' ' || *first == '\t' || *first == '\r' || *first == '\n' || (unsigned char)*first == 0xEF
	       || (unsigned char)*first == 0xBB || (unsigned char)*first == 0xBF)
		first++;
	size_t last = n;
	while (last && (text[last - 1] == ' ' || text[last - 1] == '\t' || text[last - 1] == '\r' || text[last - 1] == '\n'))
		last--;
	if (*first != '{' || !last || text[last - 1] != '}') {
		free(text);
		return NULL;
	}
	return text;
}

/* nr_daemon.py `_owner_alive`: the process that wrote a preview runs (the panel in this game is ours) */
static int owner_alive(double pid)
{
	if (!(pid >= 1 && pid <= 4294967295.0) || pid != floor(pid)) return 0;
	DWORD id = (DWORD)pid;
	if (id == GetCurrentProcessId()) return 1;
	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
	if (!process) return 0;
	DWORD code;
	int alive = GetExitCodeProcess(process, &code) ? code == STILL_ACTIVE : 1;
	CloseHandle(process);
	return alive;
}

static uint64_t text_hash(const char *text)
{
	uint64_t h = 14695981039346656037ull;
	for (; *text; text++) h = (h ^ (unsigned char)*text) * 1099511628211ull;
	return h | 1;
}

static void read_daemon_scale(int first)
{
	ULONGLONG now = GetTickCount64();
	if (!first && now - daemon_scale.read_at < 1000) return;
	daemon_scale.read_at = now;
	if (!daemon_scale.path[0]) {
		const wchar_t *named = env_value(L"NR_SETTINGS");
		if (!named || wcslen(named) + 6 >= MAX_PATH) return;
		wcscpy(daemon_scale.path, named);
	}
	char *saved = read_object(daemon_scale.path);
	if (saved) {   /* the last that reads stands, as the daemon keeps its last saved values */
		daemon_scale.saved_scale = json_number(saved, "render_scale", &daemon_scale.saved_scale_value);
		daemon_scale.saved_minimum = json_number(saved, "min_extent", &daemon_scale.saved_minimum_value);
		free(saved);
	}
	wchar_t live[MAX_PATH];
	_snwprintf(live, MAX_PATH, L"%ls.live", daemon_scale.path);
	live[MAX_PATH - 1] = L'\0';
	char *preview = read_object(live);
	if (preview) {
		/* a preview its menu no longer stands behind, nor a Save confirmed, is no preview; once
		 * refused it stays so until it changes, as in the daemon */
		uint64_t hash = text_hash(preview);
		double pid = 0, confirmed = 0;
		if (hash == daemon_scale.refused
		    || !((json_number(preview, "menu_pid", &pid) == 1 && owner_alive(pid))
			 || (json_number(preview, "menu_confirmed", &confirmed) == 1 && confirmed != 0))) {
			daemon_scale.refused = hash;
			free(preview);
			preview = NULL;
		}
	}
	double scale = daemon_scale.saved_scale_value, minimum = daemon_scale.saved_minimum_value, v;
	int has_scale = daemon_scale.saved_scale, has_minimum = daemon_scale.saved_minimum, in;
	if (preview && (in = json_number(preview, "render_scale", &v)) != 0) {
		has_scale = in;
		scale = v;
	}
	if (preview && (in = json_number(preview, "min_extent", &v)) != 0) {
		has_minimum = in;
		minimum = v;
	}
	free(preview);
	double before_scale = daemon_scale.scale, before_minimum = daemon_scale.minimum;
	if (has_scale == 1 && scale >= 0.05 && scale <= 1.0) daemon_scale.scale = scale;
	if (has_minimum == 1 && minimum >= 128.0 && minimum <= 4096.0) daemon_scale.minimum = minimum;
	if (first || daemon_scale.scale != before_scale || daemon_scale.minimum != before_minimum)
		say("the daemon's render scale %g, minimum network extent %g (%ls)\n", daemon_scale.scale,
		    daemon_scale.minimum, daemon_scale.path);
}

/* nr_frame.py `_field_alignment`: two to the number of times the graph reduces an axis of `extent` */
static unsigned field_alignment(unsigned extent)
{
	unsigned reductions = 0, size = extent;
	for (int level = 0; level < 6; level++) {
		unsigned half = ((size + 1) / 2 + 3) / 4 * 4;
		reductions += half < size;
		reductions += level == 0 && half % 8 != 0;
		size = half;
	}
	return 1u << reductions;
}

/* nr_frame.py `network_geometry`: the network's field for a `width` x `height` frame, its area */
static uint64_t field_area(unsigned width, unsigned height, unsigned minimum, unsigned field[2])
{
	unsigned floor_extent = minimum > 128 ? minimum : 128;
	unsigned align_width = field_alignment(width), align_height = field_alignment(height);
	unsigned w = (width + align_width - 1) / align_width * align_width;
	unsigned h = (height + align_height - 1) / align_height * align_height;
	if (w < floor_extent) w = floor_extent;
	if (h < floor_extent) h = floor_extent;
	if (w % (4 * align_width) == 0 && h % (4 * align_height) == 0) w += align_width;
	field[0] = (w + 63) / 64 * 64;
	field[1] = (h + 63) / 64 * 64;
	return (uint64_t)field[0] * field[1];
}

/* nr_frame.py `render_extent`, the frame the daemon hands the network for a `width` x `height`
 * picture at render `scale`: of the frames at least the scale's own, aspect kept, the largest on the
 * cheapest field. `minimum` is the daemon's int(min_extent). Python's round() is rint()'s, half to
 * even, and its true division the double's. */
static void render_frame(unsigned width, unsigned height, double scale, unsigned minimum, unsigned out[2])
{
	static unsigned key[3], best[2];
	static double key_scale = -1;
	if (key[0] == width && key[1] == height && key[2] == minimum && key_scale == scale) {
		out[0] = best[0];
		out[1] = best[1];
		return;
	}
	unsigned field[2];
	if (scale >= 1.0) {
		best[0] = width;
		best[1] = height;
	} else {
		double w0 = rint((double)width * scale), h0 = rint((double)height * scale);
		best[0] = w0 > 64 ? (unsigned)w0 : 64;
		best[1] = h0 > 64 ? (unsigned)h0 : 64;
		uint64_t cheapest = field_area(best[0], best[1], minimum, field);
		for (unsigned w = best[0] + 1; w <= width; w++) {
			double h = rint((double)((uint64_t)height * w) / width);
			unsigned candidate = h > 64 ? (unsigned)h : 64;
			uint64_t price = field_area(w, candidate, minimum, field);
			if (price <= cheapest) {
				best[0] = w;
				best[1] = candidate;
				cheapest = price;
			}
		}
	}
	key[0] = width;
	key[1] = height;
	key[2] = minimum;
	key_scale = scale;
	out[0] = best[0];
	out[1] = best[1];
}

static HANDLE daemon_process;    /* the daemon this started, until it is seen to have ended */
static int daemon_starts;
static ULONGLONG daemon_started;

/* What a daemon starts with: the game's environment without NR's names, the Vulkan layer's or a
 * Python of its own; then nr-env.txt's, but for the game's side of a Vulkan install; then what a
 * D3D12 game's daemon needs: its frames on the GPU (protocol 3), and the game's process, which it
 * ends with. To be freed; NULL when there is no memory for it. */
static wchar_t *daemon_environment(void)
{
	static const wchar_t *const game_side[] = { L"NR_GAME_EXE", L"NR_LAUNCH_STATE", L"NR_REAL_VULKAN",
		L"NR_GPU_IMAGE", L"NR_GPU_TRANSPORT", L"NR_LAYER_SPAWNED", L"ENABLE_NR_LAYER" };
	wchar_t added[4][48];
	int added_count = 3;
	swprintf(added[0], 48, L"NR_GPU_IMAGE=1");
	swprintf(added[1], 48, L"NR_GPU_TRANSPORT=1");
	swprintf(added[2], 48, L"NR_LAYER_SPAWNED=%lu", GetCurrentProcessId());
	if (config.async_cadence > 0 && !env_value(L"XMX_QUEUE_PRIORITY"))
		swprintf(added[added_count++], 48, L"XMX_QUEUE_PRIORITY=high");
	wchar_t *current = GetEnvironmentStringsW();
	size_t need = 1;
	for (wchar_t *e = current; e && *e; e += wcslen(e) + 1) need += wcslen(e) + 1;
	for (int i = 0; i < env_count; i++) need += wcslen(env_lines[i].name) + wcslen(env_lines[i].value) + 2;
	for (int i = 0; i < added_count; i++) need += wcslen(added[i]) + 1;
	wchar_t *block = malloc(need * sizeof *block);
	size_t used = 0;
	for (wchar_t *e = current; block && e && *e; e += wcslen(e) + 1) {
		if (!_wcsnicmp(e, L"NR_", 3) || !_wcsnicmp(e, L"VK_", 3) || !_wcsnicmp(e, L"XMX_", 4)
		    || !_wcsnicmp(e, L"ENABLE_NR_LAYER=", 16)
		    || !_wcsnicmp(e, L"DISABLE_NR_LAYER=", 17) || !_wcsnicmp(e, L"PYTHONHOME=", 11)
		    || !_wcsnicmp(e, L"PYTHONPATH=", 11))
			continue;
		size_t size = wcslen(e) + 1;
		memcpy(block + used, e, size * sizeof *block);
		used += size;
	}
	if (current) FreeEnvironmentStringsW(current);
	if (!block) return NULL;
	for (int i = 0; i < env_count; i++) {
		int skip = !_wcsnicmp(env_lines[i].name, L"VK_", 3);
		for (size_t k = 0; k < sizeof game_side / sizeof *game_side; k++)
			skip |= !_wcsicmp(env_lines[i].name, game_side[k]);
		if (!skip)
			used += (size_t)swprintf(block + used, need - used, L"%ls=%ls", env_lines[i].name,
						 env_lines[i].value) + 1;
	}
	for (int i = 0; i < added_count; i++) used += (size_t)swprintf(block + used, need - used, L"%ls", added[i]) + 1;
	block[used] = L'\0';
	return block;
}

/* `command` with that environment, stdin NUL and its output into the daemon's log, as the layer does:
 * inheritable, or the child's streams are invalid and its log stays empty. Only these two are
 * inherited, not whatever else the game holds open that way. The process, or NULL and why in `error`. */
static HANDLE run_with_log(wchar_t *command, DWORD *process_id, DWORD *error)
{
	const wchar_t *log = env_value(L"NR_LAYER_LOG");
	wchar_t *block = daemon_environment();
	if (!block) {
		*error = ERROR_NOT_ENOUGH_MEMORY;
		return NULL;
	}
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	HANDLE in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
	HANDLE out = log ? CreateFileW(log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
				       OPEN_ALWAYS, 0, NULL) : INVALID_HANDLE_VALUE;
	if (out == INVALID_HANDLE_VALUE)
		out = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
	STARTUPINFOEXW si;
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = in;
	si.StartupInfo.hStdOutput = out;
	si.StartupInfo.hStdError = out;
	HANDLE inherited[2] = { in, out };
	SIZE_T size = 0;
	InitializeProcThreadAttributeList(NULL, 1, 0, &size);
	si.lpAttributeList = in != INVALID_HANDLE_VALUE && out != INVALID_HANDLE_VALUE ? malloc(size) : NULL;
	int listed = si.lpAttributeList && InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size);
	PROCESS_INFORMATION pi;
	memset(&pi, 0, sizeof pi);
	/* A console without a window, as the layer's: a venv's python.exe starts the interpreter as
	 * its own child, which would otherwise get a visible console over the game. */
	BOOL ok = listed
		&& UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
					     sizeof inherited, NULL, NULL)
		&& CreateProcessW(NULL, command, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT
				  | EXTENDED_STARTUPINFO_PRESENT, block, NULL, &si.StartupInfo, &pi);
	*error = ok ? 0 : GetLastError();
	if (listed) DeleteProcThreadAttributeList(si.lpAttributeList);
	free(si.lpAttributeList);
	free(block);
	if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
	if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
	if (!ok) return NULL;
	CloseHandle(pi.hThread);
	*process_id = pi.dwProcessId;
	return pi.hProcess;
}

/* No daemon answered at the pipe: start one with nr-env.txt's environment, when env= names it. Not
 * while one this started is alive, since a daemon listens only once its network is loaded, some
 * seconds on; and three times a game at most, 30 s apart: one that ends at once says why in its
 * log, and starting it again does not change that. It ends with the game (NR_LAYER_SPAWNED). */
static void start_daemon(void)
{
	if (!env_count) return;
	if (daemon_process) {
		if (WaitForSingleObject(daemon_process, 0) == WAIT_TIMEOUT) return;
		DWORD code = 0;
		GetExitCodeProcess(daemon_process, &code);
		CloseHandle(daemon_process);
		daemon_process = NULL;
		say("the daemon this started has ended (exit code %lu); its log says why\n", code);
	}
	if (daemon_starts >= 3 || (daemon_starts && GetTickCount64() - daemon_started < 30000)) return;
	const wchar_t *python = env_value(L"NR_PYTHON"), *script = env_value(L"NR_DAEMON");
	const wchar_t *root = env_value(L"NR_ROOT"), *settings = env_value(L"NR_SETTINGS");
	/* Setup writes NR_DAEMON_NATIVE=1 in nr-env.txt and keeps NR_DAEMON as the Python
	 * fallback. Take NR_ROOT's work\nr_daemon.exe or an explicit executable. Never one beside
	 * this DLL: that is the game's folder. */
	const wchar_t *want = env_value(L"NR_DAEMON_NATIVE");
	wchar_t native[1024] = L"";
	if (script) {
		const wchar_t *base = script;
		for (const wchar_t *p = script; *p; p++)
			if (*p == L'/' || *p == L'\\') base = p + 1;
		if (!_wcsicmp(base, L"nr_daemon.exe"))
			wcsncpy_s(native, 1024, script, _TRUNCATE);
	}
	if (!native[0] && want && !wcscmp(want, L"1") && root) {
		wchar_t cand[1024];
		int n = _snwprintf_s(cand, 1024, _TRUNCATE, L"%ls\\work\\nr_daemon.exe", root);
		DWORD attr = n < 0 ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(cand);
		if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY))
			wcsncpy_s(native, 1024, cand, _TRUNCATE);
		else
			say("NR_DAEMON_NATIVE=1, but there is no %ls; the Python daemon instead\n", cand);
	}
	if (!root || !settings || (!native[0] && (!python || !script))) {
		say("%s names no daemon to start (NR_PYTHON, NR_DAEMON, NR_ROOT, NR_SETTINGS); Install NR "
		    "again\n", config.env);
		daemon_starts = 3;
		return;
	}
	daemon_starts++;
	daemon_started = GetTickCount64();
	wchar_t pipe[256], command[4096];
	MultiByteToWideChar(CP_UTF8, 0, config.pipe, -1, pipe, 256);
	int length = native[0]
		? _snwprintf(command, 4096, L"\"%ls\" --socket \"%ls\" --settings \"%ls\" --root \"%ls\"",
			     native, pipe, settings, root)
		: _snwprintf(command, 4096, L"\"%ls\" \"%ls\" --socket \"%ls\" --settings \"%ls\" --root \"%ls\"",
			     python, script, pipe, settings, root);
	if (length < 0 || length >= 4096) {
		say("the daemon's command line is longer than 4096 characters; none is started\n");
		return;
	}
	if (config.async_cadence > 0 && !env_value(L"XMX_QUEUE_PRIORITY"))
		say("async mode active: starting daemon with XMX_QUEUE_PRIORITY=high\n");
	DWORD id = 0, error = 0;
	HANDLE process = run_with_log(command, &id, &error);
	if (!process) {
		say("could not start the daemon (error %lu): %ls\n", error, command);
		return;
	}
	daemon_process = process;
	say("no daemon answered at %s, so this started one (process %lu); it answers once its network "
	    "is loaded\n", config.pipe, id);
}

/* The panel's frame counter (nr_xess_panel.h): the frames the daemon answered, on the GPU through
 * the cut or on the CPU through the copy - what the "NR: N frames" lines count - and the network's
 * time the daemon gave with the cut's answers (its FRAME reply's `detail`, microseconds). Totals,
 * written by the workers and read on the presenting thread, so through Interlocked. */
static volatile LONG64 panel_frames, panel_network_us, panel_network_reported;

static void panel_count_answer(uint32_t network_us)
{
	InterlockedIncrement64(&panel_frames);
	if (network_us) {
		InterlockedExchangeAdd64(&panel_network_us, (LONG64)network_us);
		InterlockedIncrement64(&panel_network_reported);
	}
}

/* A frame the edit cache carried NR's newest change onto (`cache=N`, `record_carry`). It goes into
 * the picture with NR's change in it, as an answered one does, so the counter's NR rate counts it;
 * the network's time stays the answers' own. Counting the answers alone, the counter read NR at
 * half the game's rate with `cache=2` - 8-9 a second beside a network of 25 ms, in Hogwarts Legacy
 * at 17-18 frames a second (the owner, 2026-11-20). The log's "NR: N frames" lines still count
 * the answers, and "edit cache: ... carried frames" these. */
static void panel_count_carried(void)
{
	InterlockedIncrement64(&panel_frames);
}

#ifndef NR_XESS_TEST
/* ---- The in-game panel (nr_xess_panel.cpp), INS, as in a Vulkan game; what it reads and moves here
 * is the tab's of OptiScaler's menu too (nr_opti.c) ---- */
#ifdef NR_PROXY_PANEL
#define PANEL_IS "the panel"
#else
#define PANEL_IS "OptiScaler's menu"
#endif

static void panel_nr_counts(void *user, uint64_t *frames, uint64_t *network_us, uint64_t *reported)
{
	(void)user;
	*frames = (uint64_t)InterlockedCompareExchange64(&panel_frames, 0, 0);
	*network_us = (uint64_t)InterlockedCompareExchange64(&panel_network_us, 0, 0);
	*reported = (uint64_t)InterlockedCompareExchange64(&panel_network_reported, 0, 0);
}

/* The trigger, for the panel: the file the setup window's Enable NR makes, which the Home key and the
 * panel's checkbox move as well. A change made here is taken up at once, not at the next look a
 * second later. -1 without `env=`: no trigger, and `enabled` alone decides. */
static int panel_trigger_get(void *user)
{
	(void)user;
	if (!trigger[0]) return -1;
	return GetFileAttributesW(trigger) != INVALID_FILE_ATTRIBUTES;
}

static void panel_trigger_set(void *user, int on)
{
	(void)user;
	if (!trigger[0]) return;
	if (on) {
		HANDLE file = CreateFileW(trigger, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
					  NULL, OPEN_ALWAYS, 0, NULL);
		if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
	} else {
		DeleteFileW(trigger);
	}
	if (InterlockedExchange(&trigger_on, on ? 1 : 0) != (on ? 1 : 0))
		say("NR %s from " PANEL_IS "\n", on ? "turned on" : "turned off");
}

/* A path for the C runtime's fopen, which the panel's settings code uses: the ANSI code page, where a
 * Cyrillic user name still has its letters on a Russian Windows. Empty when it does not fit. */
static void ansi_path(const wchar_t *wide, char *out, size_t size)
{
	BOOL lost = FALSE;
	out[0] = '\0';
	if (wide && (!WideCharToMultiByte(CP_ACP, 0, wide, -1, out, (int)size, NULL, &lost) || lost))
		out[0] = '\0';
}

#ifdef NR_PROXY_PANEL
static void panel_said(const char *line)
{
	say("panel: %s\n", line);
}

/* The panel, unless NR_MENU=0 in nr-env.txt or in the game's environment: it finds DXGI's Present
 * on a thread of its own and draws on the first frame a swap chain presents. The probe that finds
 * Present is at the release's root beside nr_xess.dll (NR_ROOT), or beside this DLL for a test; its
 * answer is kept beside nr-env.txt, in the game's dlss-nr folder, which Remove NR takes away whole. */
static void start_panel(void)
{
	const wchar_t *off = env_value(L"NR_MENU");
	const char *off_here = getenv("NR_MENU");
	if ((off && !wcscmp(off, L"0")) || (off_here && !strcmp(off_here, "0"))) {
		say("the panel is off (NR_MENU=0)\n");
		return;
	}
	static nr_xess_panel_host host;
	memset(&host, 0, sizeof host);
	host.say = panel_said;
	host.trigger_get = panel_trigger_get;
	host.trigger_set = panel_trigger_set;
	host.nr_counts = panel_nr_counts;
	const wchar_t *root = env_value(L"NR_ROOT");
	if (root) _snwprintf(host.probe, 1024, L"%ls\\nr_present_probe.exe", root);
	else _snwprintf(host.probe, 1024, L"%lsnr_present_probe.exe", here);
	wchar_t folder[1024];
	folder[0] = L'\0';
	if (config.env[0] && MultiByteToWideChar(CP_UTF8, 0, config.env, -1, folder, 1024)) {
		wchar_t *slash = wcsrchr(folder, L'\\');
		if (slash) slash[1] = L'\0';
		else folder[0] = L'\0';
	}
	_snwprintf(host.answer, 1024, L"%lsnr-present.txt", folder[0] ? folder : here);
	ansi_path(env_value(L"NR_SETTINGS"), host.settings, sizeof host.settings);
	if (config.env[0]) {
		wchar_t env[1024];
		if (MultiByteToWideChar(CP_UTF8, 0, config.env, -1, env, 1024))
			ansi_path(env, host.env_file, sizeof host.env_file);
	}
	nr_xess_panel_start(&host);
}
#endif
#endif

/* ---- Pixels on the CPU: the proxy NR is given, and its change ---- */

static float from_half(uint16_t h)
{
	uint32_t sign = (uint32_t)(h & 0x8000) << 16, exponent = (h >> 10) & 0x1F;
	uint32_t mantissa = h & 0x3FF, bits;
	if (exponent == 0 && mantissa == 0) {
		bits = sign;
	} else if (exponent == 0) {
		exponent = 127 - 15 + 1;
		while (!(mantissa & 0x400)) {
			mantissa <<= 1;
			exponent--;
		}
		bits = sign | exponent << 23 | (mantissa & 0x3FF) << 13;
	} else if (exponent == 31) {
		bits = sign | 0x7F800000 | mantissa << 13;
	} else {
		bits = sign | (exponent + 127 - 15) << 23 | mantissa << 13;
	}
	float value;
	memcpy(&value, &bits, sizeof value);
	return value;
}

/* ---- The game's exposure, where it hands XeSS a texture of it ----
 *
 * XeSS multiplies the colour it is given by `exposureScale` and, under
 * XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE, by the value in a 1x1 texture, and gives its output in the
 * colour's own scale: the game applies its exposure after it. So NR is shown the light over a white
 * that both divide. The texel is on the GPU: each execute copies it into a slot of a readback ring,
 * the copy's number written after it once it is done (exposure_copy), and the newest slot done gives
 * the value. A frame takes the exposure of a frame or two before, as an exposure moves slowly; until
 * one is read, frames go to XeSS without NR. Marvel's Spider-Man Remastered through OptiScaler's
 * XeSS hands one (#59, flags 0x6 and an R11G11B10 output): with the exposure taken as 1, NR was
 * shown its light almost black, and the game's exposure after XeSS made NR's smallest changes green
 * speckle. */
#define XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE 4u
#define EXPOSURE_SLOTS 16
#define EXPOSURE_SLOT 512u        /* D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT: the texel, then the copy's number */
static struct {
	ID3D12Device *device;           /* the ring's */
	ID3D12Resource *ring;           /* READBACK, EXPOSURE_SLOTS slots of EXPOSURE_SLOT bytes, mapped */
	const uint8_t *mapped;
	uint64_t copy[EXPOSURE_SLOTS];  /* the copy each slot holds, counted from 1; 0 for none */
	DXGI_FORMAT format[EXPOSURE_SLOTS];
	float multiplier[EXPOSURE_SLOTS]; /* `xess.multiplier` of the slot's own execute */
	float read[EXPOSURE_SLOTS];     /* the texel last read from it, times that; 1 where none was since the init */
	uint64_t copies, since, newest; /* copies recorded; the last before the init; the newest read */
	int state;                      /* 0 none read since the init, 1 `value` read, 2 not readable: as 1 */
	float value, said;              /* the exposure in use (exposure_now); the value last said in the log */
	int refused;                    /* a texture format said not readable, plus one */
	int broken;                     /* no ring could be made: the exposure is taken as 1 */
} game_exposure;

/* This execute hands XeSS the game's exposure in a texture, and the proxy takes it. */
static int exposure_given(const xess_d3d12_execute_params_t *p)
{
	return (xess.flags & XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE) && p->pExposureScaleTexture && !game_exposure.broken;
}

/* ---- The light's own scale, where the game leaves the exposure to XeSS ----
 *
 * Under XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE the game tells XeSS no exposure and applies its own after
 * it. Most such games' light is at that exposure already, as Unreal Engine's pre-exposed colour is,
 * and NR is shown it as it is. Dead or Alive 6 Last Round's was 114 to 176 times darker in one fight
 * and 760 times brighter in another (2026-12-22): taken at exposure 1, NR was given black in the
 * first, and there was nothing for it to change. So rows of the picture are read back every
 * LIGHT_EVERY executes, and light that is no picture at exposure 1 (light_judge) is shown to NR at
 * the exposure that brings its logarithmic mean to LIGHT_KEY, which is what Hogwarts Legacy's frames
 * have at exposure 1 (0.037-0.058 over three recordings). Until the first rows are read, frames go to
 * XeSS without NR. */
#define XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE 256u
#define LIGHT_KEY 0.045f
#define LIGHT_EVERY 8u
#define LIGHT_STREAK 8           /* measures in a row that change what is known of a game's light */
#define LIGHT_ROWS 24u           /* rows of the picture in a slot, spread over its height ... */
#define LIGHT_TEXELS 2048u       /* ... of so many texels at most: a wider picture's take turns across it */
#define LIGHT_PITCH (LIGHT_TEXELS * 8u)
#define LIGHT_SLOT (LIGHT_ROWS * LIGHT_PITCH + 512u)   /* the rows, then the copy's number */
#define LIGHT_SLOTS 4u
static struct {
	ID3D12Device *device;           /* the ring's */
	ID3D12Resource *ring;           /* READBACK, LIGHT_SLOTS slots of LIGHT_SLOT bytes, mapped */
	const uint8_t *mapped;
	struct {
		uint64_t copy;          /* the copy it holds, counted from 1; 0 for none */
		int kind;
		UINT texel, texels;
		float base;             /* the scene value that was white at exposure 1 */
	} slot[LIGHT_SLOTS];
	uint64_t copies, newest;        /* copies recorded; the newest read */
	uint64_t cut;                   /* the first copy after a cut, whose exposure is taken at once; 0 for none */
	uint32_t wait;                  /* executes until the next copy */
	int state;                      /* 0 nothing read yet, 1 a picture at exposure 1, 2 shown at `exposure` */
	int streak;                     /* measures in a row that say otherwise */
	float exposure, target, said;   /* state 2: in use; what the newest measure asks for; last said in the log */
	int broken;                     /* no ring could be made: the light is taken as it is */
} light;

/* This execute's light comes with no exposure of the game's: XeSS is to find one. */
static int light_unknown(const xess_d3d12_execute_params_t *p)
{
	return (xess.flags & XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE) && !exposure_given(p) && !light.broken;
}

/* The scene value NR is shown as display white for this execute's colour. A display picture takes
 * none of it: the passes leave `white` alone for one. */
static float scene_white(const xess_d3d12_execute_params_t *p)
{
	float white = config.white;
	if (p->exposureScale > 0) white /= p->exposureScale;
	if (exposure_given(p) && game_exposure.state == 1) white /= game_exposure.value;
	if (light_unknown(p) && light.state == 2) white /= light.exposure;
	return white;
}

/* The frame's exposure as a recording keeps it: all of it together, which a replay hands XeSS as
 * `exposureScale` with no texture. */
static float exposure_of(const xess_d3d12_execute_params_t *p)
{
	float own = p->exposureScale > 0 ? p->exposureScale : 1;
	if (exposure_given(p) && game_exposure.state == 1) return own * game_exposure.value;
	if (light_unknown(p) && light.state == 2) return own * light.exposure;
	return p->exposureScale;
}

/* Round to nearest even, as the GPU's f32tof16 does. */
static uint16_t to_half(float value)
{
	uint32_t bits;
	memcpy(&bits, &value, sizeof bits);
	uint32_t sign = (bits >> 16) & 0x8000, mantissa = bits & 0x7FFFFF;
	int exponent = (int)((bits >> 23) & 0xFF) - 127 + 15;
	if (((bits >> 23) & 0xFF) == 0xFF) return (uint16_t)(sign | 0x7C00 | (mantissa ? 0x200 : 0));
	if (exponent >= 31) return (uint16_t)(sign | 0x7C00);
	if (exponent <= 0) {
		if (exponent < -10) return (uint16_t)sign;
		mantissa |= 0x800000;
		uint32_t shift = (uint32_t)(14 - exponent), half = mantissa >> shift;
		uint32_t rest = mantissa & ((1u << shift) - 1), middle = 1u << (shift - 1);
		if (rest > middle || (rest == middle && (half & 1))) half++;
		return (uint16_t)(sign | half);
	}
	uint32_t half = (uint32_t)exponent << 10 | mantissa >> 13, rest = mantissa & 0x1FFF;
	if (rest > 0x1000 || (rest == 0x1000 && (half & 1))) half++;
	return (uint16_t)(sign | half);
}

static float half_value[65536];
static float linear8[256];              /* an sRGB byte's linear value */
#define SRGB_STEPS 16384
static uint8_t srgb8[SRGB_STEPS + 1];   /* linear [0, 1] in 1/16384 steps -> an sRGB byte */
static uint16_t change_half[65536];     /* (answer << 8 | given) -> their linear difference */
static uint16_t likeness_half[256];     /* an sRGB byte -> nr_xess.hlsl's `likeness` of it */

static void build_tables(void)
{
	for (uint32_t i = 0; i < 65536; i++) half_value[i] = from_half((uint16_t)i);
	for (int i = 0; i < 256; i++) {
		double v = i / 255.0;
		linear8[i] = (float)(v < 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4));
	}
	for (int i = 0; i <= SRGB_STEPS; i++) {
		double v = (double)i / SRGB_STEPS;
		double s = v < 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1 / 2.4) - 0.055;
		srgb8[i] = (uint8_t)(s * 255 + 0.5);
	}
	for (uint32_t answer = 0; answer < 256; answer++)
		for (uint32_t given = 0; given < 256; given++)
			change_half[answer << 8 | given] = to_half(linear8[answer] - linear8[given]);
	for (int i = 0; i < 256; i++) likeness_half[i] = to_half(sqrtf(linear8[i]));
}

enum { KIND_RGBA16F, KIND_R11G11B10F, KIND_R10G10B10A2, KIND_RGBA8, KIND_BGRA8 };

/* A picture 8 bits a channel is one after the tone map, its bytes display-encoded as a
 * swapchain's, whatever view the game reads it through (an upscaler writes its output through a
 * UNORM view: no SRGB format takes a UAV). NR is given those bytes as they are, with no `white`
 * and no knee, and its answer's bytes go back in their place. The other kinds hold scene light,
 * which NR sees through the proxy. */
static int display_kind(int kind)
{
	return kind == KIND_RGBA8 || kind == KIND_BGRA8;
}

static int kind_of(DXGI_FORMAT format, UINT *texel)
{
	switch (format) {
	case DXGI_FORMAT_R16G16B16A16_FLOAT: *texel = 8; return KIND_RGBA16F;
	case DXGI_FORMAT_R11G11B10_FLOAT: *texel = 4; return KIND_R11G11B10F;
	case DXGI_FORMAT_R10G10B10A2_UNORM: *texel = 4; return KIND_R10G10B10A2;
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: *texel = 4; return KIND_RGBA8;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: *texel = 4; return KIND_BGRA8;
	default: return -1;
	}
}

/* A texel's colour: scene light, or for a display kind the light its bytes show. */
static void load_texel(const uint8_t *at, int kind, float *rgb)
{
	if (display_kind(kind)) {
		int red = kind == KIND_BGRA8 ? 2 : 0;
		rgb[0] = linear8[at[red]];
		rgb[1] = linear8[at[1]];
		rgb[2] = linear8[at[2 - red]];
		return;
	}
	if (kind == KIND_RGBA16F) {
		const uint16_t *h = (const uint16_t *)at;
		rgb[0] = half_value[h[0]];
		rgb[1] = half_value[h[1]];
		rgb[2] = half_value[h[2]];
		return;
	}
	uint32_t v;
	memcpy(&v, at, sizeof v);
	if (kind == KIND_R11G11B10F) {
		rgb[0] = half_value[(v & 0x7FF) << 4];
		rgb[1] = half_value[((v >> 11) & 0x7FF) << 4];
		rgb[2] = half_value[((v >> 22) & 0x3FF) << 5];
		return;
	}
	rgb[0] = (float)(v & 0x3FF) / 1023;
	rgb[1] = (float)((v >> 10) & 0x3FF) / 1023;
	rgb[2] = (float)((v >> 20) & 0x3FF) / 1023;
}

/* src/ref/nr_display.py `encode`: over white, the knee on luminance, then sRGB. */
static void encode_proxy(const float *rgb, float inverse_white, uint8_t *out)
{
	float r = rgb[0] > 0 ? rgb[0] * inverse_white : 0;
	float g = rgb[1] > 0 ? rgb[1] * inverse_white : 0;
	float b = rgb[2] > 0 ? rgb[2] * inverse_white : 0;
	float lit = 0.2126f * r + 0.7152f * g + 0.0722f * b;
	if (lit > 0.75f) {
		float scale = (0.75f + 0.25f * (1 - expf(-(lit - 0.75f) / 0.25f))) / lit;
		r *= scale;
		g *= scale;
		b *= scale;
	}
	out[0] = srgb8[r >= 1 ? SRGB_STEPS : (int)(r * SRGB_STEPS + 0.5f)];
	out[1] = srgb8[g >= 1 ? SRGB_STEPS : (int)(g * SRGB_STEPS + 0.5f)];
	out[2] = srgb8[b >= 1 ? SRGB_STEPS : (int)(b * SRGB_STEPS + 0.5f)];
	out[3] = 255;
}

/* What NR is given for a texel, R8G8B8A8 holding sRGB-encoded values: a display kind's own bytes
 * in that order, opaque; scene light through the proxy. nr_xess.hlsl's ENCODE does the same. */
static void give_texel(const uint8_t *at, int kind, float inverse_white, uint8_t *out)
{
	if (display_kind(kind)) {
		int red = kind == KIND_BGRA8 ? 2 : 0;
		out[0] = at[red];
		out[1] = at[1];
		out[2] = at[2 - red];
		out[3] = 255;
		return;
	}
	float rgb[3];
	load_texel(at, kind, rgb);
	encode_proxy(rgb, inverse_white, out);
}

/* ---- The daemon ---- */

/* One frame each way, the layer's protocol (src/layer/nr_layer.c `process_frame`):
 * R8G8B8A8_UNORM holding sRGB-encoded values, as a swapchain would. With `motion` — for
 * each pixel, two floats: the offset to where its surface was on the frame sent before,
 * NaN where it was not on screen — the request is the daemon's MAGIC_MOTION, and its
 * history follows the game's own vectors instead of standing still.
 *
 * **The answer may end with the network's time** (the layer's `exchange_receive`, the
 * daemon's TRAILER_MAGIC): eight bytes, a little-endian word naming itself and one
 * naming the frame's microseconds. Read past the pixels when they are there, never
 * waiting for an old daemon's silence; what lands in `last_answer_us` is this frame's
 * cost, and zero means the daemon said nothing. The signature stays the shape the
 * test's stand-ins (`brighten`, `spot`) implement — the trailer travels through the
 * module variable below instead of a parameter. */
static volatile LONG64 last_answer_us;

static int exchange_pipe(const uint8_t *frame, const float *motion, uint8_t *answer,
			 uint32_t width, uint32_t height)
{
	nr_link link;
	if (nr_link_connect(&link, config.pipe) != 0) return -1;
	uint32_t header[4] = { motion ? 0x324E524Eu : 0x304E524Eu, width, height, 37 };
	size_t bytes = (size_t)width * height * 4;
	int failed = nr_link_write(&link, header, sizeof header) != 0
		     || nr_link_write(&link, frame, bytes) != 0
		     || (motion && nr_link_write(&link, motion, bytes * 2) != 0)
		     || nr_link_read(&link, answer, bytes) != 0;
	uint32_t us = 0;
	if (!failed) {
		unsigned char tail[8];
		if (nr_link_read_nowait(&link, tail, sizeof tail) == 0) {
			const uint32_t magic = (uint32_t)tail[0] | ((uint32_t)tail[1] << 8) |
					       ((uint32_t)tail[2] << 16) | ((uint32_t)tail[3] << 24);
			if (magic == 0x54494E52u)
				us = (uint32_t)tail[4] | ((uint32_t)tail[5] << 8) |
				     ((uint32_t)tail[6] << 16) | ((uint32_t)tail[7] << 24);
		}
	}
	nr_link_close(&link);
	/* Only on success: a failed exchange leaves the variable as it was, so "zero means the
	 * daemon said nothing" stays true and a stand-in that never sets it cannot inherit a real
	 * daemon's time from a frame that failed. */
	if (!failed) InterlockedExchange64(&last_answer_us, (LONG64)us);
	return failed ? -1 : 0;
}

static int (*exchange)(const uint8_t *, const float *, uint8_t *, uint32_t, uint32_t) = exchange_pipe;

/* ---- The state shared by the hook and the worker ---- */

/* The newest change, the one before it while it fades out, the one the worker is writing,
 * and one the GPU may still be reading. */
#define CHANGES 4
/* One for each of those the hook reads, one for the frame NR is working on. */
#define TRACKERS 3
#define CELL 8          /* pixels a side of the cells an untrusted change is filled from */

/* nr_xess.hlsl's cbuffer, field for field. */
struct constants {
	uint32_t width, height, pitch, kind;
	float white, strength;
	uint32_t change_pitch, warp;
	float shift[2];
	uint32_t motion_pitch, reset;
	uint32_t motion_size[2];
	float motion_scale[2];
	float motion_texels[2];
	float jitter[2];
	float previous_jitter[2];
	uint32_t vectors, fading;
	float old_shift[2];
	float fade;
	uint32_t cell;
	uint32_t cells[2];
	float match_from, match_to;
	uint32_t flags;                  /* NR_FLAG_*: the edit cache's */
	float depth_tolerance, old_depth_tolerance;
	uint32_t depth_pitch;
	uint32_t depth_base[2], depth_size[2];
};

_Static_assert(sizeof(struct constants) == 40 * 4, "the root signature takes 40 constants");

/* nr_xess.hlsl's FLAG_* and OPTION_*, bit for bit. */
#define NR_FLAG_RATIO 1u
#define NR_FLAG_DEPTH 2u
#define NR_FLAG_TRUSTED 4u
#define NR_FLAG_REVERSED 8u
#define NR_OPTION_TRACKED 1u
#define NR_OPTION_DEPTH 2u
#define NR_OPTION_ASYNC_DISCARD       4u
#define NR_OPTION_ASYNC_RESET_READY   8u
#define NR_OPTION_ASYNC_STEP_READY    16u
#define NR_OPTION_ASYNC_STEP_INFLIGHT 32u
#define NR_OPTION_ASYNC_ZERO_INFLIGHT 64u
#define NR_OPTION_ASYNC_ZERO_READY    128u

static struct {
	SRWLOCK lock;
	HANDLE wake;                 /* set when a capture has been recorded */
	HANDLE idle;                 /* set when the worker is done with one */
	HANDLE thread;
	int broken;                  /* something failed: every call goes straight to XeSS */
	ID3D12Device *device;
	ID3D12RootSignature *signature;
	ID3D12PipelineState *pipeline;
	ID3D12PipelineState *clear_pipeline, *claim_pipeline;
	ID3D12PipelineState *track_pipeline, *match_pipeline, *reduce_pipeline;
	ID3D12PipelineState *encode_pipeline, *motion_pipeline, *compose_pipeline;     /* mode=cut */
	ID3D12PipelineState *capture_pipeline, *depth_pipeline;                         /* the edit cache */
	ID3D12PipelineState *carrier_pipeline, *lay_pipeline;                           /* mode=deferred */
	ID3D12PipelineState *shrink_pipeline, *spread_pipeline;                         /* `shrink` */
	ID3D12Resource *srgb_table, *linear_table;   /* `srgb8` for ENCODE and `linear8` for COMPOSE */
	ID3D12Resource *claims;      /* CLAIM's sixteen bytes a pixel, read by TRACK */
	ID3D12Resource *matched;     /* MATCH's seven floats a pixel */
	ID3D12Resource *sums;        /* ... summed over each cell by REDUCE, with the vectors */
	/* sized to the colour, and rebuilt when it changes */
	UINT width, height, texel;
	DXGI_FORMAT format;
	int kind;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	UINT64 bytes;
	ID3D12Resource *readback;    /* the frame for NR, readable by the CPU */
	ID3D12Resource *staging;     /* the colour as a buffer, for the compute pass */
	ID3D12Resource *output;      /* the pass's result as a buffer ... */
	ID3D12Resource *mixed;       /* ... copied into the texture XeSS is given */
	D3D12_RESOURCE_STATES mixed_state;
	ID3D12Resource *marker;      /* the last execute whose work the GPU has finished */
	ID3D12Resource *change[CHANGES];
	uint64_t *change_map[CHANGES];
	uint32_t change_used[CHANGES];
	uint32_t sequence;           /* executes recorded */
	/* where each surface was on a captured frame: two buffers each, read one, write the other */
	struct {
		ID3D12Resource *buffer[2];
		int current;
		int live;
		uint32_t anchor;     /* the execute whose frame NR was given */
	} tracker[TRACKERS];
	/* the game's motion vectors, copied every frame: this frame's and the last one's */
	UINT motion_width, motion_height;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT motion_footprint;
	DXGI_FORMAT motion_format;   /* R16G16_FLOAT, or R16G16B16A16_FLOAT with x and y in its first word */
	ID3D12Resource *motion[2];
	int motion_next;             /* the one this frame's copy goes to */
	int motion_previous;         /* the other holds the last frame's */
	float previous_jitter[2];
	/* between the hook and the worker, under the lock */
	int capture;                 /* 0 idle, 3 being recorded, 1 recorded, 2 the worker has it */
	uint32_t capture_sequence, capture_epoch;
	float capture_white, capture_jitter[2];
	int ready;                   /* the newest change, or -1 */
	int fading;                  /* the change before it while it gives way, or -1 */
	uint32_t change_anchor[CHANGES];      /* the execute each change was captured on */
	float change_jitter[CHANGES][2];      /* and that frame's jitter */
	/* the hook's own: which change it applied last, and how often a new one comes */
	int applied;
	uint32_t fade_start, arrived;
	float period;                /* executes between changes, smoothed */
	int rising;                  /* a cut came: the next change comes in from nothing ... */
	uint32_t rise_start;         /* ... from this execute */
	UINT cells_width, cells_height;
	/* The warp checked on the game's own frames: with a capture comes the tracker of the
	 * change in use, and the worker compares the frame NR had, moved by it, with this one. */
	ID3D12Resource *check_readback;
	int capture_check;
	uint32_t check_anchor;
	float check_shift[2];
	uint8_t *previous;           /* the last frame NR was given */
	float *offsets;              /* each pixel's offset to that frame, for the daemon */
	uint32_t previous_sequence;
	ULONGLONG check_said;
	uint32_t epoch;              /* a change from an older epoch is not used */
	/* the worker's */
	uint8_t *frame, *answer;
	size_t frame_bytes;
	uint32_t answered, failed;
	uint64_t window_start, window_frames;
	double window_ms;
} nr = { .ready = -1, .fading = -1, .applied = -1, .period = 4 };

/* The last marker the GPU wrote; 0 before the cut has made the marker. (The edit cache asks at an
 * upscaler's first execute when `cache=` is set from the start, as Install NR writes it.) */
static uint32_t completed(void)
{
	uint32_t *mapped = NULL, value = 0;
	D3D12_RANGE range = { 0, sizeof(uint32_t) }, none = { 0, 0 };
	if (!nr.marker) return 0;
	if (SUCCEEDED(ID3D12Resource_Map(nr.marker, 0, &range, (void **)&mapped))) {
		value = *(volatile uint32_t *)mapped;
		ID3D12Resource_Unmap(nr.marker, 0, &none);
	}
	return value;
}

static int reached(uint32_t sequence)
{
	return (int32_t)(completed() - sequence) >= 0;
}

/* By the clock, not by counting sleeps: Sleep(1) is 15.6 ms under Windows' default timer
 * unless the game has asked for a finer one. */
static int wait_for(uint32_t sequence, DWORD limit_ms)
{
	ULONGLONG until = GetTickCount64() + limit_ms;
	while (!reached(sequence)) {
		if (GetTickCount64() >= until) return 0;
		Sleep(1);
	}
	return 1;
}

/* The frame the GPU copied, as the proxy NR is given. */
static void read_frame(float white)
{
	uint8_t *mapped = NULL;
	D3D12_RANGE range = { 0, (SIZE_T)nr.bytes }, none = { 0, 0 };
	if (FAILED(ID3D12Resource_Map(nr.readback, 0, &range, (void **)&mapped))) return;
	float inverse_white = 1 / white;
	for (UINT y = 0; y < nr.height; y++) {
		const uint8_t *row = mapped + nr.footprint.Offset + (size_t)y * nr.footprint.Footprint.RowPitch;
		uint8_t *out = nr.frame + (size_t)y * nr.width * 4;
		for (UINT x = 0; x < nr.width; x++)
			give_texel(row + (size_t)x * nr.texel, nr.kind, inverse_white, out + (size_t)x * 4);
	}
	ID3D12Resource_Unmap(nr.readback, 0, &none);
}

static void dump_frames(void)
{
	const uint8_t *images[2] = { nr.frame, nr.answer };
	const wchar_t *names[2] = { L"nr-xess-in.ppm", L"nr-xess-out.ppm" };
	for (int i = 0; i < 2; i++) {
		wchar_t path[MAX_PATH + 32];
		_snwprintf(path, MAX_PATH + 32, L"%ls%ls", here, names[i]);
		FILE *file = _wfopen(path, L"wb");
		if (!file) continue;
		fprintf(file, "P6\n%u %u\n255\n", nr.width, nr.height);
		for (size_t p = 0; p < (size_t)nr.width * nr.height; p++)
			fwrite(images[i] + p * 4, 1, 3, file);
		fclose(file);
	}
	say("wrote nr-xess-in.ppm and nr-xess-out.ppm\n");
}

/* replay_nr_xess's --answers: each frame NR was given and its answer, by the execute it was
 * captured on, so NR's own picture can be told from what the proxy made of it. */
static const char *answers_dir;

static void write_answer(uint32_t sequence)
{
	const uint8_t *images[2] = { nr.frame, nr.answer };
	const char *names[2] = { "given", "answer" };
	for (int i = 0; i < 2; i++) {
		char path[MAX_PATH + 32];
		snprintf(path, sizeof path, "%s\\%s_%04u.ppm", answers_dir, names[i], sequence - 1);
		FILE *file = fopen(path, "wb");
		if (!file) continue;
		fprintf(file, "P6\n%u %u\n255\n", nr.width, nr.height);
		for (size_t p = 0; p < (size_t)nr.width * nr.height; p++)
			fwrite(images[i] + p * 4, 1, 3, file);
		fclose(file);
	}
}

/* NR's answer minus what it was given, into a free change buffer, made the newest. A
 * buffer is free when the hook reads it no more — neither the newest nor the one fading
 * out — and the GPU has finished every execute that read it.
 *
 * Beside each pixel's change goes what NR was given there as nr_xess.hlsl's `likeness`
 * measures it, the square root of each of the proxy's channels: MATCH compares it with the
 * frame it is changing, and does not trust the change where the two do not look alike. */
static void publish(uint32_t epoch, uint32_t sequence, const float *jitter)
{
	int slot = -1;
	for (ULONGLONG until = GetTickCount64() + 1000; slot < 0 && GetTickCount64() < until; ) {
		uint32_t done = completed();
		AcquireSRWLockExclusive(&nr.lock);
		for (int k = 0; k < CHANGES && slot < 0; k++)
			if (k != nr.ready && k != nr.fading && (int32_t)(done - nr.change_used[k]) >= 0)
				slot = k;
		ReleaseSRWLockExclusive(&nr.lock);
		if (slot < 0) Sleep(1);
	}
	if (slot < 0) return;
	uint64_t *out = nr.change_map[slot];
	const uint8_t *given = nr.frame, *answer = nr.answer;
	for (size_t p = 0, n = (size_t)nr.width * nr.height; p < n; p++, given += 4, answer += 4) {
		out[2 * p] = (uint64_t)change_half[answer[0] << 8 | given[0]]
			     | (uint64_t)change_half[answer[1] << 8 | given[1]] << 16
			     | (uint64_t)change_half[answer[2] << 8 | given[2]] << 32;
		out[2 * p + 1] = (uint64_t)likeness_half[given[0]] | (uint64_t)likeness_half[given[1]] << 16
				 | (uint64_t)likeness_half[given[2]] << 32;
	}
	AcquireSRWLockExclusive(&nr.lock);
	if (epoch == nr.epoch) {
		nr.ready = slot;
		nr.change_anchor[slot] = sequence;
		nr.change_jitter[slot][0] = jitter[0];
		nr.change_jitter[slot][1] = jitter[1];
	}
	ReleaseSRWLockExclusive(&nr.lock);
}

/* For each pixel of the frame NR is given, where its surface was on the one NR was given
 * before: the tracker of the change in use, which starts on that frame, plus the two
 * frames' jitter, as the apply pass reads it (nr_xess.hlsl). NaN where that was off screen,
 * and everywhere when that frame is not the one the daemon had last. The daemon's history
 * follows it (MAGIC_MOTION).
 *
 * Once a second, while things move, this also says whether the game's vectors are right:
 * the last frame NR was given, read where they send each pixel of this one, should look
 * more like this frame than it does unmoved. In the proxy's own sRGB levels. */
static void measure_motion(int known, const float *shift)
{
	int w = (int)nr.width, h = (int)nr.height;
	size_t pixels = (size_t)w * h;
	const float *offsets = NULL;
	D3D12_RANGE all = { 0, (SIZE_T)pixels * 8 }, none = { 0, 0 };
	if (!known || FAILED(ID3D12Resource_Map(nr.check_readback, 0, &all, (void **)&offsets))) {
		for (size_t i = 0; i < 2 * pixels; i++) nr.offsets[i] = NAN;
		return;
	}
	size_t entered = 0;
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			size_t i = (size_t)y * w + x;
			float dx = offsets[2 * i] + shift[0], dy = offsets[2 * i + 1] + shift[1];
			int off = x + dx < -0.5f || y + dy < -0.5f || x + dx > w - 0.5f || y + dy > h - 0.5f;
			nr.offsets[2 * i] = off ? NAN : dx;
			nr.offsets[2 * i + 1] = off ? NAN : dy;
			entered += off;
		}
	ID3D12Resource_Unmap(nr.check_readback, 0, &none);

	ULONGLONG now = GetTickCount64();
	if (now - nr.check_said < 1000) return;
	double moved = 0, followed = 0, stayed = 0;
	size_t counted = 0;
	for (int y = 0; y < h; y += 2)
		for (int x = 0; x < w; x += 2) {
			const float *s = nr.offsets + 2 * ((size_t)y * w + x);
			float gx = x + s[0], gy = y + s[1];
			if (isnan(s[0]) || gx < 0 || gy < 0 || gx > w - 1 || gy > h - 1) continue;
			int ix = (int)gx, iy = (int)gy;
			int jx = ix + 1 < w ? ix + 1 : ix, jy = iy + 1 < h ? iy + 1 : iy;
			float fx = gx - ix, fy = gy - iy;
			const uint8_t *now_px = nr.frame + ((size_t)y * w + x) * 4;
			const uint8_t *a = nr.previous + ((size_t)iy * w + ix) * 4, *b = nr.previous + ((size_t)iy * w + jx) * 4;
			const uint8_t *c = nr.previous + ((size_t)jy * w + ix) * 4, *d = nr.previous + ((size_t)jy * w + jx) * 4;
			const uint8_t *same = nr.previous + ((size_t)y * w + x) * 4;
			for (int k = 0; k < 3; k++) {
				float there = (a[k] * (1 - fx) + b[k] * fx) * (1 - fy) + (c[k] * (1 - fx) + d[k] * fx) * fy;
				followed += fabsf(now_px[k] - there);
				stayed += abs((int)now_px[k] - (int)same[k]);
			}
			moved += sqrt((double)s[0] * s[0] + (double)s[1] * s[1]);
			counted++;
		}
	if (!counted || moved / counted < 0.5) return;       /* nothing moving to judge by */
	nr.check_said = now;
	say("warp check: moved %.1f px on average, %.0f%% come into view; difference from the frame "
	    "NR had %.2f following the vectors, %.2f staying put\n", moved / counted,
	    100.0 * entered / pixels, followed / (3.0 * counted), stayed / (3.0 * counted));
}

static DWORD WINAPI worker(LPVOID unused)
{
	(void)unused;
	for (;;) {
		WaitForSingleObject(nr.wake, 1000);
		read_settings(0);
		AcquireSRWLockExclusive(&nr.lock);
		int mine = nr.capture == 1;
		if (mine) nr.capture = 2;
		uint32_t sequence = nr.capture_sequence, epoch = nr.capture_epoch;
		float white = nr.capture_white;
		float jitter[2] = { nr.capture_jitter[0], nr.capture_jitter[1] };
		int check = nr.capture_check;
		uint32_t check_anchor = nr.check_anchor;
		float check_shift[2] = { nr.check_shift[0], nr.check_shift[1] };
		ReleaseSRWLockExclusive(&nr.lock);
		if (!mine) continue;

		LARGE_INTEGER t0, t1, f;
		QueryPerformanceCounter(&t0);
		int ok = wait_for(sequence, 2000);
		if (ok) {
			read_frame(white);
			measure_motion(check && nr.previous_sequence && check_anchor == nr.previous_sequence,
				       check_shift);
			ok = exchange(nr.frame, config.motion_history ? nr.offsets : NULL, nr.answer,
				      nr.width, nr.height) == 0;
			/* The next frame's motion leads to this one only if the daemon has it too. */
			nr.previous_sequence = ok ? sequence : 0;
			if (ok) memcpy(nr.previous, nr.frame, nr.frame_bytes);
			if (!ok && nr.failed++ % 20 == 0)
				say("no answer from the daemon at %s (%u so far); the colour goes to XeSS as it is\n",
				    config.pipe, nr.failed);
		}
		if (ok) {
			publish(epoch, sequence, jitter);
			/* The daemon's time for this frame, when the trailer carried one.
			 * The GPU cut path fills the same counters from its reply's
			 * `detail` (panel_count_answer(reply.detail) below); zero here
			 * means the exchange said nothing, which counts the frame but not
			 * the graph. The stand-ins the tests install never set the
			 * variable, so their frames read as "not reported" — the honest
			 * answer for a fake daemon. */
			panel_count_answer((uint32_t)InterlockedCompareExchange64(&last_answer_us, 0, 0));
			if (answers_dir) write_answer(sequence);
			if (++nr.answered == 30 && config.dump) dump_frames();
			QueryPerformanceCounter(&t1);
			QueryPerformanceFrequency(&f);
			nr.window_ms += (double)(t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart;
			nr.window_frames++;
			uint64_t now = GetTickCount64();
			if (!nr.window_start) nr.window_start = now;
			if (now - nr.window_start >= 5000) {
				say("NR: %llu frames in %.1f s, %.0f ms each from capture to change\n",
				    nr.window_frames, (now - nr.window_start) / 1000.0,
				    nr.window_ms / (double)nr.window_frames);
				nr.window_start = now;
				nr.window_frames = 0;
				nr.window_ms = 0;
			}
		}
		AcquireSRWLockExclusive(&nr.lock);
		nr.capture = 0;
		ReleaseSRWLockExclusive(&nr.lock);
		SetEvent(nr.idle);
	}
}

/* ---- GPU objects ---- */

/* Bytes after the end of each of our buffers. The passes read them through root descriptors,
 * which nothing bounds, and the Arc 140V's reads of a buffer's last pixels reach past them: in
 * test_nr_xess, SPREAD over a 384x256 R11G11B10 copy (393 216 bytes, six whole 64 KiB pages)
 * faulted on the page after it once that page was free (DRED, driver 32.0.101.9261,
 * 2026-12-19), with every address the pass computes clamped inside the copy. A committed
 * buffer takes whole 64 KiB pages, so a tail this small moves those reads into its own. */
#define BUFFER_TAIL 256

static ID3D12Resource *make_buffer(D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_FLAGS flags,
				   D3D12_RESOURCE_STATES state)
{
	D3D12_HEAP_PROPERTIES properties = { .Type = heap };
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size + BUFFER_TAIL, .Height = 1,
		.DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_UNKNOWN,
		.SampleDesc = { 1, 0 }, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = flags,
	};
	ID3D12Resource *resource = NULL;
	if (FAILED(ID3D12Device_CreateCommittedResource(nr.device, &properties, D3D12_HEAP_FLAG_NONE,
			&desc, state, NULL, &IID_ID3D12Resource, (void **)&resource)))
		return NULL;
	return resource;
}

static void drop(ID3D12Resource **resource)
{
	if (*resource) ID3D12Resource_Release(*resource);
	*resource = NULL;
}

static void release_sized(void)
{
	drop(&nr.readback);
	drop(&nr.staging);
	drop(&nr.output);
	drop(&nr.mixed);
	for (int k = 0; k < CHANGES; k++) {
		drop(&nr.change[k]);
		nr.change_map[k] = NULL;
		nr.change_used[k] = 0;
	}
	for (int t = 0; t < TRACKERS; t++) {
		drop(&nr.tracker[t].buffer[0]);
		drop(&nr.tracker[t].buffer[1]);
		nr.tracker[t].live = 0;
	}
	drop(&nr.check_readback);
	drop(&nr.claims);
	drop(&nr.matched);
	drop(&nr.sums);
	free(nr.frame);
	free(nr.answer);
	free(nr.previous);
	free(nr.offsets);
	nr.frame = nr.answer = nr.previous = NULL;
	nr.offsets = NULL;
	nr.previous_sequence = 0;
	nr.width = nr.height = 0;
}

static void release_motion(void)
{
	drop(&nr.motion[0]);
	drop(&nr.motion[1]);
	nr.motion_width = nr.motion_height = 0;
	nr.motion_format = DXGI_FORMAT_UNKNOWN;
	nr.motion_previous = 0;
}

/* Optional pair for the FP16 XeSS output. The buffer passes remain available
 * for the other formats and for drivers without typed loads. */
static struct {
	ID3D12RootSignature *root[2];
	ID3D12PipelineState *pipeline[2];
	int tried, ready, announced;
} texture_pair;

/* Decoupled non-blocking async compute passes (mode=after, async>=1). */
static struct {
	ID3D12RootSignature *root[4];
	ID3D12PipelineState *pipeline[4];
	int tried, ready;
} async_pair;

static void async_release(void);

static int build_device(ID3D12Device *device)
{
	async_release();
	for (int i = 0; i < 4; i++) {
		if (async_pair.pipeline[i]) ID3D12PipelineState_Release(async_pair.pipeline[i]);
		if (async_pair.root[i]) ID3D12RootSignature_Release(async_pair.root[i]);
	}
	memset(&async_pair, 0, sizeof async_pair);
	for (int i = 0; i < 2; i++) {
		if (texture_pair.pipeline[i]) ID3D12PipelineState_Release(texture_pair.pipeline[i]);
		if (texture_pair.root[i]) ID3D12RootSignature_Release(texture_pair.root[i]);
	}
	memset(&texture_pair, 0, sizeof texture_pair);
	ID3D12PipelineState **pipelines[15] = { &nr.clear_pipeline, &nr.claim_pipeline, &nr.track_pipeline,
						 &nr.match_pipeline, &nr.reduce_pipeline, &nr.pipeline,
						 &nr.encode_pipeline, &nr.motion_pipeline, &nr.compose_pipeline,
						 &nr.capture_pipeline, &nr.depth_pipeline, &nr.carrier_pipeline,
						 &nr.lay_pipeline, &nr.shrink_pipeline, &nr.spread_pipeline };
	for (int i = 0; i < 15; i++)
		if (*pipelines[i]) {
			ID3D12PipelineState_Release(*pipelines[i]);
			*pipelines[i] = NULL;
		}
	if (nr.signature) ID3D12RootSignature_Release(nr.signature);
	if (nr.marker) ID3D12Resource_Release(nr.marker);
	drop(&nr.srgb_table);
	drop(&nr.linear_table);
	if (nr.device) ID3D12Device_Release(nr.device);
	release_motion();
	nr.signature = NULL;
	nr.marker = NULL;
	nr.device = device;
	ID3D12Device_AddRef(device);
	/* The buffer passes all carry the same root signature. */
	if (FAILED(ID3D12Device_CreateRootSignature(device, 0, nr_xess_apply, sizeof nr_xess_apply,
			&IID_ID3D12RootSignature, (void **)&nr.signature))) {
		say("the compute passes' root signature was refused\n");
		return -1;
	}
	const void *code[15] = { nr_xess_clear, nr_xess_claim, nr_xess_track, nr_xess_match,
				 nr_xess_reduce, nr_xess_apply, nr_xess_encode, nr_xess_motion, nr_xess_compose,
				 nr_xess_capture, nr_xess_depth, nr_xess_carrier, nr_xess_lay, nr_xess_shrink,
				 nr_xess_spread };
	SIZE_T sizes[15] = { sizeof nr_xess_clear, sizeof nr_xess_claim, sizeof nr_xess_track,
			     sizeof nr_xess_match, sizeof nr_xess_reduce, sizeof nr_xess_apply,
			     sizeof nr_xess_encode, sizeof nr_xess_motion, sizeof nr_xess_compose,
			     sizeof nr_xess_capture, sizeof nr_xess_depth, sizeof nr_xess_carrier,
			     sizeof nr_xess_lay, sizeof nr_xess_shrink, sizeof nr_xess_spread };
	for (int i = 0; i < 15; i++) {
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {
			.pRootSignature = nr.signature, .CS = { code[i], sizes[i] },
		};
		if (FAILED(ID3D12Device_CreateComputePipelineState(device, &desc, &IID_ID3D12PipelineState,
				(void **)pipelines[i]))) {
			say("the compute passes' pipelines were refused\n");
			return -1;
		}
	}
	/* The CPU's encode and decode tables, once, where the passes read them. */
	nr.srgb_table = make_buffer(D3D12_HEAP_TYPE_UPLOAD, (SRGB_STEPS + 4) & ~3u, D3D12_RESOURCE_FLAG_NONE,
				    D3D12_RESOURCE_STATE_GENERIC_READ);
	nr.linear_table = make_buffer(D3D12_HEAP_TYPE_UPLOAD, sizeof linear8, D3D12_RESOURCE_FLAG_NONE,
				      D3D12_RESOURCE_STATE_GENERIC_READ);
	void *mapped = NULL;
	D3D12_RANGE none = { 0, 0 };
	if (!nr.srgb_table || FAILED(ID3D12Resource_Map(nr.srgb_table, 0, &none, &mapped))) return -1;
	memcpy(mapped, srgb8, sizeof srgb8);
	ID3D12Resource_Unmap(nr.srgb_table, 0, NULL);
	if (!nr.linear_table || FAILED(ID3D12Resource_Map(nr.linear_table, 0, &none, &mapped))) return -1;
	memcpy(mapped, linear8, sizeof linear8);
	ID3D12Resource_Unmap(nr.linear_table, 0, NULL);
	nr.marker = make_buffer(D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_FLAG_NONE,
				D3D12_RESOURCE_STATE_COPY_DEST);
	nr.sequence = 0;
	return nr.marker ? 0 : -1;
}

/* What both modes need for a colour: it as a buffer for the passes, their result as one, and
 * the texture XeSS reads instead of the game's. */
static int build_colour(UINT width, UINT height, DXGI_FORMAT format, int kind, UINT texel)
{
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height,
		.DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = { 1, 0 },
		.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN, .Flags = D3D12_RESOURCE_FLAG_NONE,
	};
	UINT rows;
	UINT64 row_bytes;
	ID3D12Device_GetCopyableFootprints(nr.device, &desc, 0, 1, 0, &nr.footprint, &rows,
					   &row_bytes, &nr.bytes);
	D3D12_HEAP_PROPERTIES device_local = { .Type = D3D12_HEAP_TYPE_DEFAULT };
	if (FAILED(ID3D12Device_CreateCommittedResource(nr.device, &device_local, D3D12_HEAP_FLAG_NONE,
			&desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
			(void **)&nr.mixed)))
		return -1;
	nr.mixed_state = D3D12_RESOURCE_STATE_COPY_DEST;
	nr.staging = make_buffer(D3D12_HEAP_TYPE_DEFAULT, nr.bytes, D3D12_RESOURCE_FLAG_NONE,
				 D3D12_RESOURCE_STATE_COMMON);
	nr.output = make_buffer(D3D12_HEAP_TYPE_DEFAULT, nr.bytes,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
	if (!nr.staging || !nr.output) return -1;
	nr.width = width;
	nr.height = height;
	nr.format = format;
	nr.kind = kind;
	nr.texel = texel;
	return 0;
}

static int build_sized(UINT width, UINT height, DXGI_FORMAT format, int kind, UINT texel)
{
	if (build_colour(width, height, format, kind, texel) != 0) return -1;
	nr.width = nr.height = 0;               /* until the rest is made too */
	nr.readback = make_buffer(D3D12_HEAP_TYPE_READBACK, nr.bytes, D3D12_RESOURCE_FLAG_NONE,
				  D3D12_RESOURCE_STATE_COPY_DEST);
	if (!nr.readback) return -1;
	nr.cells_width = (width + CELL - 1) / CELL;
	nr.cells_height = (height + CELL - 1) / CELL;
	nr.claims = make_buffer(D3D12_HEAP_TYPE_DEFAULT, (UINT64)width * height * 16,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
	nr.matched = make_buffer(D3D12_HEAP_TYPE_DEFAULT, (UINT64)width * height * 28,
				 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
	nr.sums = make_buffer(D3D12_HEAP_TYPE_DEFAULT, (UINT64)nr.cells_width * nr.cells_height * 36,
			      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
	if (!nr.claims || !nr.matched || !nr.sums) return -1;
	for (int k = 0; k < CHANGES; k++) {
		nr.change[k] = make_buffer(D3D12_HEAP_TYPE_UPLOAD, (UINT64)width * height * 16,
					   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
		D3D12_RANGE none = { 0, 0 };
		if (!nr.change[k] || FAILED(ID3D12Resource_Map(nr.change[k], 0, &none,
						(void **)&nr.change_map[k])))
			return -1;
		nr.change_used[k] = nr.sequence;
	}
	for (int t = 0; t < TRACKERS; t++)
		for (int b = 0; b < 2; b++)
			if (!(nr.tracker[t].buffer[b] = make_buffer(D3D12_HEAP_TYPE_DEFAULT,
					(UINT64)width * height * 8, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
					D3D12_RESOURCE_STATE_COMMON)))
				return -1;
	nr.check_readback = make_buffer(D3D12_HEAP_TYPE_READBACK, (UINT64)width * height * 8,
					D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	nr.frame_bytes = (size_t)width * height * 4;
	nr.frame = malloc(nr.frame_bytes);
	nr.answer = malloc(nr.frame_bytes);
	nr.previous = malloc(nr.frame_bytes);
	nr.offsets = malloc(nr.frame_bytes * 2);
	if (!nr.check_readback || !nr.frame || !nr.answer || !nr.previous || !nr.offsets) return -1;
	nr.width = width;
	nr.height = height;
	nr.format = format;
	nr.kind = kind;
	nr.texel = texel;
	return 0;
}

/* A new device or a new colour: the worker is let finish, the GPU is let finish with the
 * old buffers, and everything sized to the old colour goes. Rare — a resolution or
 * quality change — so the game waits here rather than the code getting clever. */
static int rebuild(ID3D12Device *device, UINT width, UINT height, DXGI_FORMAT format, int kind,
		   UINT texel)
{
	for (ULONGLONG until = GetTickCount64() + 5000; GetTickCount64() < until; ) {
		AcquireSRWLockExclusive(&nr.lock);
		int busy = nr.capture == 2;
		if (!busy) {
			nr.capture = 0;
			nr.ready = nr.fading = nr.applied = -1;
			nr.epoch++;
		}
		ReleaseSRWLockExclusive(&nr.lock);
		if (!busy) break;
		Sleep(1);
	}
	if (nr.marker && !wait_for(nr.sequence, 1000))
		say("the GPU had not finished with the old buffers after 1 s; going on\n");
	release_sized();
	if (device != nr.device && build_device(device) != 0) return -1;
	if (build_sized(width, height, format, kind, texel) != 0) {
		say("could not make the buffers for a %ux%u colour\n", width, height);
		return -1;
	}
	if (!nr.thread) {
		nr.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
		nr.idle = CreateEventW(NULL, FALSE, FALSE, NULL);
		nr.thread = CreateThread(NULL, 0, worker, NULL, 0, NULL);
		if (!nr.wake || !nr.idle || !nr.thread) return -1;
	}
	return 0;
}

static D3D12_RESOURCE_BARRIER transition(ID3D12Resource *resource, D3D12_RESOURCE_STATES before,
					 D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
	barrier.Transition.pResource = resource;
	barrier.Transition.Subresource = 0;
	barrier.Transition.StateBefore = before;
	barrier.Transition.StateAfter = after;
	return barrier;
}

/* ---- Recording: what the game hands XeSS, frame after frame, for replay_nr_xess ----
 *
 * The colour before any change of ours and the motion vectors, each frame's jitter and
 * exposure, and what XeSS was told at init: enough to run the same frames through the daemon
 * and Intel's XeSS again without the game, as often as a change to this file needs. A
 * writer thread puts each frame on disk once the GPU has copied it; when it falls behind,
 * the game waits for it, so no frame is missing from a recording. */

#define RECORD_SLOTS 8

static struct {
	int left;                    /* frames still to record */
	uint32_t index;              /* frames recorded so far */
	wchar_t dir[MAX_PATH];
	HANDLE wake, thread;
	UINT width, height, motion_width, motion_height;
	UINT64 bytes, motion_bytes;  /* the buffers' sizes: a format of another size needs new ones */
	ID3D12Resource *colour[RECORD_SLOTS], *motion[RECORD_SLOTS];
	struct {
		volatile LONG full;
		uint32_t sequence, index, reset;
		float jitter[2], exposure;
	} slot[RECORD_SLOTS];
	uint32_t next;
} rec;

static void record_line(const wchar_t *name, const char *line)
{
	wchar_t path[MAX_PATH + 32];
	_snwprintf(path, MAX_PATH + 32, L"%ls\\%ls", rec.dir, name);
	HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
	if (file == INVALID_HANDLE_VALUE) return;
	DWORD written;
	WriteFile(file, line, (DWORD)strlen(line), &written, NULL);
	CloseHandle(file);
}

/* One frame's file: the colour's rows, then the vectors' rows, each packed tight. */
static void record_write(int s)
{
	wchar_t path[MAX_PATH + 32];
	_snwprintf(path, MAX_PATH + 32, L"%ls\\%04u.bin", rec.dir, rec.slot[s].index);
	HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (file == INVALID_HANDLE_VALUE) return;
	ID3D12Resource *parts[2] = { rec.colour[s], rec.motion[s] };
	const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layout[2] = { &nr.footprint, &nr.motion_footprint };
	UINT rows[2] = { rec.height, rec.motion_height };
	/* R16G16B16A16_FLOAT vectors are written as R16G16_FLOAT, their first word, which is what a
	 * recording holds and replay_nr_xess reads */
	UINT vector_bytes = nr.motion_format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
	UINT row_bytes[2] = { rec.width * nr.texel, rec.motion_width * vector_bytes };
	uint32_t *narrow = vector_bytes == 8 ? malloc((size_t)rec.motion_width * 4) : NULL;
	for (int i = 0; i < 2; i++) {
		const uint8_t *mapped = NULL;
		/* To the last row's last texel: the colour's buffer ends there, short of a whole
		 * pitch, and a range past its end is refused. */
		D3D12_RANGE all = { 0, (SIZE_T)(layout[i]->Offset + (UINT64)(rows[i] - 1) * layout[i]->Footprint.RowPitch
						+ row_bytes[i]) };
		D3D12_RANGE none = { 0, 0 };
		if (FAILED(ID3D12Resource_Map(parts[i], 0, &all, (void **)&mapped))) {
			say("the recording could not read frame %u's %s back\n", rec.slot[s].index,
			    i ? "vectors" : "colour");
			continue;
		}
		for (UINT y = 0; y < rows[i]; y++) {
			DWORD written;
			const uint8_t *row = mapped + layout[i]->Offset + (size_t)y * layout[i]->Footprint.RowPitch;
			if (i == 1 && vector_bytes == 8) {
				if (!narrow) break;
				for (UINT x = 0; x < rec.motion_width; x++) memcpy(narrow + x, row + (size_t)x * 8, 4);
				WriteFile(file, narrow, rec.motion_width * 4, &written, NULL);
			} else {
				WriteFile(file, row, row_bytes[i], &written, NULL);
			}
		}
		ID3D12Resource_Unmap(parts[i], 0, &none);
	}
	free(narrow);
	CloseHandle(file);
	char line[160];
	snprintf(line, sizeof line, "%u %u %.6f %.6f %.6f %u\n", rec.slot[s].index, rec.slot[s].sequence,
		 rec.slot[s].jitter[0], rec.slot[s].jitter[1], rec.slot[s].exposure, rec.slot[s].reset);
	record_line(L"frames.txt", line);
}

static DWORD WINAPI recorder(LPVOID unused)
{
	(void)unused;
	for (uint32_t next = 0;;) {
		WaitForSingleObject(rec.wake, 1000);
		for (int s = next % RECORD_SLOTS; rec.slot[s].full; s = next % RECORD_SLOTS) {
			if (wait_for(rec.slot[s].sequence, 5000)) record_write(s);
			InterlockedExchange(&rec.slot[s].full, 0);
			next++;
		}
	}
}

/* A recording asked for: buffers for this colour and these vectors, a fresh folder's
 * description of them, and the writer started. 0 when it cannot be. */
static int record_start(int frames, UINT motion_width, UINT motion_height)
{
	for (int s = 0; s < RECORD_SLOTS; s++)          /* the last recording's writes are done */
		for (int waited = 0; rec.slot[s].full && waited < 5000; waited++) Sleep(1);
	UINT64 motion_bytes = nr.motion_footprint.Offset + (UINT64)motion_height * nr.motion_footprint.Footprint.RowPitch;
	if (rec.width != nr.width || rec.height != nr.height || rec.motion_width != motion_width
	    || rec.motion_height != motion_height || rec.bytes != nr.bytes || rec.motion_bytes != motion_bytes) {
		for (int s = 0; s < RECORD_SLOTS; s++) {
			drop(&rec.colour[s]);
			drop(&rec.motion[s]);
			rec.colour[s] = make_buffer(D3D12_HEAP_TYPE_READBACK, nr.bytes, D3D12_RESOURCE_FLAG_NONE,
						    D3D12_RESOURCE_STATE_COPY_DEST);
			rec.motion[s] = make_buffer(D3D12_HEAP_TYPE_READBACK, motion_bytes, D3D12_RESOURCE_FLAG_NONE,
						    D3D12_RESOURCE_STATE_COPY_DEST);
			if (!rec.colour[s] || !rec.motion[s]) {
				rec.width = 0;
				return 0;
			}
		}
		rec.width = nr.width;
		rec.height = nr.height;
		rec.motion_width = motion_width;
		rec.motion_height = motion_height;
		rec.bytes = nr.bytes;
		rec.motion_bytes = motion_bytes;
	}
	SYSTEMTIME t;
	GetLocalTime(&t);
	wchar_t base[MAX_PATH];
	MultiByteToWideChar(CP_UTF8, 0, config.record_dir, -1, base, MAX_PATH);
	_snwprintf(rec.dir, MAX_PATH, L"%ls\\%04u%02u%02u-%02u%02u%02u", base, t.wYear, t.wMonth, t.wDay,
		   t.wHour, t.wMinute, t.wSecond);
	CreateDirectoryW(base, NULL);
	if (!CreateDirectoryW(rec.dir, NULL)) return 0;
	char line[512];
	snprintf(line, sizeof line, "colour %u %u %d %u\nmotion %u %u\noutput %u %u\nquality %d\n"
		 "flags %u\nvelocity_scale %.6f %.6f\njitter_scale %.6f %.6f\nwhite %.6f\n",
		 nr.width, nr.height, (int)nr.format, nr.texel, motion_width, motion_height, xess.output.x,
		 xess.output.y, xess.quality, xess.flags, xess.velocity[0], xess.velocity[1],
		 xess.jitter[0], xess.jitter[1], config.white);
	record_line(L"meta.txt", line);
	if (!rec.thread) {
		rec.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
		rec.thread = CreateThread(NULL, 0, recorder, NULL, 0, NULL);
		if (!rec.wake || !rec.thread) return 0;
	}
	rec.left = frames;
	rec.index = 0;
	say("recording %d frames into %ls\n", frames, rec.dir);
	return 1;
}

/* ---- The hook ---- */

struct batch {
	D3D12_RESOURCE_BARRIER barrier[24];
	UINT count;
};

static void add(struct batch *b, ID3D12Resource *resource, D3D12_RESOURCE_STATES from,
		D3D12_RESOURCE_STATES to)
{
	/* A resource already in the state needs no barrier, and D3D12 refuses one: FSR 3.1 may hand
	 * its output over in COPY_SOURCE or COPY_DEST, the states this file copies it in. */
	if (from == to) return;
	b->barrier[b->count++] = transition(resource, from, to);
}

static void flush(ID3D12GraphicsCommandList *list, struct batch *b)
{
	if (b->count) ID3D12GraphicsCommandList_ResourceBarrier(list, b->count, b->barrier);
	b->count = 0;
}

/* The vectors' format as they are read. A typeless texture is read as its family's floats, as the
 * upscalers read it (Dead or Alive 6 Last Round hands DLSS its vectors in R16G16_TYPELESS). */
static DXGI_FORMAT vectors_as(DXGI_FORMAT format)
{
	return format == DXGI_FORMAT_R16G16_TYPELESS ? DXGI_FORMAT_R16G16_FLOAT
	     : format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT : format;
}

/* The region of the motion texture XeSS reads: the output's size with high-resolution
 * vectors, the colour's otherwise, and its format. 0 when the vectors cannot be followed here.
 * R16G16_FLOAT, or R16G16B16A16_FLOAT, whose first two channels are the vector (Cyberpunk 2077
 * hands XeSS its vectors so): both have x and y as halves in a texel's first word. */
static int motion_region(const xess_d3d12_execute_params_t *p, UINT width, UINT height,
			 UINT *motion_width, UINT *motion_height, DXGI_FORMAT *motion_format)
{
	static int told;
	if (!p->pVelocityTexture) return 0;
	D3D12_RESOURCE_DESC desc;
	ID3D12Resource_GetDesc(p->pVelocityTexture, &desc);
	UINT w = width, h = height;
	if (xess.flags & XESS_INIT_FLAG_HIGH_RES_MV) {
		w = xess.output.x;
		h = xess.output.y;
	}
	const DXGI_FORMAT format = vectors_as(desc.Format);
	if ((format != DXGI_FORMAT_R16G16_FLOAT && format != DXGI_FORMAT_R16G16B16A16_FLOAT) || !w || !h
	    || (UINT64)p->inputMotionVectorBase.x + w > desc.Width
	    || (UINT64)p->inputMotionVectorBase.y + h > desc.Height) {
		if (!told++)
			say("motion vectors format %d, %ux%u at (%u, %u) in %llux%u: not followed (mode=carry: "
			    "NR's change stays where it was captured; mode=cut: the daemon's history stays "
			    "where it was)\n", desc.Format, w, h,
			    p->inputMotionVectorBase.x, p->inputMotionVectorBase.y, desc.Width, desc.Height);
		return 0;
	}
	*motion_width = w;
	*motion_height = h;
	*motion_format = format;
	return 1;
}

/* The vectors' row pitch as the passes take it (nr_xess.hlsl `vector_in`), with the texel's size
 * in its low byte, which a D3D12 row pitch leaves free (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, 256):
 * 1 for R16G16B16A16_FLOAT's eight bytes. */
static uint32_t motion_pitch_word(void)
{
	return nr.motion_footprint.Footprint.RowPitch | (nr.motion_format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1u : 0u);
}

/* Two buffers for the vectors, sized to their region and laid out in their format; the trackers
 * start over with them. */
static int ensure_motion(UINT width, UINT height, DXGI_FORMAT format)
{
	if (width == nr.motion_width && height == nr.motion_height && format == nr.motion_format) return 0;
	if (nr.marker && !wait_for(nr.sequence, 1000))
		say("the GPU had not finished with the old motion buffers after 1 s; going on\n");
	release_motion();
	for (int t = 0; t < TRACKERS; t++) nr.tracker[t].live = 0;
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height,
		.DepthOrArraySize = 1, .MipLevels = 1, .Format = format,
		.SampleDesc = { 1, 0 },
	};
	UINT rows;
	UINT64 row_bytes, bytes;
	ID3D12Device_GetCopyableFootprints(nr.device, &desc, 0, 1, 0, &nr.motion_footprint, &rows,
					   &row_bytes, &bytes);
	for (int i = 0; i < 2; i++)
		if (!(nr.motion[i] = make_buffer(D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_NONE,
						 D3D12_RESOURCE_STATE_COMMON))) {
			release_motion();
			return -1;
		}
	nr.motion_width = width;
	nr.motion_height = height;
	nr.motion_format = format;
	say("following motion vectors %ux%u, format %d; velocity scale (%g, %g), jitter scale (%g, %g)\n",
	    width, height, format, xess.velocity[0], xess.velocity[1], xess.jitter[0], xess.jitter[1]);
	return 0;
}

/* The seven buffers a pass may read, t0-t6 in nr_xess.hlsl, and the two it may write, u0-u1,
 * then the pass over an extent in 8x8 groups. A pass that reads or writes fewer is given a
 * buffer for each of the rest that it never touches. */
static void bind_all(ID3D12GraphicsCommandList *list, const void *k, UINT count,
		     ID3D12Resource *const read[7], ID3D12Resource *const written[2], UINT width, UINT height)
{
	ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, count, k, 0);
	for (UINT i = 0; i < 7; i++)
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(list, 1 + i,
			ID3D12Resource_GetGPUVirtualAddress(read[i]));
	for (UINT i = 0; i < 2; i++)
		ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 8 + i,
			ID3D12Resource_GetGPUVirtualAddress(written[i]));
	ID3D12GraphicsCommandList_Dispatch(list, (width + 7) / 8, (height + 7) / 8, 1);
}

/* mode=carry's passes, which read five and write one. */
static void bind_extent(ID3D12GraphicsCommandList *list, const struct constants *k,
			ID3D12Resource *const read[5], ID3D12Resource *written, UINT width, UINT height)
{
	ID3D12Resource *all[7] = { read[0], read[1], read[2], read[3], read[4], read[0], read[0] };
	ID3D12Resource *out[2] = { written, written };
	bind_all(list, k, sizeof *k / 4, all, out, width, height);
}

/* ... over the colour's extent. */
static void bind(ID3D12GraphicsCommandList *list, const struct constants *k,
		 ID3D12Resource *const read[5], ID3D12Resource *written)
{
	bind_extent(list, k, read, written, k->width, k->height);
}

/* Records the capture, the trackers and the change on the game's list, ahead of XeSS.
 * Returns the texture XeSS should read instead of the game's colour, or NULL to leave it
 * alone.
 *
 * The colour and the motion vectors are in NON_PIXEL_SHADER_RESOURCE, as XeSS requires,
 * and go back to it. Our buffers start and end every execute in COMMON, so their states
 * never depend on where one command list ends and the next begins. No descriptor heap is
 * touched; the compute root signature and pipeline are, and XeSS sets its own straight
 * after. */
static ID3D12Resource *record(ID3D12GraphicsCommandList *list, const xess_d3d12_execute_params_t *p)
{
	D3D12_RESOURCE_DESC desc;
	ID3D12Resource_GetDesc(p->pColorTexture, &desc);
	UINT width = p->inputWidth ? p->inputWidth : (UINT)desc.Width;
	UINT height = p->inputHeight ? p->inputHeight : desc.Height;
	UINT texel;
	int kind = kind_of(desc.Format, &texel);
	static int told;
	/* MATCH and APPLY work in scene light, through the proxy: a display picture is the cut's */
	if (kind < 0 || display_kind(kind) || (UINT64)p->inputColorBase.x + width > desc.Width
	    || (UINT64)p->inputColorBase.y + height > desc.Height) {
		if (!told++)
			say("colour format %d, %ux%u at (%u, %u) in %llux%u: not handled%s; XeSS gets it as it is\n",
			    desc.Format, width, height, p->inputColorBase.x, p->inputColorBase.y,
			    desc.Width, desc.Height,
			    kind >= 0 && display_kind(kind) ? " by mode=carry (8 bits a channel: mode=after or before)" : "");
		return NULL;
	}
	ID3D12Device *device = NULL;
	if (FAILED(ID3D12GraphicsCommandList_GetDevice(list, &IID_ID3D12Device, (void **)&device)))
		return NULL;
	if (device != nr.device || width != nr.width || height != nr.height || desc.Format != nr.format) {
		say("colour %ux%u format %d at (%u, %u) in a %llux%u texture; motion %s, depth %s, "
		    "exposure %g, jitter (%.3f, %.3f)\n", width, height, desc.Format,
		    p->inputColorBase.x, p->inputColorBase.y, desc.Width, desc.Height,
		    p->pVelocityTexture ? "yes" : "no", p->pDepthTexture ? "yes" : "no",
		    p->exposureScale, p->jitterOffsetX, p->jitterOffsetY);
		if (rebuild(device, width, height, desc.Format, kind, texel) != 0) {
			say("setup failed; from here on %s gets every frame as it is\n", upscaler);
			nr.broken = 1;
		}
	}
	ID3D12Device_Release(device);
	if (nr.broken) return NULL;
	ID3D12GraphicsCommandList2 *list2 = NULL;
	if (FAILED(ID3D12GraphicsCommandList_QueryInterface(list, &IID_ID3D12GraphicsCommandList2,
			(void **)&list2))) {
		say("the command list has no WriteBufferImmediate; XeSS gets every frame as it is\n");
		nr.broken = 1;
		return NULL;
	}
	UINT motion_width = 0, motion_height = 0;
	DXGI_FORMAT motion_format = DXGI_FORMAT_UNKNOWN;
	int warp = config.warp && motion_region(p, width, height, &motion_width, &motion_height, &motion_format)
		   && ensure_motion(motion_width, motion_height, motion_format) == 0;
	float jitter[2] = { p->jitterOffsetX * xess.jitter[0], p->jitterOffsetY * xess.jitter[1] };
	int recording = 0, slot = 0;
	LONG asked = InterlockedExchange(&record_asked, 0);
	if (asked > 0 && !(warp && record_start((int)asked, motion_width, motion_height)))
		say("no recording: %s\n", warp ? "its buffers or folder could not be made"
					      : "this frame has no motion vectors to record");
	if (rec.left > 0 && warp && rec.width == width && rec.height == height
	    && rec.motion_width == motion_width && rec.motion_height == motion_height) {
		slot = (int)(rec.next % RECORD_SLOTS);
		for (ULONGLONG until = GetTickCount64() + 2000; rec.slot[slot].full && GetTickCount64() < until; )
			Sleep(1);
		recording = !rec.slot[slot].full;
		if (!recording) {
			say("the recording's writer fell 2 s behind; stopped at %u frames\n", rec.index);
			rec.left = 0;
		}
	}

	/* `sync`: the worker has the frame before (the game submitted it after its execute
	 * returned); its answer is published before the worker lets go of it, so once it does,
	 * this frame takes a change one frame old and is captured itself. A second without an
	 * answer — a game that submits late, or no daemon — and the frame goes on as it would. */
	if (config.sync) {
		ULONGLONG until = GetTickCount64() + 1000;
		for (;;) {
			AcquireSRWLockExclusive(&nr.lock);
			int busy = nr.capture != 0;
			ReleaseSRWLockExclusive(&nr.lock);
			ULONGLONG now = GetTickCount64();
			if (!busy) break;
			if (now >= until) {
				static ULONGLONG said;
				if (!said || now - said >= 5000) {
					said = now;
					say("sync: no answer to the frame before after 1 s; this one goes on without\n");
				}
				break;
			}
			WaitForSingleObject(nr.idle, (DWORD)(until - now));
		}
	}

	float white = scene_white(p);   /* XeSS multiplies the colour by the exposure */
	uint32_t sequence = ++nr.sequence;
	AcquireSRWLockExclusive(&nr.lock);
	if (p->resetHistory) {                  /* a cut: the change belongs to the old shot */
		nr.ready = -1;
		nr.epoch++;
		nr.rising = 1;
	}
	uint32_t in_flight = nr.capture ? nr.capture_sequence : 0;
	int capture = nr.capture == 0;
	if (capture) {
		nr.capture = 3;                 /* the worker's to take once all of it is recorded */
		nr.capture_sequence = sequence;
		nr.capture_epoch = nr.epoch;
		nr.capture_white = white;
		nr.capture_jitter[0] = jitter[0];
		nr.capture_jitter[1] = jitter[1];
	}
	int change = nr.ready;
	/* A new change: the one applied till now gives way to it over as many frames as a change
	 * takes to come, so NR's detail turns from one answer into the next instead of jumping
	 * a few times a second — the network does not draw the same detail twice. */
	if (change != nr.applied) {
		nr.fading = change >= 0 ? nr.applied : -1;
		if (change >= 0 && nr.applied >= 0) {
			nr.fade_start = sequence;
			if (nr.arrived)
				nr.period = 0.75f * nr.period + 0.25f * (float)(sequence - nr.arrived);
		}
		if (change >= 0 && nr.applied < 0) nr.rise_start = sequence;
		nr.applied = change;
		nr.arrived = sequence;
	}
	float fade = 1;
	if (nr.fading >= 0) {
		fade = (float)(sequence - nr.fade_start + 1) / (nr.period > 1 ? nr.period : 1);
		if (fade >= 1) {
			nr.fading = -1;
			fade = 1;
		}
	}
	/* The first change after a cut comes in over a period from nothing, as later ones turn
	 * into each other: a few frames of the plain shot, then NR's look all at once, a few times
	 * a cutscene, read as the picture jumping. */
	float rise = 1;
	if (nr.rising && change >= 0) {
		rise = (float)(sequence - nr.rise_start + 1) / (nr.period > 1 ? nr.period : 1);
		if (rise >= 1) {
			nr.rising = 0;
			rise = 1;
		}
	}
	int old = nr.fading;
	uint32_t anchor = 0, old_anchor = 0;
	float shift[2] = { 0, 0 }, old_shift[2] = { 0, 0 };
	if (change >= 0) {
		nr.change_used[change] = sequence;
		anchor = nr.change_anchor[change];
		shift[0] = nr.change_jitter[change][0] - jitter[0];
		shift[1] = nr.change_jitter[change][1] - jitter[1];
	}
	if (old >= 0) {
		nr.change_used[old] = sequence;
		old_anchor = nr.change_anchor[old];
		old_shift[0] = nr.change_jitter[old][0] - jitter[0];
		old_shift[1] = nr.change_jitter[old][1] - jitter[1];
	}
	ReleaseSRWLockExclusive(&nr.lock);

	/* The trackers: one follows the frame the newest change came from, one the frame of the
	 * change fading out, one the frame NR has now, and a capture starts one afresh. Any other
	 * is done with. */
	int updates[TRACKERS], update_count = 0, fresh = -1, use = -1, use_old = -1;
	for (int t = 0; t < TRACKERS; t++) {
		int wanted = (change >= 0 && nr.tracker[t].anchor == anchor)
			     || (old >= 0 && nr.tracker[t].anchor == old_anchor)
			     || nr.tracker[t].anchor == in_flight;
		if (!warp || p->resetHistory || !wanted) nr.tracker[t].live = 0;
		if (!nr.tracker[t].live) continue;
		updates[update_count++] = t;
		if (change >= 0 && nr.tracker[t].anchor == anchor) use = t;
		if (old >= 0 && nr.tracker[t].anchor == old_anchor) use_old = t;
	}
	if (warp && capture)
		for (int t = 0; t < TRACKERS && fresh < 0; t++)
			if (!nr.tracker[t].live) fresh = t;
	ID3D12Resource *motion_now = warp ? nr.motion[nr.motion_next] : NULL;
	ID3D12Resource *motion_before = warp && nr.motion_previous && !p->resetHistory
					? nr.motion[1 - nr.motion_next] : NULL;
	int apply = change >= 0;
	int jobs = update_count + (fresh >= 0);
	int claiming = warp && update_count > 0;      /* CLAIM, for the trackers TRACK carries on */

	ID3D12GraphicsCommandList *l = list;
	struct batch b = { .count = 0 };
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		source = D3D12_RESOURCE_STATE_COPY_SOURCE, dest = D3D12_RESOURCE_STATE_COPY_DEST,
		write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

	/* the copies */
	if (capture || apply || recording) add(&b, p->pColorTexture, read, source);
	if (apply) add(&b, nr.staging, common, dest);
	if (warp) {
		add(&b, p->pVelocityTexture, read, source);
		add(&b, motion_now, common, dest);
	}
	flush(l, &b);
	D3D12_BOX box = { p->inputColorBase.x, p->inputColorBase.y, 0,
			  p->inputColorBase.x + width, p->inputColorBase.y + height, 1 };
	D3D12_TEXTURE_COPY_LOCATION colour = { .pResource = p->pColorTexture,
		.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
	D3D12_TEXTURE_COPY_LOCATION into = { .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
		.PlacedFootprint = nr.footprint };
	if (capture) {
		into.pResource = nr.readback;
		ID3D12GraphicsCommandList_CopyTextureRegion(l, &into, 0, 0, 0, &colour, &box);
	}
	if (apply) {
		into.pResource = nr.staging;
		ID3D12GraphicsCommandList_CopyTextureRegion(l, &into, 0, 0, 0, &colour, &box);
	}
	if (warp) {
		D3D12_BOX region = { p->inputMotionVectorBase.x, p->inputMotionVectorBase.y, 0,
				     p->inputMotionVectorBase.x + motion_width,
				     p->inputMotionVectorBase.y + motion_height, 1 };
		D3D12_TEXTURE_COPY_LOCATION vectors = { .pResource = p->pVelocityTexture,
			.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
		D3D12_TEXTURE_COPY_LOCATION to = { .pResource = motion_now,
			.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = nr.motion_footprint };
		ID3D12GraphicsCommandList_CopyTextureRegion(l, &to, 0, 0, 0, &vectors, &region);
		if (recording) {
			into.pResource = rec.colour[slot];
			ID3D12GraphicsCommandList_CopyTextureRegion(l, &into, 0, 0, 0, &colour, &box);
			to.pResource = rec.motion[slot];
			ID3D12GraphicsCommandList_CopyTextureRegion(l, &to, 0, 0, 0, &vectors, &region);
		}
	}

	/* what the passes read, readable; what they write, writable */
	if (capture || apply || recording) add(&b, p->pColorTexture, source, read);
	if (warp) {
		add(&b, p->pVelocityTexture, source, read);
		add(&b, motion_now, dest, read);
		if (motion_before) add(&b, motion_before, common, read);
	}
	for (int i = 0; i < update_count; i++) {
		int t = updates[i], c = nr.tracker[t].current;
		add(&b, nr.tracker[t].buffer[c], common, read);
		add(&b, nr.tracker[t].buffer[1 - c], common, write);
	}
	if (fresh >= 0) add(&b, nr.tracker[fresh].buffer[1 - nr.tracker[fresh].current], common, write);
	if (claiming) add(&b, nr.claims, common, write);
	if (apply) {
		add(&b, nr.staging, dest, read);
		add(&b, nr.matched, common, write);
		add(&b, nr.sums, common, write);
		add(&b, nr.output, common, write);
		if (nr.mixed_state != dest) add(&b, nr.mixed, nr.mixed_state, dest);
	}
	flush(l, &b);

	if (jobs || apply) ID3D12GraphicsCommandList_SetComputeRootSignature(l, nr.signature);
	if (jobs) {
		struct constants k = {
			.width = width, .height = height,
			.motion_pitch = motion_pitch_word(),
			.motion_size = { motion_width, motion_height },
			.motion_scale = { xess.velocity[0] * width / motion_width,
					  xess.velocity[1] * height / motion_height },
			.motion_texels = { (float)motion_width / width, (float)motion_height / height },
			.jitter = { jitter[0], jitter[1] },
			.previous_jitter = { nr.previous_jitter[0], nr.previous_jitter[1] },
			.vectors = (uint32_t)claiming | (claiming && motion_before ? 2u : 0u),
		};
		if (claiming) {
			/* CLEAR, then CLAIM: which surfaces came from each of the last frame's pixels */
			ID3D12Resource *vectors[5] = { motion_now, motion_now, motion_now, motion_now, motion_now };
			ID3D12GraphicsCommandList_SetPipelineState(l, nr.clear_pipeline);
			bind(l, &k, vectors, nr.claims);
			D3D12_RESOURCE_BARRIER cleared = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
							   .UAV = { .pResource = nr.claims } };
			ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &cleared);
			ID3D12GraphicsCommandList_SetPipelineState(l, nr.claim_pipeline);
			bind(l, &k, vectors, nr.claims);
			add(&b, nr.claims, write, read);
			flush(l, &b);
		}
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.track_pipeline);
		for (int i = 0; i < update_count; i++) {
			int t = updates[i], c = nr.tracker[t].current;
			ID3D12Resource *read_by[5] = { motion_now, nr.tracker[t].buffer[c], nr.claims,
						       motion_before ? motion_before : motion_now, motion_now };
			bind(l, &k, read_by, nr.tracker[t].buffer[1 - c]);
		}
		if (fresh >= 0) {
			ID3D12Resource *read_by[5] = { motion_now, motion_now, motion_now, motion_now,
						       motion_now };
			k.reset = 1;
			bind(l, &k, read_by, nr.tracker[fresh].buffer[1 - nr.tracker[fresh].current]);
		}
		for (int i = 0; i < update_count; i++) {
			int t = updates[i];
			add(&b, nr.tracker[t].buffer[1 - nr.tracker[t].current], write, read);
			nr.tracker[t].current ^= 1;
		}
		if (fresh >= 0) {
			add(&b, nr.tracker[fresh].buffer[1 - nr.tracker[fresh].current], write, read);
			nr.tracker[fresh].current ^= 1;
			nr.tracker[fresh].live = 1;
			nr.tracker[fresh].anchor = sequence;
		}
		flush(l, &b);
	}
	if (apply) {
		/* Through the trackers when the newest change has one, and the change fading out
		 * along with it only when that one has too; unwarped, both are read in place. */
		int warped = use >= 0;
		int fading = old >= 0 && (!warped || use_old >= 0);
		struct constants k = {
			.width = width, .height = height, .pitch = nr.footprint.Footprint.RowPitch,
			.kind = (uint32_t)nr.kind, .white = white, .strength = config.strength * rise,
			.change_pitch = width * 16, .warp = (uint32_t)warped, .shift = { shift[0], shift[1] },
			.fading = (uint32_t)fading, .old_shift = { old_shift[0], old_shift[1] },
			.fade = fade, .cell = CELL, .cells = { nr.cells_width, nr.cells_height },
			.match_from = config.match_from, .match_to = config.match_to,
			.jitter = { jitter[0], jitter[1] }, .vectors = (uint32_t)warp,
		};
		if (warp) {             /* REDUCE and APPLY fill by the vectors too */
			k.motion_pitch = motion_pitch_word();
			k.motion_size[0] = motion_width;
			k.motion_size[1] = motion_height;
			k.motion_scale[0] = xess.velocity[0] * width / motion_width;
			k.motion_scale[1] = xess.velocity[1] * height / motion_height;
			k.motion_texels[0] = (float)motion_width / width;
			k.motion_texels[1] = (float)motion_height / height;
		}
		/* MATCH: each change where its tracker says, and how far to trust it */
		ID3D12Resource *matching[5] = {
			nr.staging, nr.change[change],
			warped ? nr.tracker[use].buffer[nr.tracker[use].current] : nr.staging,
			fading ? nr.change[old] : nr.change[change],
			fading && warped ? nr.tracker[use_old].buffer[nr.tracker[use_old].current] : nr.staging,
		};
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.match_pipeline);
		bind(l, &k, matching, nr.matched);
		add(&b, nr.matched, write, read);
		flush(l, &b);
		/* REDUCE: what was trusted, summed over cells, one thread a cell */
		ID3D12Resource *reducing[5] = { nr.matched, warp ? motion_now : nr.matched, nr.matched,
						nr.matched, nr.matched };
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.reduce_pipeline);
		bind_extent(l, &k, reducing, nr.sums, nr.cells_width, nr.cells_height);
		add(&b, nr.sums, write, read);
		flush(l, &b);
		/* APPLY: the change, and the fill where it was not trusted, into the colour */
		ID3D12Resource *applying[5] = { nr.staging, nr.matched, nr.sums, warp ? motion_now : nr.staging,
						nr.staging };
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.pipeline);
		bind(l, &k, applying, nr.output);
	}

	/* everything of ours back to COMMON, the result into the texture XeSS reads */
	for (int i = 0; i < update_count; i++) {
		int t = updates[i];
		add(&b, nr.tracker[t].buffer[0], read, common);
		add(&b, nr.tracker[t].buffer[1], read, common);
	}
	if (fresh >= 0) add(&b, nr.tracker[fresh].buffer[nr.tracker[fresh].current], read, common);
	if (claiming) add(&b, nr.claims, read, common);
	if (warp) {
		add(&b, motion_now, read, common);
		if (motion_before) add(&b, motion_before, read, common);
	}
	if (apply) {
		add(&b, nr.staging, read, common);
		add(&b, nr.matched, read, common);
		add(&b, nr.sums, read, common);
		add(&b, nr.output, write, source);
	}
	flush(l, &b);
	if (apply) {
		D3D12_TEXTURE_COPY_LOCATION from = { .pResource = nr.output,
			.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = nr.footprint };
		D3D12_TEXTURE_COPY_LOCATION mixed = { .pResource = nr.mixed,
			.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
		ID3D12GraphicsCommandList_CopyTextureRegion(l, &mixed, 0, 0, 0, &from, NULL);
		add(&b, nr.output, source, common);
		add(&b, nr.mixed, dest, read);
		flush(l, &b);
		nr.mixed_state = read;
	}
	int check = capture && use >= 0;
	if (check) {
		ID3D12Resource *offsets = nr.tracker[use].buffer[nr.tracker[use].current];
		add(&b, offsets, common, source);
		flush(l, &b);
		ID3D12GraphicsCommandList_CopyBufferRegion(l, nr.check_readback, 0, offsets, 0,
							   (UINT64)width * height * 8);
		add(&b, offsets, source, common);
		flush(l, &b);
	}
	if (warp) {
		nr.motion_next ^= 1;
		nr.motion_previous = 1;
	} else {
		nr.motion_previous = 0;
	}
	nr.previous_jitter[0] = jitter[0];
	nr.previous_jitter[1] = jitter[1];

	D3D12_WRITEBUFFERIMMEDIATE_PARAMETER mark = {
		ID3D12Resource_GetGPUVirtualAddress(nr.marker), sequence };
	D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
	ID3D12GraphicsCommandList2_WriteBufferImmediate(list2, 1, &mark, &mode);
	ID3D12GraphicsCommandList2_Release(list2);
	if (recording) {
		rec.slot[slot].sequence = sequence;
		rec.slot[slot].index = rec.index++;
		rec.slot[slot].jitter[0] = p->jitterOffsetX;
		rec.slot[slot].jitter[1] = p->jitterOffsetY;
		rec.slot[slot].exposure = exposure_of(p);
		rec.slot[slot].reset = p->resetHistory;
		InterlockedExchange(&rec.slot[slot].full, 1);
		rec.next++;
		if (--rec.left == 0) say("recorded %u frames into %ls\n", rec.index, rec.dir);
		SetEvent(rec.wake);
	}
	if (capture) {
		AcquireSRWLockExclusive(&nr.lock);
		nr.capture = 1;
		nr.capture_check = check;
		nr.check_anchor = anchor;
		nr.check_shift[0] = shift[0];
		nr.check_shift[1] = shift[1];
		ReleaseSRWLockExclusive(&nr.lock);
		SetEvent(nr.wake);
	}
	return apply ? nr.mixed : NULL;
}

/* ---- mode=cut: the list cut at XeSS, and NR's answer to that very frame ----
 *
 * One set of shared buffers and one fence for the session: the queue runs the halves in
 * order, so a frame's first half, which writes the input, runs only once the daemon is done
 * with the frame before (its V + 1), and the answer is read before the next frame's is
 * written. A session lasts as long as the colour and the device do; when a frame goes
 * unanswered (the daemon restarted, or its session failed), a new one comes 5 s later on the
 * same buffers with a new fence, so a daemon started again takes the game back by itself. */

/* nr_xess.hlsl's cbuffer for ENCODE and COMPOSE, field for field; the rest of the 32 root
 * constants unused. */
struct cut_constants {
	uint32_t width, height, pitch, kind;
	float white, strength;
	uint32_t frame[2];
	uint32_t motion_pitch, offsets;
	uint32_t motion_size[2];
	float motion_scale[2];
	float motion_texels[2];
	float jitter[2];
	float previous_jitter[2];
	uint32_t options;                /* NR_OPTION_* */
	uint32_t carried_pitch;          /* LAY: bytes between rows of our XeSS's output */
	float neutral;                   /* LAY: what our XeSS returns for an unchanged carrier, less 0.5 */
	uint32_t align;                  /* nr_xess.hlsl's: a uint2 starts the next four constants */
	uint32_t other_size[2];          /* SHRINK: the output's extent; SPREAD: the smaller frame's */
	float other_scale[2];            /* ... over this pass's extent, divided on the CPU: exact where it is */
	uint32_t output_base[2];          /* the output region in the game's texture */
	float async_match_from;           /* async color disocclusion fade start (sRGB 0..1) */
	float async_match_to;             /* async color disocclusion fade end (sRGB 0..1) */
	uint32_t unused[8];
};

_Static_assert(sizeof(struct cut_constants) == 40 * 4, "the root signature takes 40 constants");
_Static_assert(offsetof(struct cut_constants, other_size) == 24 * 4, "nr_xess.hlsl starts other_size at 96 bytes");
_Static_assert(offsetof(struct cut_constants, output_base) == 28 * 4, "nr_xess.hlsl starts output_base at 112 bytes");
_Static_assert(offsetof(struct cut_constants, async_match_from) == 30 * 4, "nr_xess.hlsl starts async_match_from at 120 bytes");

/* What one frame's cut hands the daemon: its fence, held, since the session may close before
 * the worker gets to it, the frame's value V, the session it belongs to, the V of the frame
 * its offsets lead back to, or 0 when it has none to follow, and whether the game started its
 * history over at this frame. */
struct handover {
	ID3D12Fence *fence;
	uint64_t value, session, previous;
	int reset;
	int shrunk;                    /* `shrink` made the frame: the daemon takes it at scale 1 */
	int prime;                     /* the session's first frame: the game's queue does not wait for it */
	int async_launch;              /* decoupled async launch: no Wait(V+1), clear inflight on discard */
	int async_wait;                /* bounded async wait: only Wait(V+1), clear wait_queued on discard */
	LARGE_INTEGER queued;
};

#define HANDOVERS 16

/* ---- Optional in-process C engine (work\nr_inproc.dll) ---- */

static struct {
	HMODULE module;
	nr_inproc_engine *engine;
	nr_inproc_create_fn create;
	nr_inproc_exchange_fn exchange;
	nr_inproc_destroy_fn destroy;
	nr_inproc_device_fn device;
	int tried;
	int failed;
	uint64_t session;            /* the last session it was asked to take */
	char device_name[256];
} inproc;

static void inproc_log_cb(const char *line, void *user)
{
	(void)user;
	if (line && line[0]) say("inproc: %s\n", line);
}

/* nr-env.txt's lines the engine reads itself: every XMX_ and NR_ name, as the daemon's environment
 * has them, but those that say where things are (its config does) or are the daemon's own, the
 * layer's or the launcher's, which have no place in the game's environment. Listed the other way, the
 * engine's names left out went unheard: Setup's "Measure how much NR changes each frame", and the
 * NR_WIDE_E4M3 a B580's owner was told to add (#62). */
static int inproc_env_allowed(const wchar_t *name)
{
	static const wchar_t *const others[] = {   /* by how they begin */
		L"NR_ROOT", L"NR_SETTINGS", L"NR_PYTHON", L"NR_DAEMON", L"NR_INPROC", L"NR_KEEP_BLOCKS",
		L"NR_LAYER_", L"NR_GPU_", L"NR_GAME_EXE", L"NR_LAUNCH_STATE", L"NR_REAL_VULKAN",
	};
	if (!_wcsnicmp(name, L"XMX_", 4)) return 1;
	if (_wcsnicmp(name, L"NR_", 3)) return 0;
	for (size_t i = 0; i < sizeof others / sizeof others[0]; i++)
		if (!_wcsnicmp(name, others[i], wcslen(others[i]))) return 0;
	return 1;
}

/* Applied BEFORE LoadLibraryExW(nr_inproc.dll) so nr_inproc.dll and libxmx.dll capture
 * these values when their static /MT CRTs initialize _environ. */
static void inproc_apply_env(void)
{
	for (int i = 0; i < env_count; i++) {
		if (inproc_env_allowed(env_lines[i].name))
			SetEnvironmentVariableW(env_lines[i].name, env_lines[i].value);
	}
	if (config.async_cadence > 0 && !env_value(L"XMX_QUEUE_PRIORITY")
	    && !GetEnvironmentVariableW(L"XMX_QUEUE_PRIORITY", NULL, 0)) {
		SetEnvironmentVariableW(L"XMX_QUEUE_PRIORITY", L"high");
		say("async mode active: starting in-process engine with XMX_QUEUE_PRIORITY=high\n");
	}
}

static int file_exists_w(const wchar_t *path)
{
	DWORD a = GetFileAttributesW(path);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* The check of the GPU a daemon makes before it loads the network (nr_check_device): the half
 * rounding and the matrix shape, which a driver may get wrong, and the network then draws a wrong
 * picture (#48). The daemon's executable makes it for the engine too, in a process of its own, 0.1 s;
 * its lines go to the daemon's log. 0 where the GPU does not pass. */
static int inproc_gpu_passes(const wchar_t *work_dir)
{
	const wchar_t *half = env_value(L"NR_SKIP_HALF_CHECK"), *shape = env_value(L"NR_SKIP_SHAPE_CHECK");
	if (half && !wcscmp(half, L"1") && shape && !wcscmp(shape, L"1")) return 1;
	wchar_t exe[1100], command[2400];
	_snwprintf_s(exe, 1100, _TRUNCATE, L"%ls\\nr_daemon.exe", work_dir);
	if (!file_exists_w(exe)) {
		say("there is no nr_daemon.exe beside nr_inproc.dll to check the GPU with; it goes unchecked\n");
		return 1;
	}
	_snwprintf_s(command, 2400, _TRUNCATE, L"\"%ls\" --device-probe \"%ls\"", exe, work_dir);
	DWORD id = 0, error = 0, code = 1;
	HANDLE process = run_with_log(command, &id, &error);
	if (!process) {
		say("the check of the GPU could not be started (error %lu); it goes unchecked\n", error);
		return 1;
	}
	int ended = WaitForSingleObject(process, 30000) == WAIT_OBJECT_0;
	if (!ended) TerminateProcess(process, 1);
	else GetExitCodeProcess(process, &code);
	CloseHandle(process);
	if (code)
		say("the GPU did not pass NR's check (%s)\n", ended ? "the daemon's log says which part" : "no end in 30 s");
	return code == 0;
}

static int inproc_ensure(void)
{
	if (inproc.engine) return 1;
	if (inproc.failed) return 0;
	inproc.tried = 1;

	wchar_t root[1024] = L"", work_dir[1024] = L"", dll_path[1100] = L"";
	if (config.inproc_root[0]) {
		if (!MultiByteToWideChar(CP_UTF8, 0, config.inproc_root, -1, root, 1024)) {
			inproc.failed = 1;
			return 0;
		}
	} else {
		const wchar_t *env_root = env_value(L"NR_ROOT");
		if (env_root && env_root[0]) wcsncpy_s(root, 1024, env_root, _TRUNCATE);
	}
	if (!root[0]) {
		say("inproc=1, but no NR_ROOT is set; falling back to nr_daemon\n");
		inproc.failed = 1;
		return 0;
	}
	size_t rlen = wcslen(root);
	while (rlen > 1 && (root[rlen - 1] == L'\\' || root[rlen - 1] == L'/')) root[--rlen] = L'\0';

	_snwprintf_s(work_dir, 1024, _TRUNCATE, L"%ls\\work", root);
	_snwprintf_s(dll_path, 1100, _TRUNCATE, L"%ls\\nr_inproc.dll", work_dir);
	if (!file_exists_w(dll_path)) {
		wcsncpy_s(work_dir, 1024, root, _TRUNCATE);
		_snwprintf_s(dll_path, 1100, _TRUNCATE, L"%ls\\nr_inproc.dll", work_dir);
		if (!file_exists_w(dll_path)) {
			say("inproc=1, but nr_inproc.dll was not found under %ls; falling back to nr_daemon\n",
			    root);
			inproc.failed = 1;
			return 0;
		}
	}

	if (!inproc_gpu_passes(work_dir)) {
		say("no in-process engine on this GPU; falling back to nr_daemon, which makes the check too\n");
		inproc.failed = 1;
		return 0;
	}
	inproc_apply_env();
	/* Prevent an active Vulkan layer from wrapping libxmx's own Vulkan instance. */
	wchar_t prev_disable[64] = L"";
	int had_disable = GetEnvironmentVariableW(L"DISABLE_NR_LAYER", prev_disable, 64) > 0;
	int layer_on = GetEnvironmentVariableW(L"ENABLE_NR_LAYER", NULL, 0) > 0;
	if (layer_on) SetEnvironmentVariableW(L"DISABLE_NR_LAYER", L"1");

	HMODULE mod = LoadLibraryExW(dll_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!mod) {
		DWORD le = GetLastError();
		if (layer_on) SetEnvironmentVariableW(L"DISABLE_NR_LAYER", had_disable ? prev_disable : NULL);
		say("cannot load nr_inproc.dll (error %lu); falling back to nr_daemon\n", le);
		inproc.failed = 1;
		return 0;
	}
	inproc.module = mod;
	inproc.create = (nr_inproc_create_fn)(void *)GetProcAddress(mod, "nr_inproc_create");
	inproc.exchange = (nr_inproc_exchange_fn)(void *)GetProcAddress(mod, "nr_inproc_exchange");
	inproc.destroy = (nr_inproc_destroy_fn)(void *)GetProcAddress(mod, "nr_inproc_destroy");
	inproc.device = (nr_inproc_device_fn)(void *)GetProcAddress(mod, "nr_inproc_device");
	if (!inproc.create || !inproc.exchange || !inproc.destroy || !inproc.device) {
		FreeLibrary(mod);
		inproc.module = NULL;
		if (layer_on) SetEnvironmentVariableW(L"DISABLE_NR_LAYER", had_disable ? prev_disable : NULL);
		say("nr_inproc.dll is missing required exports; falling back to nr_daemon\n");
		inproc.failed = 1;
		return 0;
	}

	char work_u8[1024] = "", settings_u8[1024] = "", log_u8[1024] = "";
	WideCharToMultiByte(CP_UTF8, 0, work_dir, -1, work_u8, sizeof work_u8, NULL, NULL);
	const wchar_t *sp = env_value(L"NR_SETTINGS");
	if (!sp || !sp[0]) sp = daemon_scale.path;
	if (sp && sp[0]) WideCharToMultiByte(CP_UTF8, 0, sp, -1, settings_u8, sizeof settings_u8, NULL, NULL);
	const wchar_t *lp = env_value(L"NR_LAYER_LOG");
	wchar_t env_lp[1024] = L"";
	if ((!lp || !lp[0]) && GetEnvironmentVariableW(L"NR_LAYER_LOG", env_lp, 1024) > 0)
		lp = env_lp;
	if (lp && lp[0]) WideCharToMultiByte(CP_UTF8, 0, lp, -1, log_u8, sizeof log_u8, NULL, NULL);

	const wchar_t *pr = env_value(L"NR_PRESET");
	char preset = (pr && (pr[0] == L'B' || pr[0] == L'b') && pr[1] == L'\0') ? 'B' : 'A';
	if (!pr) {
		wchar_t env_pr[8] = L"";
		if (GetEnvironmentVariableW(L"NR_PRESET", env_pr, 8) == 1
		    && (env_pr[0] == L'B' || env_pr[0] == L'b'))
			preset = 'B';
	}
	const wchar_t *cut_test = env_value(L"NR_DX12_CUT_TEST");
	int game_resets = !(cut_test && !wcscmp(cut_test, L"1"));

	struct nr_inproc_config cfg = {
		.abi_version = NR_INPROC_ABI_VERSION,
		.work_dir = work_u8,
		.settings_path = settings_u8[0] ? settings_u8 : NULL,
		.log_path = log_u8[0] ? log_u8 : NULL,
		.default_preset = preset,
		.quiet = 0,
		.game_resets = game_resets,
		.log_cb = inproc_log_cb,
		.log_user = NULL,
	};
	char err[512] = "";
	nr_inproc_engine *eng = inproc.create(&cfg, err, sizeof err);
	if (layer_on) SetEnvironmentVariableW(L"DISABLE_NR_LAYER", had_disable ? prev_disable : NULL);
	if (!eng) {
		FreeLibrary(mod);
		inproc.module = NULL;
		inproc.create = NULL;
		inproc.exchange = NULL;
		inproc.destroy = NULL;
		inproc.device = NULL;
		say("in-process engine failed (%s); falling back to nr_daemon\n", err[0] ? err : "unknown error");
		inproc.failed = 1;
		return 0;
	}
	inproc.engine = eng;
	snprintf(inproc.device_name, sizeof inproc.device_name, "%s", inproc.device(eng));
	return 1;
}

static void inproc_shutdown(void)
{
	if (inproc.engine && inproc.destroy) inproc.destroy(inproc.engine);
	inproc.engine = NULL;
	if (inproc.module) FreeLibrary(inproc.module);
	inproc.module = NULL;
	inproc.create = NULL;
	inproc.exchange = NULL;
	inproc.destroy = NULL;
	inproc.device = NULL;
}

/* The engine's GPU context is gone, by a hang or a driver's reset, and every frame it is given would
 * fail until the game is closed: its library makes no second one in a process. A daemon that loses
 * the GPU ends, and the next one starts afresh, so from here on NR goes through a daemon. The dead
 * engine stays as it is: letting it go would call into a driver that has just lost its device, in the
 * game's own process. */
static void inproc_lost(void)
{
	say("the in-process engine lost the GPU; NR goes on through nr_daemon\n");
	inproc.engine = NULL;
	inproc.failed = 1;
}

/* The daemon's side of a control exchange (nr_gpu_rpc.h); test_nr_xess puts its own in. */
static int exchange_rpc(const struct nr_gpu_packet *packet, struct nr_gpu_reply *reply)
{
	if (config.inproc && !inproc.failed) {
		if (packet->action == NR_GPU_RELEASE && !inproc.engine) {
			memset(reply, 0, sizeof *reply);
			return 0;
		}
		if (inproc_ensure()) {
			if (packet->action == NR_GPU_HELLO) inproc.session = packet->session;
			if (inproc.exchange(inproc.engine, packet, reply)) return 1;
			inproc_lost();
			return 0;
		}
	}
	if (packet->action == NR_GPU_RELEASE && packet->session == inproc.session) {
		memset(reply, 0, sizeof *reply);   /* the lost engine's: no daemon knows of it */
		return 0;
	}
	/* With a local launcher we may be the only process that can create the pipe.
	 * Don't spend the RPC's entire 10 s deadline waiting for ourselves. A busy
	 * server, an external daemon and all FRAME/RELEASE calls keep that deadline. */
	if (packet->action == NR_GPU_HELLO && env_count && !WaitNamedPipeA(config.pipe, 1)
	    && GetLastError() == ERROR_FILE_NOT_FOUND) {
		memset(reply, 0, sizeof *reply);
		return 0;
	}
	return nr_gpu_rpc(config.pipe, packet, reply);
}

static int (*exchange_gpu)(const struct nr_gpu_packet *, struct nr_gpu_reply *) = exchange_rpc;

static struct {
	SRWLOCK lock;
	HANDLE wake, thread;
	struct nr_gpu_d3d12 gpu;     /* the buffers and fence the daemon shares, sized to the colour */
	uint64_t session;            /* the current session's id, or 0 */
	volatile LONG hello;         /* 1 the worker is to say HELLO, 2 the daemon has answered it */
	volatile LONG broken;        /* a frame went unanswered: no more cuts until the next session */
	volatile LONG releasing;     /* the worker is to send `release` */
	struct nr_gpu_packet release;
	ULONGLONG retry;             /* when a refused HELLO, or a session a frame broke, is tried again */
	struct handover queue[HANDOVERS];
	unsigned head, count;
	uint64_t last;               /* the newest value handed over */
	uint64_t calls, last_call;   /* executes so far, and the one that handed `last` over */
	float last_jitter[2];        /* that frame's jitter */
	int followed;                /* that frame carries offsets for the daemon's history */
	int primed;                  /* `prime`: 0 none yet, 1 the first frame handed over, 2 answered */
	uint64_t prime_value;        /* that frame's V */
	int prime_gap;               /* frames went whole after it: the next handed over starts the history */
	char said[384];              /* the last reason a frame went through whole */
	uint32_t answered, declined, failed;
	uint64_t window_start, window_frames;
	double window_ms;
} cut = { .lock = SRWLOCK_INIT };

static ID3D12Resource *handed;      /* what the last execute gave XeSS, for replay_nr_xess */
static int cut_now;                 /* ... and whether NR's answer reaches its frame */

static void say_line(const char *line)
{
	say("cut: %s\n", line);
}

/* Why this frame went to the upscaler whole, when that changes. */
static void cut_said(const char *why)
{
	if (!strcmp(why, cut.said)) return;
	snprintf(cut.said, sizeof cut.said, "%s", why);
	say("this frame goes to %s without NR: %s\n", upscaler, why);
}

/* The frame's queue waits on the GPU for V + 1. Where the daemon cannot give it, this does,
 * from the CPU, once the queue has reached V: earlier, the queue's own signal of V would take
 * the fence back, and the wait would never end. */
static void unblock(ID3D12Fence *fence, uint64_t value)
{
	if (ID3D12Fence_GetCompletedValue(fence) > value) return;
	HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
	if (event && SUCCEEDED(ID3D12Fence_SetEventOnCompletion(fence, value, event)))
		WaitForSingleObject(event, 10000);
	if (event) CloseHandle(event);
	if (ID3D12Fence_GetCompletedValue(fence) == value) ID3D12Fence_Signal(fence, value + 1);
	else if (ID3D12Fence_GetCompletedValue(fence) < value)
		say("the game's queue did not reach frame %llu's copy in 10 s; its wait is left to it\n",
		    (unsigned long long)value);
}

static void say_hello(void)
{
	struct nr_gpu_packet packet;
	AcquireSRWLockShared(&cut.lock);
	nr_gpu_d3d12_packet(&cut.gpu, NR_GPU_HELLO, 0, &packet);
	uint32_t width = cut.gpu.width, height = cut.gpu.height;
	ReleaseSRWLockShared(&cut.lock);
	struct nr_gpu_reply reply;
	int ok = exchange_gpu(&packet, &reply);
	if (ok && reply.status == NR_GPU_SUCCESS) {
		InterlockedExchange(&cut.hello, 2);
		if (inproc.engine)
			say("in-process NR engine takes this game's %ux%u frames on the GPU (%s)\n",
			    width, height, inproc.device_name);
		else
			say("the daemon at %s takes this game's %ux%u frames on the GPU (process %u)\n", config.pipe,
			    width, height, reply.detail);
		return;
	}
	if (!ok && !inproc.engine) start_daemon();
	/* While a newly spawned daemon is still warming up its model (~0.5-2 s for nr_daemon.exe),
	 * poll HELLO every 500 ms so toggling NR on shows the effect right away instead of sitting
	 * idle for a full 5 s backoff. After 15 s or on an explicit decline, fall back to 5 s. */
	const ULONGLONG now_tick = GetTickCount64();
	const int warming = !ok && daemon_process && (now_tick - daemon_started < 15000)
		&& WaitForSingleObject(daemon_process, 0) == WAIT_TIMEOUT;
	cut.retry = now_tick + (warming ? 500 : 5000);
	InterlockedExchange(&cut.hello, 0);
	char why[sizeof cut.said];
	if (inproc.engine)
		snprintf(why, sizeof why, "the in-process engine took no D3D12 session, and its log says why; "
			 "asked again every 5 s");
	else
		snprintf(why, sizeof why, "no daemon at %s took a D3D12 session (%s); asked again every %s",
			 config.pipe, ok ? "it declined, and its log says why" : "no answer",
			 warming ? "0.5 s while starting" : "5 s");
	cut_said(why);
}

static void hand_over(struct handover *h)
{
	/* under the lock, as a new session changes both at once */
	struct nr_gpu_packet packet;
	AcquireSRWLockShared(&cut.lock);
	int current = h->session == cut.session && !cut.broken;
	if (current) {
		nr_gpu_d3d12_packet(&cut.gpu, NR_GPU_FRAME, h->value, &packet);
		nr_gpu_d3d12_follow(&packet, h->previous);
		nr_gpu_d3d12_tell_reset(&packet, h->reset);
		nr_gpu_d3d12_tell_shrunk(&packet, h->shrunk);
	}
	ReleaseSRWLockShared(&cut.lock);
	if (!current) {
		unblock(h->fence, h->value);
		return;
	}
	struct nr_gpu_reply reply;
	int ok = exchange_gpu(&packet, &reply);
	if (ok && reply.status == NR_GPU_SUCCESS) {
		cut.answered++;
		panel_count_answer(reply.detail);
		LARGE_INTEGER now, f;
		QueryPerformanceCounter(&now);
		QueryPerformanceFrequency(&f);
		cut.window_ms += (double)(now.QuadPart - h->queued.QuadPart) * 1000 / f.QuadPart;
		cut.window_frames++;
		uint64_t tick = GetTickCount64();
		if (!cut.window_start) cut.window_start = tick;
		if (tick - cut.window_start >= 5000) {
			say("NR: %llu frames in %.1f s, each answered on its own frame, %.1f ms from queue submission "
			    "to reply (includes game queue time), %u declined so far\n", cut.window_frames, (tick - cut.window_start) / 1000.0,
			    cut.window_ms / (double)cut.window_frames, cut.declined);
			cut.window_start = tick;
			cut.window_frames = 0;
			cut.window_ms = 0;
		}
		return;
	}
	if (ok && reply.status == NR_GPU_UNSUPPORTED) {
		/* The daemon has moved the fence on itself; the frame goes on as it was. */
		if (cut.declined++ % 100 == 0)
			say("the daemon declined frame %llu (%u so far); its log says why\n",
			    (unsigned long long)h->value, cut.declined);
		return;
	}
	/* No answer, or the daemon's session failed: it moved the fence where it could, and this
	 * makes sure. Its session is done with either way, and record_cut opens the next after a
	 * pause: a daemon that restarted knows none of this one's. */
	AcquireSRWLockExclusive(&cut.lock);
	int ours = h->session == cut.session;   /* no session opened since the frame was sent */
	if (ours) {
		cut.retry = GetTickCount64() + 5000;
		InterlockedExchange(&cut.broken, 1);
	}
	ReleaseSRWLockExclusive(&cut.lock);
	unblock(h->fence, h->value);
	cut.failed++;
	say("frame %llu: %s%s\n", (unsigned long long)h->value,
	    ok ? "the daemon's session failed, and its log says why" : "no answer from the daemon",
	    ours ? "; a new session is asked for in 5 s" : "");
}

static DWORD WINAPI cut_worker(LPVOID unused)
{
	(void)unused;
	for (;;) {
		WaitForSingleObject(cut.wake, 1000);
		read_settings(0);
		read_daemon_scale(0);
		if (cut.releasing) {
			struct nr_gpu_reply reply;
			exchange_gpu(&cut.release, &reply);
			InterlockedExchange(&cut.releasing, 0);
		}
		if (cut.hello == 1) say_hello();
		ULONGLONG read_at = GetTickCount64();
		for (;;) {
			struct handover h;
			AcquireSRWLockExclusive(&cut.lock);
			int any = cut.count > 0;
			if (any) {
				h = cut.queue[cut.head];
				cut.head = (cut.head + 1) % HANDOVERS;
				cut.count--;
			}
			ReleaseSRWLockExclusive(&cut.lock);
			if (!any) break;
			hand_over(&h);
			ID3D12Fence_Release(h.fence);
			/* While the daemon is slower than the game the queue never empties, and the
			 * settings would be read again only when the game paused (Hogwarts, 10-28). */
			if (GetTickCount64() - read_at >= 1000) {
				read_settings(0);
				read_daemon_scale(0);
				read_at = GetTickCount64();
			}
		}
	}
}

/* Between the halves, on the queue that runs them, inside the game's ExecuteCommandLists: the
 * first half is in the queue. Nothing here waits on the CPU. */
static void run_between(void *user, ID3D12CommandQueue *queue)
{
	struct handover *h = user;
	ID3D12CommandQueue_Signal(queue, h->fence, h->value);          /* the frame is in the input */
	QueryPerformanceCounter(&h->queued);
	AcquireSRWLockExclusive(&cut.lock);
	int room = cut.count < HANDOVERS;
	if (room) {
		cut.queue[(cut.head + cut.count) % HANDOVERS] = *h;        /* the worker releases the fence */
		cut.count++;
	}
	ReleaseSRWLockExclusive(&cut.lock);
	if (room) {
		SetEvent(cut.wake);
		/* the continuation waits for the daemon's V + 1: its answer, or its word there is none;
		 * not for a session's first frame (`prime`), whose answer nothing reads */
		if (!h->prime) ID3D12CommandQueue_Wait(queue, h->fence, h->value + 1);
	} else {
		/* the daemon is sixteen frames behind: this one goes on unanswered */
		ID3D12CommandQueue_Signal(queue, h->fence, h->value + 1);
		ID3D12Fence_Release(h->fence);
	}
	free(h);
}

/* Decoupled async state (shrink-extent anchor buffers + motion trackers).
 * Zero-race invariant: cut.gpu.input and cut.gpu.output are NEVER touched while
 * inflight_value != 0 and GetCompletedValue(cut.gpu.fence) < inflight_value + 1. */
static struct {
	int ready;                          /* buffers built for width x height on device */
	ID3D12Device *device;
	UINT width, height;
	ID3D12Resource *ready_given;        /* W_s * H_s * 4 */
	ID3D12Resource *ready_answer;       /* W_s * H_s * 4 */
	ID3D12Resource *ready_meta;         /* 256 bytes: word 0 = 1 when valid answer stored */
	ID3D12Resource *tracker_ready[2];   /* W_s * H_s * 8, ping-pong */
	ID3D12Resource *tracker_inflight[2];/* W_s * H_s * 8, ping-pong */
	int cur_ready, cur_inflight;
	uint64_t inflight_value;            /* guarded by cut.lock */
	uint64_t inflight_session;          /* guarded by cut.lock */
	int inflight_cut;                   /* resetHistory occurred while job was in flight */
	int inflight_has_motion;            /* tracker_inflight valid since last launch */
	int inflight_shrunk;                /* whether in-flight launch was shrunk */
	int wait_queued;                    /* bounded Wait(inflight_value + 1) already submitted */
	uint64_t harvested_value;           /* fence value already harvested by bounded wait */
	int ready_valid;                    /* CPU hint matching ready_meta */
	int has_motion;                     /* tracker_ready valid */
	int launched_once;
	uint64_t frames_since_launch;
	uint64_t launches, carried, harvested, bounded_waits;
	ULONGLONG said;
} async;

static void async_release(void)
{
	if (async.ready && nr.marker && !wait_for(nr.sequence, 1000))
		say("async: GPU had not finished with async buffers after 1 s; going on\n");
	drop(&async.ready_given);
	drop(&async.ready_answer);
	drop(&async.ready_meta);
	for (int i = 0; i < 2; i++) {
		drop(&async.tracker_ready[i]);
		drop(&async.tracker_inflight[i]);
	}
	async.ready = 0;
	async.device = NULL;
	async.width = async.height = 0;
	async.cur_ready = async.cur_inflight = 0;
	async.ready_valid = 0;
	async.has_motion = 0;
	async.inflight_has_motion = 0;
	async.inflight_cut = 0;
	async.wait_queued = 0;
	async.harvested_value = 0;
	async.launched_once = 0;
	async.frames_since_launch = 0;
}

static int async_pipelines(void)
{
	if (async_pair.tried) return async_pair.ready;
	async_pair.tried = 1;
	const void *code[4] = { nr_xess_harvest_async, nr_xess_track_async,
				nr_xess_spread_async, nr_xess_spread_async_texture };
	SIZE_T sizes[4] = { sizeof nr_xess_harvest_async, sizeof nr_xess_track_async,
			    sizeof nr_xess_spread_async, sizeof nr_xess_spread_async_texture };
	for (int i = 0; i < 4; i++) {
		if (FAILED(ID3D12Device_CreateRootSignature(nr.device, 0, code[i], sizes[i],
			    &IID_ID3D12RootSignature, (void **)&async_pair.root[i]))) return 0;
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {
			.pRootSignature = async_pair.root[i], .CS = { code[i], sizes[i] },
		};
		if (FAILED(ID3D12Device_CreateComputePipelineState(nr.device, &desc,
			    &IID_ID3D12PipelineState, (void **)&async_pair.pipeline[i]))) return 0;
	}
	async_pair.ready = 1;
	return 1;
}

static int async_ensure_buffers(ID3D12Device *device, UINT width, UINT height)
{
	if (async.ready && async.device == device && async.width == width && async.height == height)
		return async_pipelines();
	async_release();
	if (!async_pipelines()) return 0;
	UINT64 pixels = (UINT64)width * height;
	const D3D12_RESOURCE_FLAGS uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON;
	async.ready_given = make_buffer(D3D12_HEAP_TYPE_DEFAULT, pixels * 4, uav, common);
	async.ready_answer = make_buffer(D3D12_HEAP_TYPE_DEFAULT, pixels * 4, uav, common);
	async.ready_meta = make_buffer(D3D12_HEAP_TYPE_DEFAULT, 256, uav, common);
	int ok = async.ready_given && async.ready_answer && async.ready_meta;
	for (int i = 0; i < 2; i++) {
		async.tracker_ready[i] = make_buffer(D3D12_HEAP_TYPE_DEFAULT, pixels * 8, uav, common);
		async.tracker_inflight[i] = make_buffer(D3D12_HEAP_TYPE_DEFAULT, pixels * 8, uav, common);
		ok &= async.tracker_ready[i] && async.tracker_inflight[i];
	}
	if (!ok) {
		async_release();
		return 0;
	}
	async.ready = 1;
	async.device = device;
	async.width = width;
	async.height = height;
	say("async: buffers ready for %ux%u (%.1f MB)\n", width, height, (double)pixels * (2 * 4 + 4 * 8) / 1e6);
	return 1;
}

/* Bounded async wait callback: yields the game's queue until V + 1 completes. */
static void run_between_wait(void *user, ID3D12CommandQueue *queue)
{
	struct handover *h = user;
	ID3D12CommandQueue_Wait(queue, h->fence, h->value + 1);
	ID3D12Fence_Release(h->fence);
	free(h);
}

/* The list was reset or released unexecuted: the frame never reached the queue. */
static void drop_handover(void *user)
{
	struct handover *h = user;
	if (h->async_launch) {
		AcquireSRWLockExclusive(&cut.lock);
		if (h->session == async.inflight_session && h->value == async.inflight_value) {
			async.inflight_value = 0;
			async.inflight_session = 0;
			async.inflight_cut = 0;
			async.wait_queued = 0;
		}
		ReleaseSRWLockExclusive(&cut.lock);
	} else if (h->async_wait) {
		AcquireSRWLockExclusive(&cut.lock);
		if (h->session == async.inflight_session && h->value == async.inflight_value) {
			async.wait_queued = 0;
			if (async.harvested_value == h->value) async.harvested_value = 0;
		}
		ReleaseSRWLockExclusive(&cut.lock);
	}
	ID3D12Fence_Release(h->fence);
	free(h);
}

/* The session's last frame done with its buffers, the daemon told to let them go, and ours
 * let go. */
static void cut_close(void)
{
	if (!cut.session) return;
	if (cut.last) {
		HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
		if (event && SUCCEEDED(ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, cut.last + 1, event))
		    && WaitForSingleObject(event, 2000) != WAIT_OBJECT_0)
			say("the session's last frame was not done with its buffers after 2 s; going on\n");
		if (event) CloseHandle(event);
	}
	AcquireSRWLockExclusive(&cut.lock);
	if (cut.hello == 2) {
		nr_gpu_d3d12_packet(&cut.gpu, NR_GPU_RELEASE, 0, &cut.release);
		InterlockedExchange(&cut.releasing, 1);
	}
	nr_gpu_d3d12_close(&cut.gpu);
	cut.session = 0;
	cut.last = 0;
	async.inflight_value = 0;
	async.inflight_session = 0;
	async.inflight_cut = 0;
	async.wait_queued = 0;
	async.harvested_value = 0;
	async.ready_valid = 0;
	InterlockedExchange(&cut.hello, 0);
	InterlockedExchange(&cut.broken, 0);
	cut.retry = 0;
	ReleaseSRWLockExclusive(&cut.lock);
	if (cut.wake) SetEvent(cut.wake);
}

/* A session's id: this process's, and new each time. */
static uint64_t new_session(void)
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	uint64_t session = ((uint64_t)GetCurrentProcessId() << 40) ^ (uint64_t)now.QuadPart;
	return session ? session : 1;
}

/* After a frame went unanswered: the next session, on the same buffers, which a daemon takes
 * afresh at its HELLO; the old one's frames still queued go on unanswered, being another
 * session's, on the fence they hold. The fence is a new one: a daemon's process ending left the
 * old one at UINT64_MAX (Hogwarts' orbit replayed, 2026-10-28), where the game's queue no longer
 * waits for an answer and takes the frame before's. The buffers stay, so nothing the GPU may
 * still be at goes, and the values go on rising, so no answer of the old session's is taken
 * for one of the new's. */
static int cut_reopen(void)
{
	uint64_t session = new_session();
	AcquireSRWLockExclusive(&cut.lock);
	if (cut.hello == 2) {   /* a daemon whose session failed lets the old one's imports go */
		nr_gpu_d3d12_packet(&cut.gpu, NR_GPU_RELEASE, 0, &cut.release);
		InterlockedExchange(&cut.releasing, 1);
	}
	HRESULT hr = nr_gpu_d3d12_renew_fence(&cut.gpu);
	cut.gpu.session = cut.session = session;
	cut.last = cut.last_call = 0;
	async.inflight_value = 0;
	async.inflight_session = 0;
	async.inflight_cut = 0;
	async.wait_queued = 0;
	async.harvested_value = 0;
	async.ready_valid = 0;
	async.has_motion = 0;
	async.inflight_has_motion = 0;
	async.launched_once = 0;
	cut.primed = cut.prime_gap = 0;
	InterlockedExchange(&cut.hello, 0);
	InterlockedExchange(&cut.broken, 0);
	cut.retry = 0;
	ReleaseSRWLockExclusive(&cut.lock);
	if (FAILED(hr)) {
		say("could not make a new fence for the daemon (0x%08lx)\n", (unsigned long)hr);
		return -1;
	}
	return 0;
}

static void cache_release(void);

/* A new device or a new colour: the old session goes, and the buffers come again, the shared
 * ones on the game's own device. Rare, so the game waits here. */
static int cut_rebuild(ID3D12Device *device, UINT width, UINT height, DXGI_FORMAT format, int kind,
		       UINT texel)
{
	cut_close();
	cache_release();
	async_release();
	release_sized();
	if (device != nr.device && build_device(device) != 0) return -1;
	if (build_colour(width, height, format, kind, texel) != 0) {
		say("could not make the buffers for a %ux%u colour\n", width, height);
		return -1;
	}
	uint64_t session = new_session();
	AcquireSRWLockExclusive(&cut.lock);
	HRESULT hr = nr_gpu_d3d12_open(&cut.gpu, device, width, height, 37, session, 1);
	if (SUCCEEDED(hr)) cut.session = cut.gpu.session;
	cut.last = cut.last_call = 0;   /* a new session's frames lead back to none of the old's */
	cut.primed = cut.prime_gap = 0;
	ReleaseSRWLockExclusive(&cut.lock);
	if (FAILED(hr)) {
		say("could not make the buffers and fence the daemon shares (0x%08lx)\n", (unsigned long)hr);
		return -1;
	}
	if (!cut.thread) {
		cut.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
		cut.thread = CreateThread(NULL, 0, cut_worker, NULL, 0, NULL);
		if (!cut.wake || !cut.thread) return -1;
	}
	return 0;
}

static void bind_cut(ID3D12GraphicsCommandList *list, const struct cut_constants *k,
		     ID3D12Resource *const read[5], ID3D12Resource *written)
{
	ID3D12Resource *all[7] = { read[0], read[1], read[2], read[3], read[4], read[0], read[0] };
	ID3D12Resource *out[2] = { written, written };
	bind_all(list, k, sizeof *k / 4, all, out, k->width, k->height);
}

/* ---- The edit cache (`cache=N`, mode=after): NR on one execute in up to N, its edit carried on ----
 *
 * Measured offline on two Hogwarts recordings before it was built (nr-game edit-cache's
 * DESIGN.md). A refresh is the cut as mode=after makes it, and its continuation also keeps NR's
 * edit (CAPTURE) as the newest of two changes. The executes between run mode=carry's passes on
 * the upscaler's output, in the game's own list, with no cut and no wait: the trackers follow the
 * game's vectors back to each change's frame, MATCH reads the change there and trusts it as far as
 * colour and depth say it is the same surface, REDUCE and APPLY fill the rest. The change before
 * the newest fades out over the interval, the refresh frame included. The daemon's history
 * follows the newest change's tracker across the gap. The interval shortens as the camera speeds
 * up: DEPTH sums the vectors' lengths, and the CPU reads them a few frames late. Every buffer of
 * the cache starts and ends each execute, and each half of a cut, in COMMON. */

#define MOVED_SLOTS 4

/* What one execute gives the cache, worked out by after_upscale. */
struct cache_frame {
	UINT motion_width, motion_height;    /* the vectors' region */
	DXGI_FORMAT motion_format;           /* ... and their format (motion_region) */
	D3D12_RESOURCE_STATES vectors_at, depth_at;
	ID3D12Resource *depth;               /* the game's depth to copy and read, or NULL */
	UINT depth_base[2], depth_size[2];   /* the region of it the upscaler reads */
	int chained;                         /* the execute before this one ran the cache's passes */
	uint32_t interval;                   /* the longest the newest change may be carried now */
};

static struct {
	int ready;                           /* the buffers below are made, for nr.width x nr.height */
	ID3D12Resource *change[2];           /* CAPTURE's edits, sixteen bytes a pixel */
	ID3D12Resource *tracker[2][2];       /* each change's tracker: read one, write the other */
	int current[2];                      /* which of a change's two holds the last frame's */
	uint64_t born[2];                    /* `upscales` at each change's refresh */
	int newest, older;                   /* the changes in use, or -1 */
	uint32_t interval;                   /* the interval the newest was captured for: its fade's length */
	uint64_t refresh_value;              /* the fence value the newest's frame was handed over at */
	uint64_t chain;                      /* `upscales` at the last execute that ran the cache's passes */
	int motion_next, motion_previous;    /* nr.motion's buffer for this frame's vectors; the other the last's */
	D3D12_RESOURCE_DESC depth_desc;      /* the texture `depth_copy` was made for */
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT depth_footprint;
	ID3D12Resource *depth_copy, *depth_now;
	int reversed;                        /* the upscaler's depth is reversed: 1 near, 0 far */
	ID3D12Resource *moved;               /* DEPTH's sums of the vectors' lengths, a float a workgroup */
	ID3D12Resource *moved_readback[MOVED_SLOTS];
	uint32_t moved_sequence[MOVED_SLOTS];   /* the marker each slot's copy is done at; 0 once read */
	uint32_t moved_next;
	UINT groups;                         /* DEPTH's workgroups */
	float speed;                         /* the last mean motion read, output pixels a frame; -1 none */
	uint64_t refreshes, carried;         /* for the log */
	ULONGLONG said;
} cache = { .newest = -1, .older = -1, .speed = -1 };

static uint64_t upscales;                /* the upscaler's executes, NR or not: the trackers' chain */

/* `cache_profile=1`: timestamps at the start of a carried frame and after each of its steps,
 * each behind a barrier on every UAV so a step's time is its own: the copies in, DEPTH, CLEAR and
 * CLAIM, TRACK, MATCH, REDUCE, APPLY, the copy back. Resolved into a readback slot that the
 * marker cache_done writes says is done; the means go out with the cache's line. */
#define PROF_STAMPS 9
#define PROF_SLOTS 8
static struct {
	ID3D12QueryHeap *heap;
	ID3D12Resource *readback;
	UINT64 frequency;
	uint32_t sequence[PROF_SLOTS];       /* the marker after each slot's resolve; 0 when read or unused */
	uint32_t next;
	int slot, base;                      /* the carried frame being stamped, or -1 */
	double sum[PROF_STAMPS - 1];
	uint64_t count;
} prof = { .slot = -1, .base = -1 };

static void prof_release(void)
{
	if (prof.heap) ID3D12QueryHeap_Release(prof.heap);
	prof.heap = NULL;
	drop(&prof.readback);
	memset(prof.sequence, 0, sizeof prof.sequence);
	prof.slot = prof.base = -1;
}

static void prof_read(void);

/* The first stamp of a carried frame, when profiling is asked and a slot is free. */
static void prof_begin(ID3D12GraphicsCommandList *l)
{
	prof.slot = prof.base = -1;
	if (!config.cache_profile) return;
	if (!prof.heap) {
		ID3D12CommandQueue *queue = nr_split_last_queue();
		if (!queue || FAILED(ID3D12CommandQueue_GetTimestampFrequency(queue, &prof.frequency)) || !prof.frequency)
			return;
		D3D12_QUERY_HEAP_DESC desc = { .Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP,
					       .Count = PROF_SLOTS * PROF_STAMPS };
		if (FAILED(ID3D12Device_CreateQueryHeap(nr.device, &desc, &IID_ID3D12QueryHeap, (void **)&prof.heap)))
			prof.heap = NULL;
		prof.readback = make_buffer(D3D12_HEAP_TYPE_READBACK, (UINT64)PROF_SLOTS * PROF_STAMPS * 8,
					    D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
		if (!prof.heap || !prof.readback) {
			say("the edit cache's profile could not make its queries; not profiled\n");
			prof_release();
			config.cache_profile = 0;
			return;
		}
		say("the edit cache's profile: timestamps at %llu a second\n", (unsigned long long)prof.frequency);
	}
	prof_read();
	int slot = (int)(prof.next++ % PROF_SLOTS);
	if (prof.sequence[slot]) return;     /* not read back yet: this frame goes unstamped */
	prof.slot = slot;
	prof.base = slot * PROF_STAMPS;
	D3D12_RESOURCE_BARRIER all = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = { .pResource = NULL } };
	ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &all);
	ID3D12GraphicsCommandList_EndQuery(l, prof.heap, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)prof.base);
}

static void prof_stamp(ID3D12GraphicsCommandList *l, int i)
{
	if (prof.base < 0) return;
	D3D12_RESOURCE_BARRIER all = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = { .pResource = NULL } };
	ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &all);
	ID3D12GraphicsCommandList_EndQuery(l, prof.heap, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)(prof.base + i));
}

/* The last stamp's resolve, before cache_done's marker. */
static void prof_resolve(ID3D12GraphicsCommandList *l)
{
	if (prof.base < 0) return;
	ID3D12GraphicsCommandList_ResolveQueryData(l, prof.heap, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)prof.base,
						   PROF_STAMPS, prof.readback, (UINT64)prof.base * 8);
}

/* After cache_done: the marker it wrote says when the slot can be read. */
static void prof_sent(void)
{
	if (prof.slot >= 0) prof.sequence[prof.slot] = nr.sequence;
	prof.slot = prof.base = -1;
}

/* The slots the GPU is done with, into the sums. */
static void prof_read(void)
{
	if (!prof.readback) return;
	uint32_t done = completed();
	for (int s = 0; s < PROF_SLOTS; s++) {
		if (!prof.sequence[s] || prof.sequence[s] > done) continue;
		UINT64 *t = NULL;
		D3D12_RANGE range = { (SIZE_T)s * PROF_STAMPS * 8, (SIZE_T)(s + 1) * PROF_STAMPS * 8 }, none = { 0, 0 };
		if (SUCCEEDED(ID3D12Resource_Map(prof.readback, 0, &range, (void **)&t))) {
			const UINT64 *stamps = t + (size_t)s * PROF_STAMPS;
			int sane = 1;
			for (int i = 1; i < PROF_STAMPS; i++) sane &= stamps[i] >= stamps[i - 1];
			if (sane) {
				for (int i = 1; i < PROF_STAMPS; i++)
					prof.sum[i - 1] += (double)(stamps[i] - stamps[i - 1]) * 1000.0 / (double)prof.frequency;
				prof.count++;
			}
			ID3D12Resource_Unmap(prof.readback, 0, &none);
		}
		prof.sequence[s] = 0;
	}
}

/* The cache's buffers go, once the GPU is done with the executes that used them. */
static void cache_release(void)
{
	if (nr.marker && !wait_for(nr.sequence, 1000))
		say("the GPU had not finished with the edit cache's buffers after 1 s; going on\n");
	prof_release();
	for (int c = 0; c < 2; c++) {
		drop(&cache.change[c]);
		drop(&cache.tracker[c][0]);
		drop(&cache.tracker[c][1]);
	}
	drop(&cache.depth_copy);
	drop(&cache.depth_now);
	drop(&cache.moved);
	for (int s = 0; s < MOVED_SLOTS; s++) {
		drop(&cache.moved_readback[s]);
		cache.moved_sequence[s] = 0;
	}
	memset(&cache.depth_desc, 0, sizeof cache.depth_desc);
	cache.ready = 0;
	cache.newest = cache.older = -1;
	cache.speed = -1;
}

/* The cache's buffers for the colour the cut has, the first time the cache is wanted for it. */
static int cache_build(void)
{
	UINT64 pixels = (UINT64)nr.width * nr.height;
	const D3D12_RESOURCE_FLAGS uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON;
	nr.cells_width = (nr.width + CELL - 1) / CELL;
	nr.cells_height = (nr.height + CELL - 1) / CELL;
	cache.groups = ((nr.width + 7) / 8) * ((nr.height + 7) / 8);
	int ok = 1;
	for (int c = 0; c < 2; c++) {
		ok &= (cache.change[c] = make_buffer(D3D12_HEAP_TYPE_DEFAULT, pixels * 16, uav, common)) != NULL;
		for (int t = 0; t < 2; t++)
			ok &= (cache.tracker[c][t] = make_buffer(D3D12_HEAP_TYPE_DEFAULT, pixels * 8, uav, common)) != NULL;
	}
	if (!nr.claims) nr.claims = make_buffer(D3D12_HEAP_TYPE_DEFAULT, pixels * 16, uav, common);
	if (!nr.matched) nr.matched = make_buffer(D3D12_HEAP_TYPE_DEFAULT, pixels * 28, uav, common);
	if (!nr.sums)
		nr.sums = make_buffer(D3D12_HEAP_TYPE_DEFAULT, (UINT64)nr.cells_width * nr.cells_height * 36, uav, common);
	cache.depth_now = make_buffer(D3D12_HEAP_TYPE_DEFAULT, pixels * 4, uav, common);
	cache.moved = make_buffer(D3D12_HEAP_TYPE_DEFAULT, (UINT64)cache.groups * 4, uav, common);
	ok &= nr.claims && nr.matched && nr.sums && cache.depth_now && cache.moved;
	for (int s = 0; s < MOVED_SLOTS; s++)
		ok &= (cache.moved_readback[s] = make_buffer(D3D12_HEAP_TYPE_READBACK, (UINT64)cache.groups * 4,
							     D3D12_RESOURCE_FLAG_NONE,
							     D3D12_RESOURCE_STATE_COPY_DEST)) != NULL;
	if (!ok) {
		say("could not make the edit cache's buffers for %ux%u; NR answers every frame\n", nr.width, nr.height);
		cache_release();
		return -1;
	}
	cache.ready = 1;
	cache.newest = cache.older = -1;
	say("the edit cache: buffers for %ux%u, %.0f MB\n", nr.width, nr.height,
	    (double)pixels * (2 * 16 + 4 * 8 + 16 + 28 + 4) / 1e6);
	return 0;
}

/* A buffer for the game's depth, its plane 0 whole (a depth-stencil subresource is copied only
 * whole), made again when the texture changes. 0 when the depth cannot be read here (a plane other
 * than 32-bit floats, more than one sample): the cache then checks the colour alone. */
static int ensure_depth(ID3D12Resource *depth)
{
	static DXGI_FORMAT refused = DXGI_FORMAT_UNKNOWN;
	D3D12_RESOURCE_DESC desc;
	ID3D12Resource_GetDesc(depth, &desc);
	if (cache.depth_copy && desc.Width == cache.depth_desc.Width && desc.Height == cache.depth_desc.Height
	    && desc.Format == cache.depth_desc.Format)
		return 1;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	UINT rows;
	UINT64 row_bytes, bytes;
	ID3D12Device_GetCopyableFootprints(nr.device, &desc, 0, 1, 0, &footprint, &rows, &row_bytes, &bytes);
	DXGI_FORMAT plane = footprint.Footprint.Format;
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1
	    || (plane != DXGI_FORMAT_R32_TYPELESS && plane != DXGI_FORMAT_R32_FLOAT && plane != DXGI_FORMAT_D32_FLOAT)) {
		if (refused != desc.Format) {
			refused = desc.Format;
			say("the edit cache does not read a depth of format %d (its plane %d, %u samples): it checks "
			    "the colour alone\n", desc.Format, plane, desc.SampleDesc.Count);
		}
		return 0;
	}
	if (cache.depth_copy && nr.marker && !wait_for(nr.sequence, 1000))
		say("the GPU had not finished with the old depth's copy after 1 s; going on\n");
	drop(&cache.depth_copy);
	memset(&cache.depth_desc, 0, sizeof cache.depth_desc);
	if (!(cache.depth_copy = make_buffer(D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_NONE,
					     D3D12_RESOURCE_STATE_COMMON)))
		return 0;
	cache.depth_desc = desc;
	cache.depth_footprint = footprint;
	say("the edit cache reads the depth: %llux%u format %d, its plane copied as format %d, %s\n",
	    desc.Width, desc.Height, desc.Format, plane, cache.reversed ? "reversed" : "forward");
	return 1;
}

/* The newest of DEPTH's sums the GPU has finished copying, as the mean motion of a frame. */
static void cache_read_speed(void)
{
	uint32_t done = completed();
	int best = -1;
	for (int s = 0; s < MOVED_SLOTS; s++)
		if (cache.moved_sequence[s] && cache.moved_sequence[s] <= done
		    && (best < 0 || cache.moved_sequence[s] > cache.moved_sequence[best]))
			best = s;
	if (best < 0) return;
	float *sums = NULL;
	D3D12_RANGE range = { 0, (SIZE_T)cache.groups * 4 }, none = { 0, 0 };
	if (SUCCEEDED(ID3D12Resource_Map(cache.moved_readback[best], 0, &range, (void **)&sums))) {
		double total = 0;
		for (UINT g = 0; g < cache.groups; g++) total += sums[g];
		ID3D12Resource_Unmap(cache.moved_readback[best], 0, &none);
		cache.speed = (float)(total / ((double)nr.width * nr.height));
	}
	uint32_t read = cache.moved_sequence[best];
	for (int s = 0; s < MOVED_SLOTS; s++)
		if (cache.moved_sequence[s] <= read) cache.moved_sequence[s] = 0;
}

/* How far a change's depth may lie from this frame's, in log2 of depth: 5 % a frame of its age,
 * as playback.py measured it. */
static float depth_tolerance(uint64_t age)
{
	return log2f(1 + 0.05f * (float)(age > 1 ? age : 1));
}

/* The carry passes' constants for this frame: the output has no jitter. */
static struct constants cache_constants(const xess_d3d12_execute_params_t *p, const struct cache_frame *f)
{
	float white = scene_white(p);
	struct constants k = {
		.width = nr.width, .height = nr.height, .pitch = nr.footprint.Footprint.RowPitch,
		.kind = (uint32_t)nr.kind, .white = white, .strength = config.strength,
		.change_pitch = nr.width * 16, .warp = 1,
		.motion_pitch = motion_pitch_word(),
		.motion_size = { f->motion_width, f->motion_height },
		.motion_scale = { xess.velocity[0] * nr.width / f->motion_width,
				  xess.velocity[1] * nr.height / f->motion_height },
		.motion_texels = { (float)f->motion_width / nr.width, (float)f->motion_height / nr.height },
		.vectors = 1, .cell = CELL, .cells = { nr.cells_width, nr.cells_height },
		.match_from = config.match_from, .match_to = config.match_to,
		.flags = NR_FLAG_RATIO | NR_FLAG_TRUSTED | (f->depth ? NR_FLAG_DEPTH : 0u)
			 | (cache.reversed ? NR_FLAG_REVERSED : 0u),
		.depth_pitch = cache.depth_footprint.Footprint.RowPitch,
		.depth_base = { f->depth_base[0], f->depth_base[1] },
		.depth_size = { f->depth_size[0], f->depth_size[1] },
	};
	return k;
}

/* This frame's vectors and depth, copied beside the frame's own copy: the barriers into the
 * copies' states, for the caller to flush with its own; the copies; the barriers back, which leave
 * the copies in NON_PIXEL_SHADER_RESOURCE. */
static void cache_copy_in(struct batch *b, const xess_d3d12_execute_params_t *p, const struct cache_frame *f)
{
	add(b, p->pVelocityTexture, f->vectors_at, D3D12_RESOURCE_STATE_COPY_SOURCE);
	add(b, nr.motion[cache.motion_next], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
	if (f->depth) {
		add(b, f->depth, f->depth_at, D3D12_RESOURCE_STATE_COPY_SOURCE);
		add(b, cache.depth_copy, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
	}
}

static void cache_copy(ID3D12GraphicsCommandList *l, const xess_d3d12_execute_params_t *p, const struct cache_frame *f)
{
	D3D12_BOX region = { p->inputMotionVectorBase.x, p->inputMotionVectorBase.y, 0,
			     p->inputMotionVectorBase.x + f->motion_width,
			     p->inputMotionVectorBase.y + f->motion_height, 1 };
	D3D12_TEXTURE_COPY_LOCATION vectors = { .pResource = p->pVelocityTexture,
		.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = nr.motion[cache.motion_next],
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = nr.motion_footprint };
	ID3D12GraphicsCommandList_CopyTextureRegion(l, &to, 0, 0, 0, &vectors, &region);
	if (f->depth) {
		D3D12_TEXTURE_COPY_LOCATION depth = { .pResource = f->depth,
			.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
		D3D12_TEXTURE_COPY_LOCATION into = { .pResource = cache.depth_copy,
			.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = cache.depth_footprint };
		ID3D12GraphicsCommandList_CopyTextureRegion(l, &into, 0, 0, 0, &depth, NULL);
	}
}

static void cache_copy_out(struct batch *b, const xess_d3d12_execute_params_t *p, const struct cache_frame *f)
{
	const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	add(b, p->pVelocityTexture, D3D12_RESOURCE_STATE_COPY_SOURCE, f->vectors_at);
	add(b, nr.motion[cache.motion_next], D3D12_RESOURCE_STATE_COPY_DEST, read);
	if (cache.motion_previous) add(b, nr.motion[1 - cache.motion_next], D3D12_RESOURCE_STATE_COMMON, read);
	if (f->depth) {
		add(b, f->depth, D3D12_RESOURCE_STATE_COPY_SOURCE, f->depth_at);
		add(b, cache.depth_copy, D3D12_RESOURCE_STATE_COPY_DEST, read);
	}
}

/* The changes a frame follows: 1 the newest, 2 the older. */
static int cache_tracked(int which, int out[2])
{
	int count = 0;
	if ((which & 1) && cache.newest >= 0) out[count++] = cache.newest;
	if ((which & 2) && cache.older >= 0) out[count++] = cache.older;
	return count;
}

/* DEPTH, then CLEAR, CLAIM and TRACK for the changes followed, on this frame's copies. Leaves both
 * trackers of each followed change, the depth and the claims in NON_PIXEL_SHADER_RESOURCE, and
 * `moved` in COPY_SOURCE, for cache_done to put back. */
static void cache_track(ID3D12GraphicsCommandList *l, struct constants k, int which)
{
	struct batch b = { .count = 0 };
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	ID3D12Resource *now = nr.motion[cache.motion_next];
	ID3D12Resource *before = cache.motion_previous ? nr.motion[1 - cache.motion_next] : now;
	int changes[2], count = cache_tracked(which, changes);
	add(&b, cache.depth_now, common, write);
	add(&b, cache.moved, common, write);
	add(&b, nr.claims, common, write);
	for (int i = 0; i < count; i++) {
		int c = changes[i];
		add(&b, cache.tracker[c][cache.current[c]], common, read);
		add(&b, cache.tracker[c][1 - cache.current[c]], common, write);
	}
	flush(l, &b);
	ID3D12GraphicsCommandList_SetComputeRootSignature(l, nr.signature);
	ID3D12Resource *depth_read[7] = { k.flags & NR_FLAG_DEPTH ? cache.depth_copy : now, now, now, now, now, now, now };
	ID3D12Resource *depth_write[2] = { cache.depth_now, cache.moved };
	ID3D12GraphicsCommandList_SetPipelineState(l, nr.depth_pipeline);
	bind_all(l, &k, sizeof k / 4, depth_read, depth_write, k.width, k.height);
	prof_stamp(l, 2);
	if (count) {
		/* CLEAR, then CLAIM: which surfaces came from each of the last frame's pixels */
		k.vectors = 1u | (cache.motion_previous ? 2u : 0u);
		ID3D12Resource *vectors[5] = { now, now, now, now, now };
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.clear_pipeline);
		bind(l, &k, vectors, nr.claims);
		D3D12_RESOURCE_BARRIER cleared = { .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
						   .UAV = { .pResource = nr.claims } };
		ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &cleared);
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.claim_pipeline);
		bind(l, &k, vectors, nr.claims);
		add(&b, nr.claims, write, read);
		flush(l, &b);
		prof_stamp(l, 3);
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.track_pipeline);
		for (int i = 0; i < count; i++) {
			int c = changes[i];
			ID3D12Resource *read_by[5] = { now, cache.tracker[c][cache.current[c]], nr.claims, before, now };
			bind(l, &k, read_by, cache.tracker[c][1 - cache.current[c]]);
		}
		for (int i = 0; i < count; i++) {
			int c = changes[i];
			add(&b, cache.tracker[c][1 - cache.current[c]], write, read);
			cache.current[c] ^= 1;
		}
	} else {
		add(&b, nr.claims, write, read);
		prof_stamp(l, 3);
	}
	add(&b, cache.depth_now, write, read);
	add(&b, cache.moved, write, D3D12_RESOURCE_STATE_COPY_SOURCE);
	flush(l, &b);
	prof_stamp(l, 4);
}

/* MATCH, REDUCE and APPLY: the newest change, and the older one giving way to it, `fade` of the
 * newest, laid on this frame's copy in nr.staging (in NON_PIXEL_SHADER_RESOURCE, as are the vectors,
 * the depth and each change's current tracker), into nr.output, left in COPY_SOURCE. `older` is -1
 * when nothing fades. */
static void cache_apply(ID3D12GraphicsCommandList *l, struct constants k, int newest, int older, float fade)
{
	struct batch b = { .count = 0 };
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		source = D3D12_RESOURCE_STATE_COPY_SOURCE;
	ID3D12Resource *now = nr.motion[cache.motion_next];
	int fading = older >= 0;
	add(&b, cache.change[newest], common, read);
	if (fading) add(&b, cache.change[older], common, read);
	add(&b, nr.matched, common, write);
	add(&b, nr.sums, common, write);
	add(&b, nr.output, common, write);
	flush(l, &b);
	k.vectors = 1;
	k.fading = (uint32_t)fading;
	k.fade = fading ? fade : 1;
	k.depth_tolerance = depth_tolerance(upscales - cache.born[newest]);
	k.old_depth_tolerance = fading ? depth_tolerance(upscales - cache.born[older]) : k.depth_tolerance;
	ID3D12Resource *matching[7] = {
		nr.staging, cache.change[newest], cache.tracker[newest][cache.current[newest]],
		fading ? cache.change[older] : cache.change[newest],
		fading ? cache.tracker[older][cache.current[older]] : nr.staging,
		cache.depth_now, nr.staging,
	};
	ID3D12Resource *matched[2] = { nr.matched, nr.matched };
	ID3D12GraphicsCommandList_SetComputeRootSignature(l, nr.signature);
	ID3D12GraphicsCommandList_SetPipelineState(l, nr.match_pipeline);
	bind_all(l, &k, sizeof k / 4, matching, matched, k.width, k.height);
	add(&b, nr.matched, write, read);
	flush(l, &b);
	prof_stamp(l, 5);
	ID3D12Resource *reducing[5] = { nr.matched, now, nr.matched, nr.matched, nr.matched };
	ID3D12GraphicsCommandList_SetPipelineState(l, nr.reduce_pipeline);
	bind_extent(l, &k, reducing, nr.sums, nr.cells_width, nr.cells_height);
	add(&b, nr.sums, write, read);
	flush(l, &b);
	prof_stamp(l, 6);
	ID3D12Resource *applying[5] = { nr.staging, nr.matched, nr.sums, now, nr.staging };
	ID3D12GraphicsCommandList_SetPipelineState(l, nr.pipeline);
	bind(l, &k, applying, nr.output);
	add(&b, nr.output, write, source);
	add(&b, nr.matched, read, common);
	add(&b, nr.sums, read, common);
	add(&b, cache.change[newest], read, common);
	if (fading) add(&b, cache.change[older], read, common);
	flush(l, &b);
	prof_stamp(l, 7);
}

/* What cache_track left readable back to COMMON; DEPTH's sums copied for the CPU, and the marker
 * that says when the GPU is done with them. */
static void cache_done(ID3D12GraphicsCommandList *l, int which, int depth)
{
	struct batch b = { .count = 0 };
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	int changes[2], count = cache_tracked(which, changes);
	add(&b, nr.motion[cache.motion_next], read, common);
	if (cache.motion_previous) add(&b, nr.motion[1 - cache.motion_next], read, common);
	if (depth) add(&b, cache.depth_copy, read, common);
	add(&b, cache.depth_now, read, common);
	add(&b, nr.claims, read, common);
	for (int i = 0; i < count; i++) {
		add(&b, cache.tracker[changes[i]][0], read, common);
		add(&b, cache.tracker[changes[i]][1], read, common);
	}
	flush(l, &b);
	uint32_t slot = cache.moved_next++ % MOVED_SLOTS;
	ID3D12GraphicsCommandList_CopyBufferRegion(l, cache.moved_readback[slot], 0, cache.moved, 0,
						   (UINT64)cache.groups * 4);
	add(&b, cache.moved, D3D12_RESOURCE_STATE_COPY_SOURCE, common);
	flush(l, &b);
	ID3D12GraphicsCommandList2 *list2 = NULL;
	if (SUCCEEDED(ID3D12GraphicsCommandList_QueryInterface(l, &IID_ID3D12GraphicsCommandList2, (void **)&list2))) {
		D3D12_WRITEBUFFERIMMEDIATE_PARAMETER mark = { ID3D12Resource_GetGPUVirtualAddress(nr.marker),
							       ++nr.sequence };
		D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
		ID3D12GraphicsCommandList2_WriteBufferImmediate(list2, 1, &mark, &mode);
		ID3D12GraphicsCommandList2_Release(list2);
		cache.moved_sequence[slot] = nr.sequence;
	}
}

/* The frame done: the next one's vectors go to the other buffer, and the log hears now and then. */
static void cache_next(int refresh)
{
	cache.motion_next ^= 1;
	cache.motion_previous = 1;
	cache.chain = upscales;
	if (refresh) cache.refreshes++;
	else cache.carried++;
	ULONGLONG now = GetTickCount64();
	if (!cache.said) cache.said = now;
	if (now - cache.said >= 5000) {
		say("edit cache: %llu refreshes and %llu carried frames in %.1f s; the camera at %.1f px a frame\n",
		    (unsigned long long)cache.refreshes, (unsigned long long)cache.carried, (now - cache.said) / 1000.0,
		    cache.speed);
		cache.refreshes = cache.carried = 0;
		cache.said = now;
		prof_read();
		if (prof.count) {
			const double n = (double)prof.count, *s = prof.sum;
			say("edit cache, a carried frame on the GPU (mean of %llu): copies in %.2f ms, DEPTH %.2f, CLEAR "
			    "and CLAIM %.2f, TRACK %.2f, MATCH %.2f, REDUCE %.2f, APPLY %.2f, copy back %.2f; %.2f ms\n",
			    (unsigned long long)prof.count, s[0] / n, s[1] / n, s[2] / n, s[3] / n, s[4] / n, s[5] / n,
			    s[6] / n, s[7] / n, (s[0] + s[1] + s[2] + s[3] + s[4] + s[5] + s[6] + s[7]) / n);
			memset(prof.sum, 0, sizeof prof.sum);
			prof.count = 0;
		}
	}
}

/* Cuts the game's list at this execute: before the cut, the frame NR is given; after it, NR's
 * answer to it added to that frame. With mode=before the frame is the colour XeSS is about to
 * upscale, and the return is the texture XeSS should read instead, or NULL to leave the frame
 * to XeSS whole. With mode=after it is XeSS's output, recorded already, which the continuation
 * overwrites with NR's answer before the game goes on to its post-processing and interface;
 * the return is that output, or NULL when the frame goes on without NR. The game's textures
 * end each half in the state the call found them in: `frame_at` for the frame and `vectors_at`
 * for the motion vectors, which for XeSS are NON_PIXEL_SHADER_RESOURCE for both inputs and
 * UNORDERED_ACCESS for the output, and for FSR 3.1 whatever the game said (nr_ffx.c). Our
 * buffers and the shared ones start and end each half in COMMON, which the daemon's side needs.
 * With `f`, a refresh of the edit cache (mode=after): the first half also follows the newest
 * change's tracker to this frame and hands the daemon its offsets, and the continuation keeps NR's
 * edit as the newest change and, while the one before it fades out, lays the two on the frame
 * through MATCH, REDUCE and APPLY instead of COMPOSE. */
/* ---- mode=deferred: NR's edit enlarged by an XeSS context of our own ----
 *
 * The daemon answers the colour XeSS upscales, as with mode=before: the frame at the render
 * extent, its jitter, its history following the game's vectors. The game's XeSS upscales the clean
 * colour, its work in the list first, as with mode=after. In the continuation CARRIER turns NR's
 * edit into a carrier at the render extent, a second XeSS context, ours, enlarges it with the
 * game's vectors, depth and jitter, and LAY puts it on the game's output, ahead of the game's
 * post-processing and interface. wilsjo2's "generate before upscale, apply after" (GPL; the idea
 * only). Offline on the Hogwarts recordings (proto_deferred_xess, 2026-11-22) it kept mode=before's
 * picture without the glow XeSS made of NR's edit in the game's own history, at mode=after's cost.
 * An execute it cannot take (an 8-bit output, no XeSS context of ours) takes mode=after.
 *
 * What our context was made with can change under it, as the game's can (its output, quality or
 * flags): it is not made again in place, since the GPU may still be at its last frame, but a new
 * one is made and the old one let go some executes later, as its buffers are. */
#define OWN_RETIRED 16
#define OWN_RETIRE_AFTER 8   /* executes a context or buffer of ours outlives the frame it was last used on */

static struct {
	xess_context_handle_t context;
	ID3D12Device *device;
	int broken;                  /* nothing of ours could be made: mode=after from then on */
	xess_2d_t output;            /* what our context was made for: the game's output, quality and flags */
	int quality;
	uint32_t flags;
	float velocity[2], jitter[2];/* the scales it was told */
	uint64_t last_call;          /* the cut's execute our XeSS last ran on, 0 for none: its history */
	UINT width, height;          /* the carrier's extent, the colour's */
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT carrier_footprint;
	ID3D12Resource *carrier_buffer, *carrier;
	UINT out_width, out_height;  /* the game's output: its region's extent, format and kind */
	DXGI_FORMAT out_format;
	int out_kind;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT enlarged_footprint, out_footprint;
	ID3D12Resource *enlarged, *enlarged_buffer, *out_buffer, *result_buffer;
	struct { ID3D12Resource *resource; xess_context_handle_t context; uint64_t after; } retired[OWN_RETIRED];
	char said[160];
} own_xess;

static void own_said(const char *why)
{
	if (!strcmp(why, own_xess.said)) return;
	snprintf(own_xess.said, sizeof own_xess.said, "%s", why);
	say("mode=deferred: %s\n", why);
}

static void own_let_go(int i)
{
	if (own_xess.retired[i].resource) ID3D12Resource_Release(own_xess.retired[i].resource);
	if (own_xess.retired[i].context && real_destroy_context) real_destroy_context(own_xess.retired[i].context);
	own_xess.retired[i].resource = NULL;
	own_xess.retired[i].context = NULL;
}

/* Something of ours the GPU may still be at, let go OWN_RETIRE_AFTER executes from now; with no
 * room, the oldest goes at once. */
static void own_retire(ID3D12Resource *resource, xess_context_handle_t context)
{
	if (!resource && !context) return;
	int slot = 0;
	for (int i = 0; i < OWN_RETIRED; i++) {
		if (!own_xess.retired[i].resource && !own_xess.retired[i].context) {
			slot = i;
			break;
		}
		if (own_xess.retired[i].after < own_xess.retired[slot].after) slot = i;
	}
	own_let_go(slot);
	own_xess.retired[slot].resource = resource;
	own_xess.retired[slot].context = context;
	own_xess.retired[slot].after = upscales + OWN_RETIRE_AFTER;
}

static void own_collect(void)
{
	for (int i = 0; i < OWN_RETIRED; i++)
		if ((own_xess.retired[i].resource || own_xess.retired[i].context) && upscales > own_xess.retired[i].after)
			own_let_go(i);
}

/* The bytes and rows of a buffer laid out as a texture of this format and extent copies to and from. */
static D3D12_RESOURCE_DESC own_layout(ID3D12Device *device, DXGI_FORMAT format, UINT width, UINT height,
				      D3D12_RESOURCE_FLAGS flags, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprint,
				      UINT64 *bytes)
{
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height,
		.DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = { 1, 0 },
		.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN, .Flags = flags,
	};
	UINT rows;
	UINT64 row_bytes;
	ID3D12Device_GetCopyableFootprints(device, &desc, 0, 1, 0, footprint, &rows, &row_bytes, bytes);
	return desc;
}

static ID3D12Resource *own_make(ID3D12Device *device, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state)
{
	D3D12_HEAP_PROPERTIES local = { .Type = D3D12_HEAP_TYPE_DEFAULT };
	ID3D12Resource *resource = NULL;
	if (FAILED(ID3D12Device_CreateCommittedResource(device, &local, D3D12_HEAP_FLAG_NONE, desc, state, NULL,
			&IID_ID3D12Resource, (void **)&resource)))
		return NULL;
	return resource;
}

static ID3D12Resource *own_buffer(ID3D12Device *device, UINT64 size, D3D12_RESOURCE_FLAGS flags)
{
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size + BUFFER_TAIL, .Height = 1,
		.DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_UNKNOWN,
		.SampleDesc = { 1, 0 }, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = flags,
	};
	return own_make(device, &desc, D3D12_RESOURCE_STATE_COMMON);
}

/* Whether this execute can take mode=deferred: our context made as the game's was, told its
 * scales, and our buffers sized to its colour and output. 0 says why, once, and the execute
 * takes mode=after. */
static int own_ready(ID3D12GraphicsCommandList *list, const xess_d3d12_execute_params_t *p)
{
	own_collect();
	if (own_xess.broken || !real_create_context || !real_init || !real_execute) {
		own_said("no XeSS context of our own can be made here; mode=after instead");
		return 0;
	}
	D3D12_RESOURCE_DESC out_desc, colour_desc;
	ID3D12Resource_GetDesc(p->pOutputTexture, &out_desc);
	ID3D12Resource_GetDesc(p->pColorTexture, &colour_desc);
	UINT texel;
	int kind = kind_of(out_desc.Format, &texel);
	if (kind < 0 || display_kind(kind)) {
		char why[160];
		snprintf(why, sizeof why, "%s's output format %d is not scene light LAY writes; mode=after for it",
			 upscaler, out_desc.Format);
		own_said(why);
		return 0;
	}
	UINT width = p->inputWidth ? p->inputWidth : (UINT)colour_desc.Width;
	UINT height = p->inputHeight ? p->inputHeight : colour_desc.Height;
	UINT out_width = xess.output.x ? xess.output.x : (UINT)out_desc.Width - p->outputColorBase.x;
	UINT out_height = xess.output.y ? xess.output.y : out_desc.Height - p->outputColorBase.y;
	if (!width || !height || !out_width || !out_height
	    || (UINT64)p->outputColorBase.x + out_width > out_desc.Width
	    || (UINT64)p->outputColorBase.y + out_height > out_desc.Height) {
		own_said("the output's region is not inside its texture; mode=after instead");
		return 0;
	}
	ID3D12Device *device = NULL;
	if (FAILED(ID3D12GraphicsCommandList_GetDevice(list, &IID_ID3D12Device, (void **)&device))) return 0;
	ID3D12Device_Release(device);        /* the game's, alive while its list is */
	/* the game's guides as the game describes them; not its exposure, mask, heap or colour range */
	uint32_t flags = xess.flags & (XESS_INIT_FLAG_HIGH_RES_MV | XESS_INIT_FLAG_INVERTED_DEPTH
				       | XESS_INIT_FLAG_USE_NDC_VELOCITY | XESS_INIT_FLAG_JITTERED_MV);
	xess_2d_t output = { out_width, out_height };
	if (own_xess.context && (device != own_xess.device || output.x != own_xess.output.x || output.y != own_xess.output.y
			    || xess.quality != own_xess.quality || flags != own_xess.flags)) {
		own_retire(NULL, own_xess.context);
		own_xess.context = NULL;
	}
	if (!own_xess.context) {
		xess_result_t made = real_create_context(device, &own_xess.context);
		xess_d3d12_init_params_t init = { .outputResolution = output, .qualitySetting = xess.quality,
						  .initFlags = flags };
		xess_result_t ready = made == 0 ? real_init(own_xess.context, &init) : made;
		say("mode=deferred: our XeSS context for %ux%u, quality %d, flags 0x%x -> %d\n", output.x, output.y,
		    xess.quality, flags, ready);
		if (ready != 0) {
			if (made == 0 && real_destroy_context) real_destroy_context(own_xess.context);
			own_xess.context = NULL;
			own_xess.broken = 1;
			own_said("our XeSS context could not be made; mode=after from here on");
			return 0;
		}
		own_xess.device = device;
		own_xess.output = output;
		own_xess.quality = xess.quality;
		own_xess.flags = flags;
		own_xess.velocity[0] = own_xess.velocity[1] = own_xess.jitter[0] = own_xess.jitter[1] = 1;
		own_xess.last_call = 0;
	}
	if (xess.velocity[0] != own_xess.velocity[0] || xess.velocity[1] != own_xess.velocity[1]) {
		if (real_velocity_scale) real_velocity_scale(own_xess.context, xess.velocity[0], xess.velocity[1]);
		own_xess.velocity[0] = xess.velocity[0];
		own_xess.velocity[1] = xess.velocity[1];
	}
	if (xess.jitter[0] != own_xess.jitter[0] || xess.jitter[1] != own_xess.jitter[1]) {
		if (real_jitter_scale) real_jitter_scale(own_xess.context, xess.jitter[0], xess.jitter[1]);
		own_xess.jitter[0] = xess.jitter[0];
		own_xess.jitter[1] = xess.jitter[1];
	}
	UINT64 bytes;
	D3D12_RESOURCE_DESC desc;
	if (width != own_xess.width || height != own_xess.height || !own_xess.carrier || !own_xess.carrier_buffer) {
		own_retire(own_xess.carrier, NULL);
		own_retire(own_xess.carrier_buffer, NULL);
		desc = own_layout(device, DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, D3D12_RESOURCE_FLAG_NONE,
				  &own_xess.carrier_footprint, &bytes);
		own_xess.carrier = own_make(device, &desc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		own_xess.carrier_buffer = own_buffer(device, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		own_xess.width = width;
		own_xess.height = height;
		own_xess.last_call = 0;
	}
	if (out_width != own_xess.out_width || out_height != own_xess.out_height || out_desc.Format != own_xess.out_format
	    || !own_xess.enlarged || !own_xess.enlarged_buffer || !own_xess.out_buffer || !own_xess.result_buffer) {
		own_retire(own_xess.enlarged, NULL);
		own_retire(own_xess.enlarged_buffer, NULL);
		own_retire(own_xess.out_buffer, NULL);
		own_retire(own_xess.result_buffer, NULL);
		desc = own_layout(device, DXGI_FORMAT_R16G16B16A16_FLOAT, out_width, out_height,
				  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &own_xess.enlarged_footprint, &bytes);
		own_xess.enlarged = own_make(device, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		own_xess.enlarged_buffer = own_buffer(device, bytes, D3D12_RESOURCE_FLAG_NONE);
		own_layout(device, out_desc.Format, out_width, out_height, D3D12_RESOURCE_FLAG_NONE, &own_xess.out_footprint,
			   &bytes);
		own_xess.out_buffer = own_buffer(device, bytes, D3D12_RESOURCE_FLAG_NONE);
		own_xess.result_buffer = own_buffer(device, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		own_xess.out_width = out_width;
		own_xess.out_height = out_height;
		own_xess.out_format = out_desc.Format;
		own_xess.out_kind = kind;
		own_xess.last_call = 0;
	}
	if (!own_xess.carrier || !own_xess.carrier_buffer || !own_xess.enlarged || !own_xess.enlarged_buffer || !own_xess.out_buffer
	    || !own_xess.result_buffer) {
		own_xess.broken = 1;
		own_said("our XeSS's buffers could not be made; mode=after from here on");
		return 0;
	}
	return 1;
}

/* A mode=deferred cut's continuation, once the queue has the daemon's V + 1: CARRIER at the
 * colour's extent, our XeSS, LAY on the game's output. `k` is the cut's constants for the colour
 * and this frame; `call`, the cut's count of executes. Every buffer of ours starts and ends in
 * COMMON, the carrier in NON_PIXEL_SHADER_RESOURCE, our XeSS's output in UNORDERED_ACCESS, and
 * the game's output in UNORDERED_ACCESS, where XeSS leaves it. */
static void own_lay(ID3D12GraphicsCommandList *l, const xess_d3d12_execute_params_t *p,
		    const struct cut_constants *k, uint64_t call)
{
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		source = D3D12_RESOURCE_STATE_COPY_SOURCE, dest = D3D12_RESOURCE_STATE_COPY_DEST,
		write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	struct batch b = { .count = 0 };
	/* the edit as a carrier, through a buffer into the texture our XeSS reads */
	add(&b, cut.gpu.input, common, read);
	add(&b, cut.gpu.output, common, read);
	add(&b, own_xess.carrier_buffer, common, write);
	flush(l, &b);
	struct cut_constants kc = *k;
	kc.pitch = own_xess.carrier_footprint.Footprint.RowPitch;
	ID3D12GraphicsCommandList_SetComputeRootSignature(l, nr.signature);
	ID3D12GraphicsCommandList_SetPipelineState(l, nr.carrier_pipeline);
	ID3D12Resource *carrying[5] = { cut.gpu.input, cut.gpu.input, cut.gpu.output, nr.linear_table, nr.linear_table };
	bind_cut(l, &kc, carrying, own_xess.carrier_buffer);
	add(&b, own_xess.carrier_buffer, write, source);
	add(&b, own_xess.carrier, read, dest);
	add(&b, cut.gpu.input, read, common);
	add(&b, cut.gpu.output, read, common);
	flush(l, &b);
	D3D12_TEXTURE_COPY_LOCATION carrier = { .pResource = own_xess.carrier,
		.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
	D3D12_TEXTURE_COPY_LOCATION carried = { .pResource = own_xess.carrier_buffer,
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = own_xess.carrier_footprint };
	ID3D12GraphicsCommandList_CopyTextureRegion(l, &carrier, 0, 0, 0, &carried, NULL);
	add(&b, own_xess.carrier, dest, read);
	add(&b, own_xess.carrier_buffer, source, common);
	flush(l, &b);
	/* Our XeSS on it with the game's guides and jitter, at unit game_exposure. Its history goes on from
	 * the execute it last ran on, and starts over where the game's does, or a frame went without. */
	xess_d3d12_execute_params_t mine = *p;
	mine.pColorTexture = own_xess.carrier;
	mine.inputColorBase.x = mine.inputColorBase.y = 0;
	mine.pOutputTexture = own_xess.enlarged;
	mine.outputColorBase.x = mine.outputColorBase.y = 0;
	mine.pExposureScaleTexture = NULL;
	mine.pResponsivePixelMaskTexture = NULL;
	mine.exposureScale = 1;
	mine.pDescriptorHeap = NULL;
	mine.descriptorHeapOffset = 0;
	mine.inputWidth = own_xess.width;
	mine.inputHeight = own_xess.height;
	mine.resetHistory = p->resetHistory || !own_xess.last_call || own_xess.last_call + 1 != call;
	xess_result_t result = real_execute(own_xess.context, l, &mine);
	own_xess.last_call = result == 0 ? call : 0;
	if (result != 0) {
		char why[96];
		snprintf(why, sizeof why, "our XeSS said %d; such frames keep %s's output", result, upscaler);
		own_said(why);
		return;
	}
	/* the game's output and ours as buffers, LAY, and the result back where XeSS wrote */
	ID3D12Resource *frame = p->pOutputTexture;
	add(&b, own_xess.enlarged, write, source);
	add(&b, own_xess.enlarged_buffer, common, dest);
	add(&b, frame, write, source);
	add(&b, own_xess.out_buffer, common, dest);
	flush(l, &b);
	D3D12_TEXTURE_COPY_LOCATION enlarged = { .pResource = own_xess.enlarged,
		.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
	D3D12_TEXTURE_COPY_LOCATION enlarged_copy = { .pResource = own_xess.enlarged_buffer,
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = own_xess.enlarged_footprint };
	ID3D12GraphicsCommandList_CopyTextureRegion(l, &enlarged_copy, 0, 0, 0, &enlarged, NULL);
	D3D12_BOX box = { p->outputColorBase.x, p->outputColorBase.y, 0, p->outputColorBase.x + own_xess.out_width,
			  p->outputColorBase.y + own_xess.out_height, 1 };
	D3D12_TEXTURE_COPY_LOCATION output = { .pResource = frame,
		.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
	D3D12_TEXTURE_COPY_LOCATION output_copy = { .pResource = own_xess.out_buffer,
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = own_xess.out_footprint };
	ID3D12GraphicsCommandList_CopyTextureRegion(l, &output_copy, 0, 0, 0, &output, &box);
	add(&b, own_xess.enlarged, source, write);
	add(&b, own_xess.enlarged_buffer, dest, read);
	add(&b, own_xess.out_buffer, dest, read);
	add(&b, own_xess.result_buffer, common, write);
	flush(l, &b);
	struct cut_constants kl = {
		.width = own_xess.out_width, .height = own_xess.out_height, .pitch = own_xess.out_footprint.Footprint.RowPitch,
		.kind = (uint32_t)own_xess.out_kind, .white = k->white, .strength = k->strength,
		.carried_pitch = own_xess.enlarged_footprint.Footprint.RowPitch, .neutral = config.deferred_neutral,
	};
	ID3D12GraphicsCommandList_SetComputeRootSignature(l, nr.signature);   /* our XeSS set its own */
	ID3D12GraphicsCommandList_SetPipelineState(l, nr.lay_pipeline);
	ID3D12Resource *laying[7] = { own_xess.out_buffer, own_xess.enlarged_buffer, own_xess.out_buffer, own_xess.out_buffer,
				      own_xess.out_buffer, own_xess.out_buffer, own_xess.out_buffer };
	ID3D12Resource *laid[2] = { own_xess.result_buffer, own_xess.result_buffer };
	bind_all(l, &kl, sizeof kl / 4, laying, laid, own_xess.out_width, own_xess.out_height);
	add(&b, own_xess.result_buffer, write, source);
	add(&b, own_xess.enlarged_buffer, read, common);
	add(&b, own_xess.out_buffer, read, common);
	add(&b, frame, source, dest);
	flush(l, &b);
	D3D12_TEXTURE_COPY_LOCATION back = { .pResource = own_xess.result_buffer,
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = own_xess.out_footprint };
	ID3D12GraphicsCommandList_CopyTextureRegion(l, &output, p->outputColorBase.x, p->outputColorBase.y, 0, &back, NULL);
	add(&b, own_xess.result_buffer, source, common);
	add(&b, frame, dest, write);
	flush(l, &b);
}

/* ---- `shrink`: mode=after with the daemon given a smaller frame ----
 *
 * mode=after hands the daemon XeSS's whole output, and at 1440p and 4K its passes around the
 * network (the frame's way in, the features, the composition at the output's extent) cost more than
 * they need to, the network running at a smaller field either way. With `shrink`, SHRINK makes the
 * output smaller before the cut, to the frame the daemon itself would make of it at its render scale
 * (render_frame), and the daemon answers that frame at scale 1 (the FRAME says SHRUNK); in the
 * continuation SPREAD lays its change on the whole output, read bilinearly as the daemon enlarges
 * its head. NR still draws on XeSS's clean output: none of the halos the owner saw with
 * mode=before and mode=deferred, which come from NR drawing on the raw, jittered render frame
 * (the owner's halo scene, 2026-11-22). A new render scale is a new frame, and so a new session,
 * as a new output is. */
#define CUT_PLAIN 0
#define CUT_DEFERRED 1
#define CUT_SHRINK 2

static int texture_pipelines(void)
{
	if (texture_pair.tried) return texture_pair.ready;
	texture_pair.tried = 1;
	D3D12_FEATURE_DATA_FORMAT_SUPPORT caps = { .Format = DXGI_FORMAT_R16G16B16A16_FLOAT };
	UINT needed = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
	if (FAILED(ID3D12Device_CheckFeatureSupport(nr.device, D3D12_FEATURE_FORMAT_SUPPORT, &caps, sizeof caps))
	    || (caps.Support2 & needed) != needed) return 0;
	const void *code[] = { nr_xess_shrink_texture, nr_xess_spread_texture };
	SIZE_T sizes[] = { sizeof nr_xess_shrink_texture, sizeof nr_xess_spread_texture };
	for (int i = 0; i < 2; i++) {
		if (FAILED(ID3D12Device_CreateRootSignature(nr.device, 0, code[i], sizes[i],
			    &IID_ID3D12RootSignature, (void **)&texture_pair.root[i]))) return 0;
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {
			.pRootSignature = texture_pair.root[i], .CS = { code[i], sizes[i] },
		};
		if (FAILED(ID3D12Device_CreateComputePipelineState(nr.device, &desc,
			    &IID_ID3D12PipelineState, (void **)&texture_pair.pipeline[i]))) return 0;
	}
	texture_pair.ready = 1;
	return 1;
}

/* The texture owns its one immutable descriptor. No descriptor is overwritten
 * while an older frame can still be queued, and a recycled texture address
 * cannot pick up a previous resource's view. The descriptor does not own the
 * resource. Return a borrowed reference for the duration of this execute. */
static ID3D12DescriptorHeap *texture_view(ID3D12Resource *frame, const D3D12_RESOURCE_DESC *desc)
{
	static const GUID key = { 0x3ccef3ad, 0x3a18, 0x4d3b, { 0xb2, 0x58, 0x32, 0xb3, 0x69, 0xf5, 0xea, 0x28 } };
	if (!config.shrink_texture ||
	    desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc->DepthOrArraySize != 1 ||
	    desc->SampleDesc.Count != 1 || desc->Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
	    !(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || !texture_pipelines()) return NULL;
	ID3D12DescriptorHeap *heap = NULL;
	UINT bytes = sizeof heap;
	HRESULT hr = ID3D12Resource_GetPrivateData(frame, &key, &bytes, &heap);
	if (hr == DXGI_ERROR_NOT_FOUND) {
		D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
			.NumDescriptors = 1, .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
		if (FAILED(ID3D12Device_CreateDescriptorHeap(nr.device, &hd, &IID_ID3D12DescriptorHeap,
			    (void **)&heap))) return NULL;
		D3D12_CPU_DESCRIPTOR_HANDLE handle;
		ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap, &handle);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav = { .Format = desc->Format,
			.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D };
		ID3D12Device_CreateUnorderedAccessView(nr.device, frame, NULL, &uav, handle);
		if (FAILED(ID3D12Resource_SetPrivateDataInterface(frame, &key, (IUnknown *)heap))) {
			ID3D12DescriptorHeap_Release(heap);
			return NULL;
		}
	} else if (FAILED(hr) || !heap || bytes != sizeof heap) return NULL;
	ID3D12DescriptorHeap_Release(heap);
	if (!texture_pair.announced) {
		say("shrink: accessing %s's FP16 output directly for SHRINK and SPREAD\n", upscaler);
		texture_pair.announced = 1;
	}
	return heap;
}

static void texture_dispatch(ID3D12GraphicsCommandList *l, ID3D12DescriptorHeap *heap,
			     const struct cut_constants *k, int spread)
{
	D3D12_GPU_DESCRIPTOR_HANDLE handle;
	ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heap, &handle);
	ID3D12GraphicsCommandList_SetDescriptorHeaps(l, 1, &heap);
	ID3D12GraphicsCommandList_SetComputeRootSignature(l, texture_pair.root[spread]);
	ID3D12GraphicsCommandList_SetPipelineState(l, texture_pair.pipeline[spread]);
	ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(l, 0, sizeof *k / 4, k, 0);
	ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(l, 1, handle);
	if (spread) {
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 2, ID3D12Resource_GetGPUVirtualAddress(cut.gpu.input));
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 3, ID3D12Resource_GetGPUVirtualAddress(cut.gpu.output));
	} else {
		ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(l, 2, ID3D12Resource_GetGPUVirtualAddress(cut.gpu.input));
	}
	ID3D12GraphicsCommandList_Dispatch(l, (k->width + 7) / 8, (k->height + 7) / 8, 1);
}

static struct {
	UINT width, height;          /* the output's region, its format and kind */
	ID3D12Device *device;         /* borrowed, for matching the copy buffers */
	DXGI_FORMAT format;
	int kind;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	ID3D12Resource *copy, *result;   /* the output as a buffer, and SPREAD's result to copy back */
} shrunk;

static int shrink_ready(ID3D12Device *device, DXGI_FORMAT format, int kind, UINT width, UINT height, int direct)
{
	own_collect();
	if (device == shrunk.device && (direct || (shrunk.copy && shrunk.result))
	    && width == shrunk.width && height == shrunk.height
	    && format == shrunk.format)
		return 1;
	own_retire(shrunk.copy, NULL);
	own_retire(shrunk.result, NULL);
	UINT64 bytes;
	own_layout(device, format, width, height, D3D12_RESOURCE_FLAG_NONE, &shrunk.footprint, &bytes);
	shrunk.copy = direct ? NULL : own_buffer(device, bytes, D3D12_RESOURCE_FLAG_NONE);
	shrunk.result = direct ? NULL : own_buffer(device, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	shrunk.device = device;
	shrunk.width = width;
	shrunk.height = height;
	shrunk.format = format;
	shrunk.kind = kind;
	return direct || (shrunk.copy && shrunk.result);
}

/* `shrink`'s continuation, once the queue has the daemon's V + 1: SPREAD over the output's region,
 * either in place on the FP16 UAV, or via buffers and a copy back into the output region. */
static void shrink_spread(ID3D12GraphicsCommandList *l, const xess_d3d12_execute_params_t *p,
			  const struct cut_constants *k, ID3D12Resource *frame, D3D12_RESOURCE_STATES at,
			  ID3D12DescriptorHeap *texture)
{
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		source = D3D12_RESOURCE_STATE_COPY_SOURCE, dest = D3D12_RESOURCE_STATE_COPY_DEST,
		write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	struct batch b = { .count = 0 };
	if (!texture) add(&b, shrunk.copy, common, read);
	add(&b, cut.gpu.input, common, read);
	add(&b, cut.gpu.output, common, read);
	if (!texture) add(&b, shrunk.result, common, write);
	flush(l, &b);
	struct cut_constants ks = *k;
	ks.width = shrunk.width;
	ks.height = shrunk.height;
	ks.pitch = shrunk.footprint.Footprint.RowPitch;
	ks.kind = (uint32_t)shrunk.kind;
	ks.other_size[0] = k->width;
	ks.other_size[1] = k->height;
	ks.other_scale[0] = (float)((double)k->width / shrunk.width);
	ks.other_scale[1] = (float)((double)k->height / shrunk.height);
	if (texture) {
		if (at != write) {
			add(&b, frame, at, write);
			flush(l, &b);
		}
		texture_dispatch(l, texture, &ks, 1);
		if (at != write) add(&b, frame, write, at);
		else b.barrier[b.count++] = (D3D12_RESOURCE_BARRIER){ .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
			.UAV = { .pResource = frame } };
		add(&b, cut.gpu.input, read, common);
		add(&b, cut.gpu.output, read, common);
		flush(l, &b);
		return;
	}
	ID3D12GraphicsCommandList_SetComputeRootSignature(l, nr.signature);
	ID3D12GraphicsCommandList_SetPipelineState(l, nr.spread_pipeline);
	ID3D12Resource *spreading[5] = { shrunk.copy, cut.gpu.input, cut.gpu.output, nr.linear_table, nr.linear_table };
	bind_cut(l, &ks, spreading, shrunk.result);
	add(&b, shrunk.result, write, source);
	add(&b, shrunk.copy, read, common);
	add(&b, cut.gpu.input, read, common);
	add(&b, cut.gpu.output, read, common);
	add(&b, frame, at, dest);
	flush(l, &b);
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = shrunk.result,
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = shrunk.footprint };
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = frame,
		.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
	ID3D12GraphicsCommandList_CopyTextureRegion(l, &to, p->outputColorBase.x, p->outputColorBase.y, 0, &from, NULL);
	add(&b, shrunk.result, source, common);
	add(&b, frame, dest, at);
	flush(l, &b);
}

/* `variant`: CUT_PLAIN; CUT_DEFERRED, mode=deferred's cut with `after` 0, whose continuation is
 * own_lay's (own_ready said yes); CUT_SHRINK, mode=after's with `shrink`, NR given the output
 * made smaller (taken as CUT_PLAIN for an 8-bit output). */
static ID3D12Resource *record_cut(ID3D12GraphicsCommandList *list, const xess_d3d12_execute_params_t *p,
				  int after, D3D12_RESOURCE_STATES frame_at, D3D12_RESOURCE_STATES vectors_at,
				  struct cache_frame *f, int variant)
{
	uint64_t call = ++cut.calls;   /* offsets lead back only to the execute before this one */
	ID3D12Resource *frame = after ? p->pOutputTexture : p->pColorTexture;
	xess_2d_t base = after ? p->outputColorBase : p->inputColorBase;
	char what[32];
	snprintf(what, sizeof what, after ? "%s's output" : "colour", upscaler);
	D3D12_RESOURCE_DESC desc, colour_desc;
	ID3D12Resource_GetDesc(frame, &desc);
	ID3D12Resource_GetDesc(p->pColorTexture, &colour_desc);
	/* the render extent, which the vectors are at unless they are the output's */
	UINT render_width = p->inputWidth ? p->inputWidth : (UINT)colour_desc.Width;
	UINT render_height = p->inputHeight ? p->inputHeight : colour_desc.Height;
	UINT out_width = xess.output.x ? xess.output.x : (UINT)desc.Width - base.x;
	UINT out_height = xess.output.y ? xess.output.y : desc.Height - base.y;
	UINT texel;
	int kind = kind_of(desc.Format, &texel);
	/* SHRINK and SPREAD work in scene light: an 8-bit output gets the plain cut */
	int shrink = variant == CUT_SHRINK && after && kind >= 0 && !display_kind(kind);
	/* the frame NR is given, and the region of the texture it comes from */
	UINT width = !after ? render_width : out_width;
	UINT height = !after ? render_height : out_height;
	double scale = daemon_scale.scale, minimum = daemon_scale.minimum;
	if (shrink) {
		/* the frame the daemon would make of the output; at scale 1 there is nothing to shrink */
		unsigned frame_at_scale[2];
		render_frame(out_width, out_height, scale, (unsigned)minimum, frame_at_scale);
		shrink = frame_at_scale[0] <= out_width && frame_at_scale[1] <= out_height
			 && (frame_at_scale[0] < out_width || frame_at_scale[1] < out_height);
		if (shrink) {
			width = frame_at_scale[0];
			height = frame_at_scale[1];
		}
	}
	UINT region_width = shrink ? out_width : width, region_height = shrink ? out_height : height;
	if (kind < 0 || !width || !height || (UINT64)base.x + region_width > desc.Width
	    || (UINT64)base.y + region_height > desc.Height) {
		char why[160];
		snprintf(why, sizeof why, "%s format %d, %ux%u at (%u, %u) in %llux%u is not handled", what,
			 desc.Format, width, height, base.x, base.y, desc.Width, desc.Height);
		cut_said(why);
		return NULL;
	}
	ID3D12Device *device = NULL;
	if (FAILED(ID3D12GraphicsCommandList_GetDevice(list, &IID_ID3D12Device, (void **)&device)))
		return NULL;
	if (device != nr.device || width != nr.width || height != nr.height || desc.Format != nr.format) {
		say("%s %ux%u format %d at (%u, %u) in a %llux%u texture; exposure %g, jitter (%.3f, %.3f)\n",
		    what, width, height, desc.Format, base.x, base.y, desc.Width, desc.Height,
		    p->exposureScale, p->jitterOffsetX, p->jitterOffsetY);
		if (display_kind(kind))
			say("%s is 8 bits a channel, taken as a display picture: NR is given its bytes as they are, "
			    "and its answer's bytes replace them\n", what);
		if (shrink)
			say("shrink: NR is given the %ux%u output made smaller to %ux%u, the daemon's frame at render "
			    "scale %g and minimum extent %g, and its change is laid on the whole output\n", out_width,
			    out_height, width, height, scale, minimum);
		if (cut_rebuild(device, width, height, desc.Format, kind, texel) != 0) {
			say("setup failed; from here on %s gets every frame as it is\n", upscaler);
			nr.broken = 1;
		}
	}
	ID3D12Device_Release(device);
	if (nr.broken) return NULL;
	if (cut.broken) {
		/* the session's frame went unanswered: after the pause, the next, which the HELLO
		 * below asks a daemon to take */
		if (GetTickCount64() < cut.retry) {
			cut_said("a frame went unanswered; a new session is asked for 5 s after it");
			return NULL;
		}
		if (cut_reopen() != 0) {
			say("setup failed; from here on %s gets every frame as it is\n", upscaler);
			nr.broken = 1;
			return NULL;
		}
	}
	if (cut.hello != 2) {
		if (cut.hello == 0 && GetTickCount64() >= cut.retry) {
			InterlockedExchange(&cut.hello, 1);
			SetEvent(cut.wake);
		}
		return NULL;
	}
	/* `prime`: the session's first frame is with the daemon, which reads the input until its V + 1;
	 * frames go whole until then, and the first handed over after them starts the daemon's
	 * history again. */
	if (cut.primed == 1) {
		if (ID3D12Fence_GetCompletedValue(cut.gpu.fence) < cut.prime_value + 1) {
			cut.prime_gap = 1;
			cut_said("the daemon is preparing for this session's frames (its first frame)");
			return NULL;
		}
		cut.primed = 2;
		say("the daemon has made its first frame of the session; NR is on\n");
	}
	int prime = config.prime && cut.primed == 0 && !f && variant != CUT_DEFERRED;
	char why[160];
	ID3D12DescriptorHeap *texture = shrink ? texture_view(frame, &desc) : NULL;
	if (shrink && !shrink_ready(nr.device, desc.Format, kind, out_width, out_height, texture != NULL)) {
		cut_said("the output's buffers for shrink could not be made");
		return NULL;
	}
	if (!nr_split_prepare(list, why, sizeof why)) {
		cut_said(why);
		return NULL;
	}
	nr_split_snapshot *state = nr_split_snapshot_take(list);   /* before anything of ours */
	if (!state) {
		cut_said("the command list's state is not known");
		return NULL;
	}
	/* The edit cache's buffers for this colour, the vectors' and the depth's; without them this
	 * is a plain cut, and the cache starts over at the next refresh. */
	if (f && after) {
		UINT had_width = nr.motion_width, had_height = nr.motion_height;
		if ((!cache.ready && cache_build() != 0) || ensure_motion(f->motion_width, f->motion_height, f->motion_format) != 0) {
			f = NULL;
		} else if (had_width != nr.motion_width || had_height != nr.motion_height) {
			cache.newest = cache.older = -1;   /* the vectors' buffers are new: nothing to follow */
			cache.motion_previous = 0;
		}
		if (f && f->depth && !ensure_depth(f->depth)) f->depth = NULL;
	} else {
		f = NULL;
	}
	if (!f) cache.newest = cache.older = -1;
	/* XeSS multiplies the colour by the exposure; its output is taken to be in the colour's
	 * own scale, as other upscalers' is (`scene_white`). A display picture takes none of it:
	 * the passes leave `white` alone for it. */
	float white = scene_white(p);
	/* the output is drawn without jitter */
	float jitter[2] = { after ? 0 : p->jitterOffsetX * xess.jitter[0], after ? 0 : p->jitterOffsetY * xess.jitter[1] };
	/* Where each pixel's surface was on the frame NR was given before, for the daemon's
	 * history: only when that frame came from the execute before this one, and the game's
	 * vectors, and its own history, say where. With the cache, the frame NR was given before is
	 * the newest change's, and its tracker says where, when every execute since followed it. */
	UINT motion_width = 0, motion_height = 0;
	DXGI_FORMAT motion_format = DXGI_FORMAT_UNKNOWN;
	int follow;
	if (f) {
		motion_width = f->motion_width;
		motion_height = f->motion_height;
		follow = config.motion_history && cut.last && cache.newest >= 0 && cut.last == cache.refresh_value
			 && !p->resetHistory;
	} else {
		follow = config.motion_history && cut.last && cut.last_call == call - 1 && !p->resetHistory
			 && motion_region(p, render_width, render_height, &motion_width, &motion_height, &motion_format)
			 && ensure_motion(motion_width, motion_height, motion_format) == 0;
	}
	AcquireSRWLockExclusive(&cut.lock);
	uint64_t value = nr_gpu_d3d12_next(&cut.gpu);
	ReleaseSRWLockExclusive(&cut.lock);
	struct cut_constants k = {
		.width = width, .height = height, .pitch = nr.footprint.Footprint.RowPitch,
		.kind = (uint32_t)nr.kind, .white = white, .strength = config.strength,
		.frame = { (uint32_t)value, (uint32_t)(value >> 32) },
		.offsets = (uint32_t)cut.gpu.motion,
		.output_base = { base.x, base.y },
		.jitter = { jitter[0], jitter[1] },
		.previous_jitter = { cut.last_jitter[0], cut.last_jitter[1] },
	};
	if (follow) {
		k.motion_pitch = motion_pitch_word();
		k.motion_size[0] = motion_width;
		k.motion_size[1] = motion_height;
		k.motion_scale[0] = xess.velocity[0] * width / motion_width;
		k.motion_scale[1] = xess.velocity[1] * height / motion_height;
		k.motion_texels[0] = (float)motion_width / width;
		k.motion_texels[1] = (float)motion_height / height;
	}
	ID3D12GraphicsCommandList *l = list;
	struct batch b = { .count = 0 };
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		source = D3D12_RESOURCE_STATE_COPY_SOURCE, dest = D3D12_RESOURCE_STATE_COPY_DEST,
		write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

	const D3D12_RESOURCE_STATES at = frame_at;   /* the frame's state at the call */

	/* SHRINK reads XeSS's FP16 output directly if possible. Other cases copy the
	 * colour into a buffer. Motion offsets still follow the image in the shared input. */
	ID3D12Resource *copied = shrink ? shrunk.copy : nr.staging;
	if (texture) {
		/* Order the upscaler's writes before the in-place passes. When the output is already
		 * in UNORDERED_ACCESS, a UAV barrier suffices; otherwise transition in and back so
		 * both halves leave the texture in `at`. */
		if (at == write)
			b.barrier[b.count++] = (D3D12_RESOURCE_BARRIER){ .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
				.UAV = { .pResource = frame } };
		else
			add(&b, frame, at, write);
	} else {
		add(&b, frame, at, source);
		add(&b, copied, common, dest);
	}
	if (f) {
		cache_copy_in(&b, p, f);
	} else if (follow) {
		add(&b, p->pVelocityTexture, vectors_at, source);
		add(&b, nr.motion[0], common, dest);
	}
	flush(l, &b);
	D3D12_BOX box = { base.x, base.y, 0, base.x + region_width, base.y + region_height, 1 };
	D3D12_TEXTURE_COPY_LOCATION colour = { .pResource = frame,
		.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
	D3D12_TEXTURE_COPY_LOCATION into = { .pResource = copied,
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
		.PlacedFootprint = shrink ? shrunk.footprint : nr.footprint };
	if (!texture) ID3D12GraphicsCommandList_CopyTextureRegion(l, &into, 0, 0, 0, &colour, &box);
	if (f) {
		cache_copy(l, p, f);
		cache_copy_out(&b, p, f);
	} else if (follow) {
		D3D12_BOX region = { p->inputMotionVectorBase.x, p->inputMotionVectorBase.y, 0,
				     p->inputMotionVectorBase.x + motion_width,
				     p->inputMotionVectorBase.y + motion_height, 1 };
		D3D12_TEXTURE_COPY_LOCATION vectors = { .pResource = p->pVelocityTexture,
			.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
		D3D12_TEXTURE_COPY_LOCATION to = { .pResource = nr.motion[0],
			.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = nr.motion_footprint };
		ID3D12GraphicsCommandList_CopyTextureRegion(l, &to, 0, 0, 0, &vectors, &region);
		add(&b, p->pVelocityTexture, source, vectors_at);
		add(&b, nr.motion[0], dest, read);
	}
	if (!texture) {
		add(&b, frame, source, at);
		add(&b, copied, dest, read);
	}
	add(&b, cut.gpu.input, common, write);
	flush(l, &b);
	if (!texture) ID3D12GraphicsCommandList_SetComputeRootSignature(l, nr.signature);
	if (shrink) {
		struct cut_constants ks = k;
		ks.pitch = shrunk.footprint.Footprint.RowPitch;
		ks.other_size[0] = out_width;
		ks.other_size[1] = out_height;
		ks.other_scale[0] = (float)((double)out_width / width);
		ks.other_scale[1] = (float)((double)out_height / height);
		if (texture) {
			texture_dispatch(l, texture, &ks, 0);
			if (follow) ID3D12GraphicsCommandList_SetComputeRootSignature(l, nr.signature);
		} else {
			ID3D12GraphicsCommandList_SetPipelineState(l, nr.shrink_pipeline);
			ID3D12Resource *shrinking[5] = { shrunk.copy, nr.srgb_table, shrunk.copy, shrunk.copy, shrunk.copy };
			bind_cut(l, &ks, shrinking, cut.gpu.input);
		}
	} else {
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.encode_pipeline);
		ID3D12Resource *encoding[5] = { nr.staging, nr.srgb_table, nr.staging, nr.staging, nr.staging };
		bind_cut(l, &k, encoding, cut.gpu.input);
	}
	if (f) {
		/* the newest change's tracker to this frame, and the depth; then the tracker's offsets
		 * for the daemon, which lie after the frame ENCODE writes, so no barrier between */
		cache_track(l, cache_constants(p, f), 1);
		if (follow) {
			k.options = NR_OPTION_TRACKED;
			ID3D12Resource *t = cache.tracker[cache.newest][cache.current[cache.newest]];
			ID3D12Resource *moving[5] = { t, t, t, t, t };
			ID3D12GraphicsCommandList_SetPipelineState(l, nr.motion_pipeline);
			bind_cut(l, &k, moving, cut.gpu.input);
		}
	} else if (follow) {   /* the offsets lie after the frame ENCODE writes, so no barrier between */
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.motion_pipeline);
		ID3D12Resource *moving[5] = { nr.motion[0], nr.motion[0], nr.motion[0], nr.motion[0], nr.motion[0] };
		bind_cut(l, &k, moving, cut.gpu.input);
	}
	add(&b, cut.gpu.input, write, common);
	if (texture && at != write) add(&b, frame, write, at);
	if (!texture) add(&b, copied, read, common);
	if (!f && follow) add(&b, nr.motion[0], read, common);
	flush(l, &b);
	if (f) cache_done(l, 1, f->depth != NULL);

	struct handover *h = malloc(sizeof *h);
	if (!h) {
		nr_split_restore(list, state);
		nr_split_snapshot_free(state);
		return NULL;
	}
	h->fence = cut.gpu.fence;
	ID3D12Fence_AddRef(h->fence);
	h->value = value;
	h->session = cut.session;
	h->previous = follow ? cut.last : 0;
	/* after frames that went whole while the daemon made its first, its history starts again */
	h->reset = p->resetHistory != 0 || (cut.prime_gap && !follow);
	h->shrunk = shrink;
	h->prime = prime;
	if (!nr_split_cut(list, run_between, drop_handover, h, state, why, sizeof why)) {
		ID3D12Fence_Release(h->fence);
		free(h);
		nr_split_restore(list, state);
		nr_split_snapshot_free(state);
		cut_said(why);
		return NULL;
	}
	if (!texture) nr_split_snapshot_free(state);
	cut.last = value;
	cut.last_call = call;
	cut.last_jitter[0] = jitter[0];
	cut.last_jitter[1] = jitter[1];
	cut.followed = follow;
	cut.said[0] = '\0';
	cut.prime_gap = 0;
	if (prime) {
		/* the daemon makes this frame while the game goes on; its answer is not laid on */
		cut.primed = 1;
		cut.prime_value = value;
		cut_now = 0;
		if (texture) nr_split_snapshot_free(state);   /* nothing of ours on the continuation */
		say("the session's first frame is handed to the daemon without the game waiting for it\n");
		return NULL;
	}
	cut_now = 1;
	if (variant == CUT_DEFERRED) {
		own_lay(l, p, &k, call);
		return p->pOutputTexture;
	}
	if (shrink) {
		shrink_spread(l, p, &k, frame, at, texture);
		if (texture) {
			/* Changing heaps invalidates both graphics and compute tables. */
			nr_split_restore(l, state);
			nr_split_snapshot_free(state);
		}
		return frame;
	}

	/* The continuation: once the queue has the daemon's V + 1, NR's answer into the frame. */
	add(&b, nr.staging, common, read);
	add(&b, cut.gpu.input, common, read);
	add(&b, cut.gpu.output, common, read);
	ID3D12Resource *composing[5] = { nr.staging, cut.gpu.input, cut.gpu.output, nr.linear_table, nr.srgb_table };
	if (f) {
		/* CAPTURE: this frame's edit becomes the newest change, in the other buffer, and its
		 * tracker starts afresh, this being its frame */
		int slot = cache.newest == 0 ? 1 : 0;
		int older = config.cache_fade && f->interval > 1 ? cache.newest : -1;
		ID3D12Resource *fresh = cache.tracker[slot][1 - cache.current[slot]];
		add(&b, cache.depth_now, common, read);
		add(&b, cache.change[slot], common, write);
		add(&b, fresh, common, write);
		flush(l, &b);
		ID3D12GraphicsCommandList_SetComputeRootSignature(l, nr.signature);
		k.options = f->depth ? NR_OPTION_DEPTH : 0;
		ID3D12Resource *capturing[7] = { nr.staging, cut.gpu.input, cut.gpu.output, nr.linear_table,
						 nr.staging, cache.depth_now, nr.staging };
		ID3D12Resource *captured[2] = { cache.change[slot], cache.change[slot] };
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.capture_pipeline);
		bind_all(l, &k, sizeof k / 4, capturing, captured, width, height);
		struct constants kc = cache_constants(p, f);
		kc.reset = 1;
		ID3D12Resource *starting[5] = { nr.staging, nr.staging, nr.staging, nr.staging, nr.staging };
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.track_pipeline);
		bind(l, &kc, starting, fresh);
		kc.reset = 0;
		cache.current[slot] ^= 1;
		cache.born[slot] = upscales;
		add(&b, cache.change[slot], write, common);
		if (older >= 0) {
			/* the change before it gives way over the interval, from this frame on */
			ID3D12Resource *motion_now = nr.motion[cache.motion_next];
			ID3D12Resource *older_tracker = cache.tracker[older][cache.current[older]];
			add(&b, fresh, write, read);
			add(&b, older_tracker, common, read);
			add(&b, motion_now, common, read);
			flush(l, &b);
			cache_apply(l, kc, slot, older, 1.0f / (float)f->interval);
			add(&b, fresh, read, common);
			add(&b, older_tracker, read, common);
			add(&b, motion_now, read, common);
		} else {
			add(&b, fresh, write, common);
			add(&b, nr.output, common, write);
			flush(l, &b);
			ID3D12GraphicsCommandList_SetPipelineState(l, nr.compose_pipeline);
			bind_cut(l, &k, composing, nr.output);
			add(&b, nr.output, write, source);
		}
		add(&b, cache.depth_now, read, common);
		cache.older = older;
		cache.newest = slot;
		cache.interval = f->interval;
		cache.refresh_value = value;
		cache_next(1);
	} else {
		add(&b, nr.output, common, write);
		flush(l, &b);
		ID3D12GraphicsCommandList_SetComputeRootSignature(l, nr.signature);
		ID3D12GraphicsCommandList_SetPipelineState(l, nr.compose_pipeline);
		bind_cut(l, &k, composing, nr.output);
		add(&b, nr.output, write, source);
	}
	add(&b, nr.staging, read, common);
	add(&b, cut.gpu.input, read, common);
	add(&b, cut.gpu.output, read, common);
	/* before XeSS, into the texture XeSS reads instead; after it, back into its output */
	ID3D12Resource *target = after ? frame : nr.mixed;
	if (after) add(&b, frame, at, dest);
	else if (nr.mixed_state != dest) add(&b, nr.mixed, nr.mixed_state, dest);
	flush(l, &b);
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = nr.output,
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = nr.footprint };
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = target,
		.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
	ID3D12GraphicsCommandList_CopyTextureRegion(l, &to, after ? base.x : 0, after ? base.y : 0, 0, &from, NULL);
	add(&b, nr.output, source, common);
	add(&b, target, dest, after ? at : read);
	flush(l, &b);
	if (!after) nr.mixed_state = read;
	return target;
}

/* An execute the edit cache carries NR's newest change onto, in the game's own list after the
 * upscaler's work: the output copied, the trackers followed to it, the changes laid on it, and the
 * result written back, the list's state as the upscaler left it. 0, with nothing recorded, when it
 * cannot be: the caller cuts instead. */
static int record_carry(ID3D12GraphicsCommandList *list, const xess_d3d12_execute_params_t *p,
			D3D12_RESOURCE_STATES frame_at, struct cache_frame *f)
{
	ID3D12Resource *frame = p->pOutputTexture;
	xess_2d_t base = p->outputColorBase;
	D3D12_RESOURCE_DESC desc;
	ID3D12Resource_GetDesc(frame, &desc);
	UINT width = xess.output.x ? xess.output.x : (UINT)desc.Width - base.x;
	UINT height = xess.output.y ? xess.output.y : desc.Height - base.y;
	ID3D12Device *device = NULL;
	if (FAILED(ID3D12GraphicsCommandList_GetDevice(list, &IID_ID3D12Device, (void **)&device)))
		return 0;
	ID3D12Device_Release(device);
	/* anything new about the frame or its vectors is the cut's to set up */
	if (!cache.ready || cache.newest < 0 || device != nr.device || width != nr.width || height != nr.height
	    || desc.Format != nr.format || (UINT64)base.x + width > desc.Width || (UINT64)base.y + height > desc.Height
	    || f->motion_width != nr.motion_width || f->motion_height != nr.motion_height
	    || f->motion_format != nr.motion_format)
		return 0;
	if (f->depth && !ensure_depth(f->depth)) f->depth = NULL;
	char why[160];
	if (!nr_split_prepare(list, why, sizeof why)) return 0;
	nr_split_snapshot *state = nr_split_snapshot_take(list);
	if (!state) return 0;
	++cut.calls;
	struct constants k = cache_constants(p, f);
	ID3D12GraphicsCommandList *l = list;
	struct batch b = { .count = 0 };
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		source = D3D12_RESOURCE_STATE_COPY_SOURCE, dest = D3D12_RESOURCE_STATE_COPY_DEST;
	const D3D12_RESOURCE_STATES at = frame_at;
	prof_begin(l);

	/* the output, the vectors and the depth copied */
	add(&b, frame, at, source);
	add(&b, nr.staging, common, dest);
	cache_copy_in(&b, p, f);
	flush(l, &b);
	D3D12_BOX box = { base.x, base.y, 0, base.x + width, base.y + height, 1 };
	D3D12_TEXTURE_COPY_LOCATION colour = { .pResource = frame,
		.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
	D3D12_TEXTURE_COPY_LOCATION into = { .pResource = nr.staging,
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = nr.footprint };
	ID3D12GraphicsCommandList_CopyTextureRegion(l, &into, 0, 0, 0, &colour, &box);
	cache_copy(l, p, f);
	add(&b, frame, source, at);
	add(&b, nr.staging, dest, read);
	cache_copy_out(&b, p, f);
	flush(l, &b);
	prof_stamp(l, 1);

	/* the changes followed to this frame and laid on it: the older one, while it fades, takes
	 * less of each frame, from (interval - 1) / interval of the refresh's to none */
	uint32_t since = (uint32_t)(upscales - cache.born[cache.newest]);
	int fading = cache.older >= 0 && since + 1 < cache.interval;
	if (!fading) cache.older = -1;
	int which = fading ? 3 : 1;
	cache_track(l, k, which);
	cache_apply(l, k, cache.newest, cache.older, (float)(since + 1) / (float)cache.interval);

	/* the result back into the output */
	add(&b, frame, at, dest);
	flush(l, &b);
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = nr.output,
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = nr.footprint };
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = frame,
		.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
	ID3D12GraphicsCommandList_CopyTextureRegion(l, &to, base.x, base.y, 0, &from, NULL);
	add(&b, nr.output, source, common);
	add(&b, frame, dest, at);
	add(&b, nr.staging, read, common);
	flush(l, &b);
	prof_stamp(l, 8);
	prof_resolve(l);
	cache_done(l, which, f->depth != NULL);
	prof_sent();
	nr_split_restore(list, state);
	nr_split_snapshot_free(state);
	cache_next(0);
	panel_count_carried();
	return 1;
}

/* The longest the cache may carry the newest change now: `cache=`, shortened as the camera speeds
 * up, from the newest mean motion the GPU has finished measuring. */
static uint32_t cache_interval(void)
{
	cache_read_speed();
	uint32_t interval = (uint32_t)config.cache;
	if (cache.speed > config.cache_fast) interval = 1;
	else if (cache.speed > config.cache_slow && interval > 2) interval = 2;
	return interval;
}

/* After the upscaler's work on the list (mode=after): the cut, NR's answer to this very frame; or,
 * with `cache=N`, the newest change carried onto it, with a refresh every N executes at most and
 * whenever there is nothing to carry. `vectors_at` and `depth_at` are (D3D12_RESOURCE_STATES)-1 when
 * the upscaler said a state this file does not know; `reversed`, its depth's convention. */
/* ---- The game's exposure texture, read back (`game_exposure` above) ---- */

/* The ring on the device the game's list records for; another device gets a new one. */
static int exposure_ring(ID3D12Device *device)
{
	if (game_exposure.ring && game_exposure.device == device) return 1;
	if (game_exposure.ring) {
		ID3D12Resource_Release(game_exposure.ring);   /* its last copies may be in flight: not unmapped */
		game_exposure.ring = NULL;
		game_exposure.mapped = NULL;
	}
	memset(game_exposure.copy, 0, sizeof game_exposure.copy);
	D3D12_HEAP_PROPERTIES properties = { .Type = D3D12_HEAP_TYPE_READBACK };
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = (UINT64)EXPOSURE_SLOTS * EXPOSURE_SLOT,
		.Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_UNKNOWN,
		.SampleDesc = { 1, 0 }, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
	};
	void *mapped = NULL;
	if (FAILED(ID3D12Device_CreateCommittedResource(device, &properties, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&game_exposure.ring))
	    || FAILED(ID3D12Resource_Map(game_exposure.ring, 0, NULL, &mapped))) {
		if (game_exposure.ring) ID3D12Resource_Release(game_exposure.ring);
		game_exposure.ring = NULL;
		game_exposure.broken = 1;
		say("the game's exposure texture cannot be read back here: NR takes the exposure as 1\n");
		return 0;
	}
	game_exposure.device = device;
	game_exposure.mapped = mapped;
	return 1;
}

/* A texel's first channel, the exposure, in the formats a 1x1 exposure texture comes in; 0 for a
 * format the proxy does not read. A typeless format is read as its float. */
static int exposure_bytes(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT:
	case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT:
		return 4;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT:
	case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT:
		return 2;
	default:
		return 0;
	}
}

static float exposure_texel(const uint8_t *at, DXGI_FORMAT format)
{
	if (exposure_bytes(format) == 4) {
		float value;
		memcpy(&value, at, sizeof value);
		return value;
	}
	uint16_t half;
	memcpy(&half, at, sizeof half);
	return from_half(half);
}

/* The exposure NR is shown the light at, when `newest` has just been read. A game that pre-exposes its
 * colour moves the texture and the pre-exposure together, so their product stays near 1 while a scene
 * lasts; but the pre-exposure is the texture's of two or three frames before (Unreal Engine's: Hogwarts
 * Legacy, 2026-12-28), and at a change of scene the two are of different scenes for as many frames: the
 * product went through 0.003 and 718 in one loading. XeSS needs each frame's own, and is told it. NR
 * takes one read a frame or two late, and would be shown black or white after every such change: it
 * takes the middle one of the ring's, where a slot not read yet stands for 1. */
static float exposure_now(float newest)
{
	float sorted[EXPOSURE_SLOTS];
	int pre_exposed = 0;
	for (int s = 0; s < EXPOSURE_SLOTS; s++) {
		const float value = game_exposure.read[s];
		int i = s;
		for (; i > 0 && sorted[i - 1] > value; i--) sorted[i] = sorted[i - 1];
		sorted[i] = value;
		pre_exposed |= game_exposure.multiplier[s] != 1;
	}
	return pre_exposed ? sorted[EXPOSURE_SLOTS / 2] : newest;
}

/* The newest copy the GPU has finished since the init: its number is in its slot. */
static void exposure_harvest(void)
{
	for (int s = 0; s < EXPOSURE_SLOTS; s++) {
		uint64_t n = game_exposure.copy[s];
		if (!n || n <= game_exposure.newest || n <= game_exposure.since) continue;
		uint32_t done;
		memcpy(&done, game_exposure.mapped + (size_t)s * EXPOSURE_SLOT + 256, sizeof done);
		if (done != (uint32_t)n) continue;
		game_exposure.newest = n;
		const float texel = exposure_texel(game_exposure.mapped + (size_t)s * EXPOSURE_SLOT, game_exposure.format[s]);
		float value = texel * game_exposure.multiplier[s];
		if (!(value > 0) || value > 1e30f) {
			if (game_exposure.said != -1) say("the game's exposure texture reads %g, which NR does not take\n", texel);
			game_exposure.said = -1;
			continue;
		}
		game_exposure.read[s] = value;
		value = game_exposure.value = exposure_now(value);
		game_exposure.state = 1;
		if (!(game_exposure.said > 0) || value > 2 * game_exposure.said || 2 * value < game_exposure.said) {
			if (value == texel)
				say("the game's exposure texture reads %g: NR is shown the light at that exposure\n", value);
			else
				say("the game's exposure texture reads %g and its colour is pre-exposed by %g: NR is shown the "
				    "light at exposure %g, the middle of the last frames'\n", texel,
				    1 / game_exposure.multiplier[s], value);
			game_exposure.said = value;
		}
	}
}

/* This execute's texel into the next slot, then the copy's number, which the GPU writes once the
 * copy is done (MARKER_OUT); the texture is in `at`, XeSS's NON_PIXEL_SHADER_RESOURCE. */
static void exposure_copy(ID3D12GraphicsCommandList *list, ID3D12Resource *texture, D3D12_RESOURCE_STATES at)
{
	D3D12_RESOURCE_DESC desc;
	ID3D12Resource_GetDesc(texture, &desc);
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !exposure_bytes(desc.Format)) {
		if (game_exposure.refused != (int)desc.Format + 1)
			say("the game's exposure texture is format %d (dimension %d), which NR does not read: NR takes "
			    "the exposure as 1\n", desc.Format, desc.Dimension);
		game_exposure.refused = (int)desc.Format + 1;
		game_exposure.state = 2;
		return;
	}
	ID3D12Device *device = NULL;
	ID3D12GraphicsCommandList2 *list2 = NULL;
	if (FAILED(ID3D12GraphicsCommandList_GetDevice(list, &IID_ID3D12Device, (void **)&device))) return;
	int ready = exposure_ring(device);
	ID3D12Device_Release(device);
	if (!ready) return;
	if (FAILED(ID3D12GraphicsCommandList_QueryInterface(list, &IID_ID3D12GraphicsCommandList2, (void **)&list2))) {
		game_exposure.broken = 1;
		say("the game's command list cannot mark a copy's end: NR takes the exposure as 1\n");
		return;
	}
	int s = (int)(game_exposure.copies % EXPOSURE_SLOTS);
	uint64_t n = ++game_exposure.copies;
	game_exposure.copy[s] = n;
	game_exposure.format[s] = desc.Format;
	game_exposure.multiplier[s] = xess.multiplier;
	const D3D12_RESOURCE_STATES source = D3D12_RESOURCE_STATE_COPY_SOURCE;
	D3D12_RESOURCE_BARRIER b = transition(texture, at, source);
	if (at != source) ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = game_exposure.ring, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
		.PlacedFootprint = { .Offset = (UINT64)s * EXPOSURE_SLOT,
				     .Footprint = { desc.Format, 1, 1, 1, 256 } } };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = texture, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
		.SubresourceIndex = 0 };
	D3D12_BOX box = { 0, 0, 0, 1, 1, 1 };
	ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, &box);
	b = transition(texture, source, at);
	if (at != source) ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
	D3D12_WRITEBUFFERIMMEDIATE_PARAMETER mark = {
		ID3D12Resource_GetGPUVirtualAddress(game_exposure.ring) + (UINT64)s * EXPOSURE_SLOT + 256, (UINT)n };
	D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
	ID3D12GraphicsCommandList2_WriteBufferImmediate(list2, 1, &mark, &mode);
	ID3D12GraphicsCommandList2_Release(list2);
}

/* Before a cut: the newest exposure read for this frame's white, and this execute's texel copied for
 * the frames after. 0 while none has been read since the init: the frame goes to XeSS without NR. */
static int exposure_watch(ID3D12GraphicsCommandList *list, const xess_d3d12_execute_params_t *p,
			  D3D12_RESOURCE_STATES at)
{
	if (!exposure_given(p)) return 1;
	if (game_exposure.ring) exposure_harvest();
	exposure_copy(list, p->pExposureScaleTexture, at);
	if (game_exposure.state != 0 || game_exposure.broken) return 1;
	cut_said("waiting for the game's exposure, which it hands XeSS in a texture");
	return 0;
}

/* ---- The light's scale, measured (`light` above) ---- */

static int light_ring(ID3D12Device *device)
{
	if (light.ring && light.device == device) return 1;
	if (light.ring) {
		ID3D12Resource_Release(light.ring);   /* its last copies may be in flight: not unmapped */
		light.ring = NULL;
		light.mapped = NULL;
	}
	memset(light.slot, 0, sizeof light.slot);
	D3D12_HEAP_PROPERTIES properties = { .Type = D3D12_HEAP_TYPE_READBACK };
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = (UINT64)LIGHT_SLOTS * LIGHT_SLOT,
		.Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_UNKNOWN,
		.SampleDesc = { 1, 0 }, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
	};
	void *mapped = NULL;
	if (FAILED(ID3D12Device_CreateCommittedResource(device, &properties, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&light.ring))
	    || FAILED(ID3D12Resource_Map(light.ring, 0, NULL, &mapped))) {
		if (light.ring) ID3D12Resource_Release(light.ring);
		light.ring = NULL;
		light.broken = 1;
		say("the game's light cannot be read back here: NR is shown it at exposure 1\n");
		return 0;
	}
	light.device = device;
	light.mapped = mapped;
	return 1;
}

/* The GPU has finished a slot's copy: its number is after its rows. */
static int light_done(unsigned s)
{
	uint32_t done;
	memcpy(&done, light.mapped + (size_t)s * LIGHT_SLOT + LIGHT_ROWS * LIGHT_PITCH, sizeof done);
	return done == (uint32_t)light.slot[s].copy;
}

/* A slot's rows, some 128 texels of each: the logarithmic mean of the light over `base`, and the share
 * of the lit texels past 0.05 of white. 0 where most hold no light: a black screen says nothing. */
static int light_measure(const uint8_t *rows, int kind, UINT texel, UINT texels, float base, float *mean, float *bright)
{
	uint32_t looked = 0, lit = 0, high = 0;
	double sum = 0;
	const UINT step = texels / 128 ? texels / 128 : 1;
	for (UINT r = 0; r < LIGHT_ROWS; r++)
		for (UINT x = step / 2; x < texels; x += step) {
			float rgb[3];
			load_texel(rows + (size_t)r * LIGHT_PITCH + (size_t)x * texel, kind, rgb);
			const float y = (0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2]) / base;
			looked++;
			if (!(y > 1e-7f && y < 1e30f)) continue;
			lit++;
			high += y > 0.05f;
			sum += log(y);
		}
	if (!lit || lit * 4 < looked) return 0;
	*mean = (float)exp(sum / lit);
	*bright = (float)high / lit;
	return 1;
}

static void light_say(void)
{
	const float e = light.exposure;
	say("the game leaves its exposure to %s, and its light is %.3g times %s than a picture's: NR is shown it at "
	    "exposure %.3g\n", upscaler, e > 1 ? e : 1 / e, e > 1 ? "darker" : "brighter", e);
	light.said = e;
}

/* What a measure says of the game's light. It is no picture at exposure 1 where it is LIGHT_KEY / 16 on
 * average or less with hardly a texel past 0.05, or past white eight times over on average. The first
 * measure settles it. After that a game known for pictures may be dark for a while: LIGHT_STREAK
 * measures in a row change it, either way. */
static void light_judge(float mean, float bright, int at_once)
{
	light.target = LIGHT_KEY / mean;
	if (light.state == 2) {
		light.streak = mean > LIGHT_KEY / 4 && mean < LIGHT_KEY * 4 ? light.streak + 1 : 0;
		if (light.streak < LIGHT_STREAK) {
			if (at_once) light.exposure = light.target;
			return;
		}
		light.state = 1;
		say("the game's light is a picture's now: NR is shown it at exposure 1\n");
	} else {
		const int none = (mean < LIGHT_KEY / 16 && bright < 0.005f) || mean > 8;
		light.streak = none ? light.streak + 1 : 0;
		if (light.state == 0 ? !none : light.streak < LIGHT_STREAK) {
			light.state = 1;
			return;
		}
		light.state = 2;
		light.exposure = light.target;
		light_say();
	}
	light.streak = 0;
}

/* The newest copy the GPU has finished. */
static void light_harvest(void)
{
	int from = -1;
	for (unsigned s = 0; s < LIGHT_SLOTS; s++)
		if (light.slot[s].copy > light.newest && light_done(s)) {
			light.newest = light.slot[s].copy;
			from = (int)s;
		}
	if (from < 0) return;
	const int at_once = light.cut && light.newest >= light.cut;
	float mean, bright;
	if (!light_measure(light.mapped + (size_t)from * LIGHT_SLOT, light.slot[from].kind, light.slot[from].texel,
			   light.slot[from].texels, light.slot[from].base, &mean, &bright)) {
		/* ... but NR does not wait on a black screen for ever */
		if (light.state == 0 && ++light.streak >= LIGHT_STREAK) {
			light.state = 1;
			light.streak = 0;
		}
		return;
	}
	if (at_once) light.cut = 0;
	light_judge(mean, bright, at_once);
}

/* The exposure in use goes to the newest measure's over some 20 frames, as an eye's does; to one more
 * than four times off, another scene's, at once. */
static void light_follow(void)
{
	const float ratio = light.target / light.exposure;
	light.exposure = ratio > 4 || ratio < 0.25f ? light.target : light.exposure * powf(ratio, 0.05f);
	if (light.exposure > 4 * light.said || 4 * light.exposure < light.said) light_say();
}

/* Rows of a region of `texture`, which is in `at`, into the next slot, then the copy's number. */
static void light_copy(ID3D12GraphicsCommandList *list, ID3D12Resource *texture, D3D12_RESOURCE_STATES at,
		       xess_2d_t base, UINT width, UINT height, float white)
{
	D3D12_RESOURCE_DESC desc;
	ID3D12Resource_GetDesc(texture, &desc);
	UINT texel;
	const int kind = kind_of(desc.Format, &texel);
	if (kind < 0 || display_kind(kind) || !width || !height || (UINT64)base.x + width > desc.Width
	    || (UINT64)base.y + height > desc.Height) {
		light.state = 1;   /* a display picture has no exposure to find; the others the cut declines */
		return;
	}
	ID3D12Device *device = NULL;
	if (FAILED(ID3D12GraphicsCommandList_GetDevice(list, &IID_ID3D12Device, (void **)&device))) return;
	const int ready = light_ring(device);
	ID3D12Device_Release(device);
	if (!ready) return;
	const unsigned s = (unsigned)(light.copies % LIGHT_SLOTS);
	if (light.slot[s].copy && !light_done(s)) return;   /* the GPU is a ring behind */
	ID3D12GraphicsCommandList2 *list2 = NULL;
	if (FAILED(ID3D12GraphicsCommandList_QueryInterface(list, &IID_ID3D12GraphicsCommandList2, (void **)&list2))) {
		light.broken = 1;
		say("the game's command list cannot mark a copy's end: NR is shown its light at exposure 1\n");
		return;
	}
	const uint64_t n = ++light.copies;
	light.slot[s].copy = n;
	light.slot[s].kind = kind;
	light.slot[s].texel = texel;
	light.slot[s].texels = width < LIGHT_TEXELS ? width : LIGHT_TEXELS;
	light.slot[s].base = white;
	const D3D12_RESOURCE_STATES source = D3D12_RESOURCE_STATE_COPY_SOURCE;
	struct batch b = { .count = 0 };
	add(&b, texture, at, source);
	flush(list, &b);
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = texture, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
		.SubresourceIndex = 0 };
	for (UINT r = 0; r < LIGHT_ROWS; r++) {
		const UINT texels = light.slot[s].texels;
		const UINT x = base.x + r % 3 * ((width - texels) / 2);
		const UINT y = base.y + (UINT)((UINT64)(2 * r + 1) * height / (2 * LIGHT_ROWS));
		D3D12_TEXTURE_COPY_LOCATION to = { .pResource = light.ring, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
			.PlacedFootprint = { .Offset = (UINT64)s * LIGHT_SLOT + (UINT64)r * LIGHT_PITCH,
					     .Footprint = { desc.Format, texels, 1, 1, LIGHT_PITCH } } };
		D3D12_BOX box = { x, y, 0, x + texels, y + 1, 1 };
		ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, &box);
	}
	add(&b, texture, source, at);
	flush(list, &b);
	D3D12_WRITEBUFFERIMMEDIATE_PARAMETER mark = {
		ID3D12Resource_GetGPUVirtualAddress(light.ring) + (UINT64)s * LIGHT_SLOT + LIGHT_ROWS * LIGHT_PITCH, (UINT)n };
	D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
	ID3D12GraphicsCommandList2_WriteBufferImmediate(list2, 1, &mark, &mode);
	ID3D12GraphicsCommandList2_Release(list2);
}

/* Before a cut, for light that comes with no exposure: what the finished measures say of it, and now
 * and then rows of the picture NR is to change (`output`: the upscaler's, or the colour it upscales)
 * for the next. 0 while nothing has been read: the frame goes to XeSS without NR. */
static int light_watch(ID3D12GraphicsCommandList *list, const xess_d3d12_execute_params_t *p, int output)
{
	if (!light_unknown(p)) return 1;
	if (light.ring) light_harvest();
	if (light.state == 2) light_follow();
	if (p->resetHistory && !light.cut) {   /* another shot, maybe at another exposure */
		light.cut = light.copies + 1;
		light.wait = 0;
	}
	if (light.wait) {
		light.wait--;
	} else {
		ID3D12Resource *texture = output ? p->pOutputTexture : p->pColorTexture;
		D3D12_RESOURCE_DESC desc;
		ID3D12Resource_GetDesc(texture, &desc);
		const xess_2d_t base = output ? p->outputColorBase : p->inputColorBase;
		const UINT width = output ? xess.output.x : p->inputWidth, height = output ? xess.output.y : p->inputHeight;
		light_copy(list, texture, output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
						 : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
			   base, width ? width : (UINT)desc.Width - base.x, height ? height : desc.Height - base.y,
			   p->exposureScale > 0 ? config.white / p->exposureScale : config.white);
		light.wait = LIGHT_EVERY - 1;
	}
	if (light.state != 0 || light.broken) return 1;
	cut_said("measuring the game's light, whose exposure it leaves to XeSS");
	return 0;
}

/* Decoupled non-blocking async execution (mode=after, async=1|N):
 * - Carried frame (!do_launch): optional HARVEST_ASYNC -> TRACK_ASYNC -> SPREAD_ASYNC[_TEXTURE].
 *   No command-list split, zero queue wait.
 * - Launch frame (do_launch): optional HARVEST_ASYNC -> TRACK_ASYNC -> SHRINK[_TEXTURE] -> MOTION
 *   (from tracker_inflight) -> zero tracker_inflight -> nr_split_cut with Signal(V) and NO Wait(V+1)
 *   -> continuation applies SPREAD_ASYNC[_TEXTURE] onto frame immediately. */
static void async_dispatch_harvest(ID3D12GraphicsCommandList *l, const struct cut_constants *k,
				   int discard, int has_motion)
{
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	struct batch b = { .count = 0 };
	add(&b, cut.gpu.input, common, read);
	add(&b, cut.gpu.output, common, read);
	if (has_motion) add(&b, async.tracker_inflight[async.cur_inflight], common, read);
	add(&b, async.ready_given, common, write);
	add(&b, async.ready_answer, common, write);
	add(&b, async.ready_meta, common, write);
	add(&b, async.tracker_ready[async.cur_ready], common, write);
	flush(l, &b);
	struct cut_constants kh = *k;
	kh.options = (discard ? NR_OPTION_ASYNC_DISCARD : 0u) | (has_motion ? NR_OPTION_TRACKED : 0u);
	ID3D12GraphicsCommandList_SetComputeRootSignature(l, async_pair.root[0]);
	ID3D12GraphicsCommandList_SetPipelineState(l, async_pair.pipeline[0]);
	ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(l, 0, sizeof kh / 4, &kh, 0);
	ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 1, ID3D12Resource_GetGPUVirtualAddress(cut.gpu.input));
	ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 2, ID3D12Resource_GetGPUVirtualAddress(cut.gpu.output));
	ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 3,
		ID3D12Resource_GetGPUVirtualAddress(async.tracker_inflight[async.cur_inflight]));
	ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(l, 4, ID3D12Resource_GetGPUVirtualAddress(async.ready_given));
	ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(l, 5, ID3D12Resource_GetGPUVirtualAddress(async.ready_answer));
	ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(l, 6, ID3D12Resource_GetGPUVirtualAddress(async.ready_meta));
	ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(l, 7,
		ID3D12Resource_GetGPUVirtualAddress(async.tracker_ready[async.cur_ready]));
	ID3D12GraphicsCommandList_Dispatch(l, (kh.width + 7) / 8, (kh.height + 7) / 8, 1);
	add(&b, cut.gpu.input, read, common);
	add(&b, cut.gpu.output, read, common);
	if (has_motion) add(&b, async.tracker_inflight[async.cur_inflight], read, common);
	add(&b, async.ready_given, write, common);
	add(&b, async.ready_answer, write, common);
	add(&b, async.ready_meta, write, common);
	add(&b, async.tracker_ready[async.cur_ready], write, common);
	flush(l, &b);
}

static void async_dispatch_track(ID3D12GraphicsCommandList *l, const struct cut_constants *k,
				 UINT opts, int motion_in_read)
{
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	int step_r = (opts & NR_OPTION_ASYNC_STEP_READY) != 0;
	int zero_r = (opts & NR_OPTION_ASYNC_ZERO_READY) != 0;
	int step_i = (opts & NR_OPTION_ASYNC_STEP_INFLIGHT) != 0;
	int zero_i = (opts & NR_OPTION_ASYNC_ZERO_INFLIGHT) != 0;
	int reset_m = (opts & NR_OPTION_ASYNC_RESET_READY) != 0;
	int write_r = step_r || zero_r;
	int write_i = step_i || zero_i;
	if (!write_r && !write_i && !reset_m) return;
	struct batch b = { .count = 0 };
	if (step_r) add(&b, async.tracker_ready[async.cur_ready], common, read);
	if (step_i) add(&b, async.tracker_inflight[async.cur_inflight], common, read);
	if (write_r) add(&b, async.tracker_ready[1 - async.cur_ready], common, write);
	if (write_i) add(&b, async.tracker_inflight[1 - async.cur_inflight], common, write);
	if (reset_m) add(&b, async.ready_meta, common, write);
	flush(l, &b);
	struct cut_constants kt = *k;
	kt.options = opts;
	ID3D12Resource *mot = motion_in_read ? nr.motion[0] : async.ready_meta;
	ID3D12GraphicsCommandList_SetComputeRootSignature(l, async_pair.root[1]);
	ID3D12GraphicsCommandList_SetPipelineState(l, async_pair.pipeline[1]);
	ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(l, 0, sizeof kt / 4, &kt, 0);
	ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 1, ID3D12Resource_GetGPUVirtualAddress(mot));
	ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 2,
		ID3D12Resource_GetGPUVirtualAddress(async.tracker_ready[async.cur_ready]));
	ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 3,
		ID3D12Resource_GetGPUVirtualAddress(async.tracker_inflight[async.cur_inflight]));
	ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(l, 4,
		ID3D12Resource_GetGPUVirtualAddress(async.tracker_ready[1 - async.cur_ready]));
	ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(l, 5,
		ID3D12Resource_GetGPUVirtualAddress(async.tracker_inflight[1 - async.cur_inflight]));
	ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(l, 6, ID3D12Resource_GetGPUVirtualAddress(async.ready_meta));
	ID3D12GraphicsCommandList_Dispatch(l, (kt.width + 7) / 8, (kt.height + 7) / 8, 1);
	if (step_r) add(&b, async.tracker_ready[async.cur_ready], read, common);
	if (step_i) add(&b, async.tracker_inflight[async.cur_inflight], read, common);
	if (write_r) add(&b, async.tracker_ready[1 - async.cur_ready], write, common);
	if (write_i) add(&b, async.tracker_inflight[1 - async.cur_inflight], write, common);
	if (reset_m) add(&b, async.ready_meta, write, common);
	flush(l, &b);
	if (write_r) async.cur_ready ^= 1;
	if (write_i) async.cur_inflight ^= 1;
}

static void async_dispatch_spread(ID3D12GraphicsCommandList *l, const xess_d3d12_execute_params_t *p,
				  const struct cut_constants *k, ID3D12Resource *frame,
				  D3D12_RESOURCE_STATES at, ID3D12DescriptorHeap *texture, int tracked)
{
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		source = D3D12_RESOURCE_STATE_COPY_SOURCE, dest = D3D12_RESOURCE_STATE_COPY_DEST,
		write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	struct batch b = { .count = 0 };
	struct cut_constants ks = *k;
	ks.width = shrunk.width;
	ks.height = shrunk.height;
	ks.pitch = shrunk.footprint.Footprint.RowPitch;
	ks.kind = (uint32_t)shrunk.kind;
	ks.other_size[0] = k->width;
	ks.other_size[1] = k->height;
	ks.other_scale[0] = (float)((double)k->width / shrunk.width);
	ks.other_scale[1] = (float)((double)k->height / shrunk.height);
	ks.options = tracked ? NR_OPTION_TRACKED : 0u;
	ks.async_match_from = config.async_match_from;
	ks.async_match_to = config.async_match_to;
	add(&b, async.ready_given, common, read);
	add(&b, async.ready_answer, common, read);
	add(&b, async.ready_meta, common, read);
	if (tracked) add(&b, async.tracker_ready[async.cur_ready], common, read);
	if (texture) {
		if (at != write) add(&b, frame, at, write);
		else b.barrier[b.count++] = (D3D12_RESOURCE_BARRIER){ .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
			.UAV = { .pResource = frame } };
		flush(l, &b);
		D3D12_GPU_DESCRIPTOR_HANDLE handle;
		ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(texture, &handle);
		ID3D12GraphicsCommandList_SetDescriptorHeaps(l, 1, &texture);
		ID3D12GraphicsCommandList_SetComputeRootSignature(l, async_pair.root[3]);
		ID3D12GraphicsCommandList_SetPipelineState(l, async_pair.pipeline[3]);
		ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(l, 0, sizeof ks / 4, &ks, 0);
		ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(l, 1, handle);
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 2, ID3D12Resource_GetGPUVirtualAddress(async.ready_given));
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 3, ID3D12Resource_GetGPUVirtualAddress(async.ready_answer));
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 4, ID3D12Resource_GetGPUVirtualAddress(async.ready_meta));
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 5,
			ID3D12Resource_GetGPUVirtualAddress(async.tracker_ready[async.cur_ready]));
		ID3D12GraphicsCommandList_Dispatch(l, (ks.width + 7) / 8, (ks.height + 7) / 8, 1);
		if (at != write) add(&b, frame, write, at);
		else b.barrier[b.count++] = (D3D12_RESOURCE_BARRIER){ .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
			.UAV = { .pResource = frame } };
	} else {
		add(&b, frame, at, source);
		add(&b, shrunk.copy, common, dest);
		flush(l, &b);
		D3D12_BOX box = { p->outputColorBase.x, p->outputColorBase.y, 0,
				  p->outputColorBase.x + ks.width, p->outputColorBase.y + ks.height, 1 };
		D3D12_TEXTURE_COPY_LOCATION from_tex = { .pResource = frame,
			.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
		D3D12_TEXTURE_COPY_LOCATION to_buf = { .pResource = shrunk.copy,
			.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = shrunk.footprint };
		ID3D12GraphicsCommandList_CopyTextureRegion(l, &to_buf, 0, 0, 0, &from_tex, &box);
		add(&b, shrunk.copy, dest, read);
		add(&b, shrunk.result, common, write);
		add(&b, frame, source, dest);
		flush(l, &b);
		ID3D12GraphicsCommandList_SetComputeRootSignature(l, async_pair.root[2]);
		ID3D12GraphicsCommandList_SetPipelineState(l, async_pair.pipeline[2]);
		ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(l, 0, sizeof ks / 4, &ks, 0);
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 1, ID3D12Resource_GetGPUVirtualAddress(shrunk.copy));
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 2, ID3D12Resource_GetGPUVirtualAddress(async.ready_given));
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 3, ID3D12Resource_GetGPUVirtualAddress(async.ready_answer));
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 4, ID3D12Resource_GetGPUVirtualAddress(async.ready_meta));
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(l, 5,
			ID3D12Resource_GetGPUVirtualAddress(async.tracker_ready[async.cur_ready]));
		ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(l, 6, ID3D12Resource_GetGPUVirtualAddress(shrunk.result));
		ID3D12GraphicsCommandList_Dispatch(l, (ks.width + 7) / 8, (ks.height + 7) / 8, 1);
		add(&b, shrunk.result, write, source);
		add(&b, shrunk.copy, read, common);
		flush(l, &b);
		D3D12_TEXTURE_COPY_LOCATION from_res = { .pResource = shrunk.result,
			.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = shrunk.footprint };
		ID3D12GraphicsCommandList_CopyTextureRegion(l, &from_tex, p->outputColorBase.x, p->outputColorBase.y, 0,
							    &from_res, NULL);
		add(&b, shrunk.result, source, common);
		add(&b, frame, dest, at);
	}
	add(&b, async.ready_given, read, common);
	add(&b, async.ready_answer, read, common);
	add(&b, async.ready_meta, read, common);
	if (tracked) add(&b, async.tracker_ready[async.cur_ready], read, common);
	flush(l, &b);
}

static int record_async(ID3D12GraphicsCommandList *list, const xess_d3d12_execute_params_t *p,
			D3D12_RESOURCE_STATES frame_at, D3D12_RESOURCE_STATES vectors_at)
{
	ID3D12Resource *frame = p->pOutputTexture;
	xess_2d_t base = p->outputColorBase;
	D3D12_RESOURCE_DESC desc, colour_desc;
	ID3D12Resource_GetDesc(frame, &desc);
	ID3D12Resource_GetDesc(p->pColorTexture, &colour_desc);
	UINT render_width = p->inputWidth ? p->inputWidth : (UINT)colour_desc.Width;
	UINT render_height = p->inputHeight ? p->inputHeight : colour_desc.Height;
	UINT out_width = xess.output.x ? xess.output.x : (UINT)desc.Width - base.x;
	UINT out_height = xess.output.y ? xess.output.y : desc.Height - base.y;
	UINT texel;
	int kind = kind_of(desc.Format, &texel);
	if (kind < 0 || display_kind(kind) || !out_width || !out_height
	    || (UINT64)base.x + out_width > desc.Width || (UINT64)base.y + out_height > desc.Height)
		return 0;

	UINT width = out_width, height = out_height;
	int is_shrunk = 0;
	if (config.shrink) {
		unsigned frame_at_scale[2];
		render_frame(out_width, out_height, daemon_scale.scale, (unsigned)daemon_scale.minimum, frame_at_scale);
		if (frame_at_scale[0] <= out_width && frame_at_scale[1] <= out_height
		    && (frame_at_scale[0] < out_width || frame_at_scale[1] < out_height)) {
			width = frame_at_scale[0];
			height = frame_at_scale[1];
			is_shrunk = 1;
		}
	}
	ID3D12Device *device = NULL;
	if (FAILED(ID3D12GraphicsCommandList_GetDevice(list, &IID_ID3D12Device, (void **)&device)))
		return 0;
	if (device != nr.device || width != nr.width || height != nr.height || desc.Format != nr.format) {
		say("async: %s's output %ux%u format %d -> NR %ux%u (shrink %d, cadence %d)\n",
		    upscaler, out_width, out_height, desc.Format, width, height, is_shrunk, config.async_cadence);
		if (cut_rebuild(device, width, height, desc.Format, kind, texel) != 0) {
			nr.broken = 1;
			ID3D12Device_Release(device);
			return 1;
		}
	}
	ID3D12Device_Release(device);
	if (nr.broken) return 1;
	if (cut.broken) {
		if (GetTickCount64() < cut.retry) {
			cut_said("a frame went unanswered; a new session is asked for 5 s after it");
			return 1;
		}
		if (cut_reopen() != 0) {
			nr.broken = 1;
			return 1;
		}
	}
	if (cut.hello != 2) {
		if (cut.hello == 0 && GetTickCount64() >= cut.retry) {
			InterlockedExchange(&cut.hello, 1);
			SetEvent(cut.wake);
		}
		return 1;
	}
	ID3D12DescriptorHeap *texture = texture_view(frame, &desc);
	if (!shrink_ready(nr.device, desc.Format, kind, out_width, out_height, texture != NULL)
	    || !async_ensure_buffers(nr.device, width, height)) {
		cut_said("async buffers or pipelines could not be made");
		return 0;
	}
	uint64_t call = ++cut.calls;
	if (p->resetHistory) {
		async.ready_valid = 0;
		async.has_motion = 0;
		if (async.inflight_value != 0) async.inflight_cut = 1;
	}
	int do_harvest = 0, harvest_discard = 0, harvest_tracked = 0;
	uint64_t harvest_value = 0, inflight_v = 0;
	int inflight_now = 0;
	AcquireSRWLockExclusive(&cut.lock);
	if (async.inflight_value != 0) {
		uint64_t done_v = ID3D12Fence_GetCompletedValue(cut.gpu.fence);
		if (done_v >= async.inflight_value + 1) {
			harvest_value = async.inflight_value;
			do_harvest = (async.harvested_value != harvest_value);
			harvest_discard = async.inflight_cut;
			harvest_tracked = async.inflight_has_motion;
			async.inflight_value = 0;
			async.inflight_session = 0;
			async.inflight_cut = 0;
			async.wait_queued = 0;
		} else {
			inflight_now = 1;
			inflight_v = async.inflight_value;
		}
	}
	ReleaseSRWLockExclusive(&cut.lock);

	int do_launch = !inflight_now
		&& (!async.launched_once || async.frames_since_launch >= (uint64_t)config.async_cadence);
	int do_bounded_wait = inflight_now && !async.wait_queued && config.async_max_lag > 0
		&& async.frames_since_launch >= (uint64_t)config.async_max_lag;
	UINT motion_width = 0, motion_height = 0;
	DXGI_FORMAT motion_format = DXGI_FORMAT_UNKNOWN;
	int has_motion = vectors_at != (D3D12_RESOURCE_STATES)-1
		&& motion_region(p, render_width, render_height, &motion_width, &motion_height, &motion_format)
		&& ensure_motion(motion_width, motion_height, motion_format) == 0;
	if (!has_motion) {
		async.has_motion = 0;
		if (inflight_now) async.inflight_has_motion = 0;
	}
	int will_apply = (async.ready_valid || (do_harvest && !harvest_discard)) && config.strength > 0;
	int track_inflight_needed = has_motion && async.inflight_has_motion && cut.last && !p->resetHistory;
	if (!do_launch && !do_harvest && !do_bounded_wait && !will_apply && !p->resetHistory && !track_inflight_needed) {
		async.frames_since_launch++;
		async.carried++;
		return 1;
	}
	char why[160];
	if (!nr_split_prepare(list, why, sizeof why)) {
		cut_said(why);
		return 1;
	}
	nr_split_snapshot *state = nr_split_snapshot_take(list);
	if (!state) {
		cut_said("the command list's state is not known");
		return 1;
	}

	float white = scene_white(p);
	struct cut_constants k = {
		.width = width, .height = height, .pitch = shrunk.footprint.Footprint.RowPitch,
		.kind = (uint32_t)nr.kind, .white = white, .strength = config.strength,
		.output_base = { base.x, base.y },
		.other_size = { out_width, out_height },
		.other_scale = { (float)((double)out_width / width), (float)((double)out_height / height) },
		.async_match_from = config.async_match_from,
		.async_match_to = config.async_match_to,
	};
	if (has_motion) {
		k.motion_pitch = motion_pitch_word();
		k.motion_size[0] = motion_width;
		k.motion_size[1] = motion_height;
		k.motion_scale[0] = xess.velocity[0] * width / motion_width;
		k.motion_scale[1] = xess.velocity[1] * height / motion_height;
		k.motion_texels[0] = (float)motion_width / width;
		k.motion_texels[1] = (float)motion_height / height;
	}
	const D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON,
		read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		source = D3D12_RESOURCE_STATE_COPY_SOURCE, dest = D3D12_RESOURCE_STATE_COPY_DEST,
		write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	struct batch b = { .count = 0 };

	/* Copy motion vectors once if we have any tracking or motion-history work. */
	UINT track_opts = 0;
	if (p->resetHistory) track_opts |= NR_OPTION_ASYNC_RESET_READY;
	if (has_motion) {
		if (async.ready_valid && async.has_motion)
			track_opts |= NR_OPTION_ASYNC_STEP_READY;
		if ((do_harvest && !harvest_discard && harvest_tracked) || track_inflight_needed)
			track_opts |= NR_OPTION_ASYNC_STEP_INFLIGHT;
	}
	if (has_motion && (track_opts & (NR_OPTION_ASYNC_STEP_READY | NR_OPTION_ASYNC_STEP_INFLIGHT))) {
		add(&b, p->pVelocityTexture, vectors_at, source);
		add(&b, nr.motion[0], common, dest);
		flush(list, &b);
		D3D12_BOX region = { p->inputMotionVectorBase.x, p->inputMotionVectorBase.y, 0,
				     p->inputMotionVectorBase.x + motion_width,
				     p->inputMotionVectorBase.y + motion_height, 1 };
		D3D12_TEXTURE_COPY_LOCATION vectors = { .pResource = p->pVelocityTexture,
			.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
		D3D12_TEXTURE_COPY_LOCATION to = { .pResource = nr.motion[0],
			.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = nr.motion_footprint };
		ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &vectors, &region);
		add(&b, p->pVelocityTexture, source, vectors_at);
		add(&b, nr.motion[0], dest, read);
		flush(list, &b);
		async_dispatch_track(list, &k, track_opts, 1);
		add(&b, nr.motion[0], read, common);
		flush(list, &b);
	} else if (track_opts & NR_OPTION_ASYNC_RESET_READY) {
		async_dispatch_track(list, &k, NR_OPTION_ASYNC_RESET_READY, 0);
	}

	if (do_harvest) {
		struct cut_constants kh = k;
		kh.frame[0] = (uint32_t)harvest_value;
		kh.frame[1] = (uint32_t)(harvest_value >> 32);
		async_dispatch_harvest(list, &kh, harvest_discard, harvest_tracked && has_motion);
		if (!harvest_discard) {
			async.ready_valid = 1;
			async.has_motion = harvest_tracked && has_motion;
			async.harvested++;
			cut.primed = 2;
		}
	}

	if (do_launch) {
		AcquireSRWLockExclusive(&cut.lock);
		uint64_t value = nr_gpu_d3d12_next(&cut.gpu);
		ReleaseSRWLockExclusive(&cut.lock);
		k.frame[0] = (uint32_t)value;
		k.frame[1] = (uint32_t)(value >> 32);
		k.offsets = (uint32_t)cut.gpu.motion;
		int follow = config.motion_history && has_motion && cut.last && async.inflight_has_motion
			     && !p->resetHistory;

		if (texture) {
			if (frame_at == write)
				b.barrier[b.count++] = (D3D12_RESOURCE_BARRIER){ .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
					.UAV = { .pResource = frame } };
			else
				add(&b, frame, frame_at, write);
		} else {
			add(&b, frame, frame_at, source);
			add(&b, shrunk.copy, common, dest);
		}
		add(&b, cut.gpu.input, common, write);
		flush(list, &b);
		if (!texture) {
			D3D12_BOX box = { base.x, base.y, 0, base.x + out_width, base.y + out_height, 1 };
			D3D12_TEXTURE_COPY_LOCATION colour = { .pResource = frame,
				.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0 };
			D3D12_TEXTURE_COPY_LOCATION into = { .pResource = shrunk.copy,
				.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = shrunk.footprint };
			ID3D12GraphicsCommandList_CopyTextureRegion(list, &into, 0, 0, 0, &colour, &box);
			add(&b, frame, source, frame_at);
			add(&b, shrunk.copy, dest, read);
			flush(list, &b);
			ID3D12GraphicsCommandList_SetComputeRootSignature(list, nr.signature);
			ID3D12GraphicsCommandList_SetPipelineState(list, nr.shrink_pipeline);
			ID3D12Resource *shrinking[5] = { shrunk.copy, nr.srgb_table, shrunk.copy, shrunk.copy, shrunk.copy };
			bind_cut(list, &k, shrinking, cut.gpu.input);
		} else {
			texture_dispatch(list, texture, &k, 0);
		}
		if (follow) {
			struct cut_constants km = k;
			km.options = NR_OPTION_TRACKED;
			add(&b, async.tracker_inflight[async.cur_inflight], common, read);
			flush(list, &b);
			ID3D12GraphicsCommandList_SetComputeRootSignature(list, nr.signature);
			ID3D12GraphicsCommandList_SetPipelineState(list, nr.motion_pipeline);
			ID3D12Resource *t = async.tracker_inflight[async.cur_inflight];
			ID3D12Resource *moving[5] = { t, t, t, t, t };
			bind_cut(list, &km, moving, cut.gpu.input);
			add(&b, t, read, common);
		}
		add(&b, cut.gpu.input, write, common);
		if (texture && frame_at != write) add(&b, frame, write, frame_at);
		if (!texture) add(&b, shrunk.copy, read, common);
		flush(list, &b);
		if (has_motion) async_dispatch_track(list, &k, NR_OPTION_ASYNC_ZERO_INFLIGHT, 0);

		struct handover *h = malloc(sizeof *h);
		if (!h) {
			nr_split_restore(list, state);
			nr_split_snapshot_free(state);
			return 1;
		}
		h->fence = cut.gpu.fence;
		ID3D12Fence_AddRef(h->fence);
		h->value = value;
		h->session = cut.session;
		h->previous = follow ? cut.last : 0;
		h->reset = p->resetHistory != 0;
		h->shrunk = is_shrunk;
		h->prime = 1;
		h->async_launch = 1;
		AcquireSRWLockExclusive(&cut.lock);
		async.inflight_value = value;
		async.inflight_session = cut.session;
		ReleaseSRWLockExclusive(&cut.lock);
		if (!nr_split_cut(list, run_between, drop_handover, h, state, why, sizeof why)) {
			AcquireSRWLockExclusive(&cut.lock);
			async.inflight_value = 0;
			async.inflight_session = 0;
			ReleaseSRWLockExclusive(&cut.lock);
			ID3D12Fence_Release(h->fence);
			free(h);
			nr_split_restore(list, state);
			nr_split_snapshot_free(state);
			cut_said(why);
			return 1;
		}
		async.inflight_cut = 0;
		async.inflight_has_motion = has_motion;
		async.inflight_shrunk = is_shrunk;
		async.launched_once = 1;
		async.frames_since_launch = 1;
		async.launches++;
		cut.last = value;
		cut.last_call = call;
		cut.last_jitter[0] = cut.last_jitter[1] = 0;
		cut.followed = follow;
		cut.said[0] = '\0';
	} else if (do_bounded_wait) {
		struct handover *h = calloc(1, sizeof *h);
		if (h) {
			h->fence = cut.gpu.fence;
			ID3D12Fence_AddRef(h->fence);
			h->value = inflight_v;
			h->session = cut.session;
			h->async_wait = 1;
			AcquireSRWLockExclusive(&cut.lock);
			async.wait_queued = 1;
			ReleaseSRWLockExclusive(&cut.lock);
			if (nr_split_cut(list, run_between_wait, drop_handover, h, state, why, sizeof why)) {
				async.bounded_waits++;
				struct cut_constants kh = k;
				kh.frame[0] = (uint32_t)inflight_v;
				kh.frame[1] = (uint32_t)(inflight_v >> 32);
				async_dispatch_harvest(list, &kh, async.inflight_cut, async.inflight_has_motion && has_motion);
				if (!async.inflight_cut) {
					async.ready_valid = 1;
					async.has_motion = async.inflight_has_motion && has_motion;
					async.harvested_value = inflight_v;
					async.harvested++;
					cut.primed = 2;
					will_apply = (config.strength > 0);
				}
			} else {
				AcquireSRWLockExclusive(&cut.lock);
				async.wait_queued = 0;
				ReleaseSRWLockExclusive(&cut.lock);
				ID3D12Fence_Release(h->fence);
				free(h);
				cut_said(why);
			}
		}
		async.frames_since_launch++;
		async.carried++;
	} else {
		async.frames_since_launch++;
		async.carried++;
	}

	if (will_apply) {
		async_dispatch_spread(list, p, &k, frame, frame_at, texture, async.has_motion && has_motion);
		cut_now = 1;
	}
	nr_split_restore(list, state);
	nr_split_snapshot_free(state);

	ULONGLONG now = GetTickCount64();
	if (!async.said) async.said = now;
	if (now - async.said >= 5000) {
		double secs = (now - async.said) / 1000.0;
		say("async: %llu launched (%.1f NR/s), %llu harvested, %llu carried, %llu waits in %.1f s (cadence %d, max_lag %d)\n",
		    (unsigned long long)async.launches, async.launches / secs,
		    (unsigned long long)async.harvested, (unsigned long long)async.carried,
		    (unsigned long long)async.bounded_waits, secs, config.async_cadence, config.async_max_lag);
		async.launches = async.harvested = async.carried = async.bounded_waits = 0;
		async.said = now;
	}
	return 1;
}

static void after_upscale(ID3D12GraphicsCommandList *list, const xess_d3d12_execute_params_t *p,
			  D3D12_RESOURCE_STATES frame_at, D3D12_RESOURCE_STATES vectors_at,
			  D3D12_RESOURCE_STATES depth_at, int reversed)
{
	if (config.async_cadence >= 1 && config.cache < 2) {
		if (record_async(list, p, frame_at, vectors_at)) return;
	} else if (async.inflight_value != 0) {
		/* Switching from async back to sync live: wait once for the in-flight job so
		 * sync never races with cut.gpu.input / cut.gpu.output. */
		uint64_t wait_v = async.inflight_value + 1;
		if (cut.gpu.fence && ID3D12Fence_GetCompletedValue(cut.gpu.fence) < wait_v) {
			HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
			if (ev && SUCCEEDED(ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, wait_v, ev)))
				WaitForSingleObject(ev, 2000);
			if (ev) CloseHandle(ev);
		}
		AcquireSRWLockExclusive(&cut.lock);
		async.inflight_value = 0;
		async.inflight_session = 0;
		async.inflight_cut = 0;
		async.wait_queued = 0;
		async.harvested_value = 0;
		ReleaseSRWLockExclusive(&cut.lock);
	}
	int chained = cache.chain && cache.chain + 1 == upscales;
	UINT motion_width = 0, motion_height = 0;
	DXGI_FORMAT motion_format = DXGI_FORMAT_UNKNOWN;
	D3D12_RESOURCE_DESC colour_desc;
	/* the cache's passes work in scene light: a display picture gets NR on every frame */
	int display = 0;
	if (config.cache >= 2 && p->pOutputTexture) {
		D3D12_RESOURCE_DESC output;
		ID3D12Resource_GetDesc(p->pOutputTexture, &output);
		UINT texel;
		int kind = kind_of(output.Format, &texel);
		display = kind >= 0 && display_kind(kind);
		static int told;
		if (display && !told++)
			say("the edit cache works in scene light; %s's output, 8 bits a channel, gets NR on every frame\n",
			    upscaler);
	}
	if (config.cache >= 2 && !display && p->pColorTexture && vectors_at != (D3D12_RESOURCE_STATES)-1) {
		ID3D12Resource_GetDesc(p->pColorTexture, &colour_desc);
		UINT render_width = p->inputWidth ? p->inputWidth : (UINT)colour_desc.Width;
		UINT render_height = p->inputHeight ? p->inputHeight : colour_desc.Height;
		if (motion_region(p, render_width, render_height, &motion_width, &motion_height, &motion_format)) {
			struct cache_frame f = {
				.motion_width = motion_width, .motion_height = motion_height, .motion_format = motion_format,
				.vectors_at = vectors_at, .depth_at = depth_at, .chained = chained,
			};
			cache.reversed = reversed;
			if (p->pDepthTexture && depth_at != (D3D12_RESOURCE_STATES)-1) {
				D3D12_RESOURCE_DESC d;
				ID3D12Resource_GetDesc(p->pDepthTexture, &d);
				if ((UINT64)p->inputDepthBase.x + render_width <= d.Width
				    && (UINT64)p->inputDepthBase.y + render_height <= d.Height) {
					f.depth = p->pDepthTexture;
					f.depth_base[0] = p->inputDepthBase.x;
					f.depth_base[1] = p->inputDepthBase.y;
					f.depth_size[0] = render_width;
					f.depth_size[1] = render_height;
				}
			}
			/* a change belongs to the shot, and to an unbroken line of frames */
			if (!chained || p->resetHistory) cache.newest = cache.older = -1;
			f.interval = cache_interval();
			uint32_t since = cache.newest >= 0 ? (uint32_t)(upscales - cache.born[cache.newest]) : 0;
			int refresh = cache.newest < 0 || since >= f.interval;
			if (config.shrink) {
				static int told;
				if (!told++) say("shrink is not taken with the edit cache: its passes work at the output\n");
			}
			if (refresh || !record_carry(list, p, frame_at, &f))
				record_cut(list, p, 1, frame_at, vectors_at, &f, CUT_PLAIN);
			return;
		}
	}
	/* NR on every frame: the cache off, or no vectors to carry it along; with `shrink`, on a smaller frame */
	cache.newest = cache.older = -1;
	record_cut(list, p, 1, frame_at, vectors_at, NULL, config.shrink ? CUT_SHRINK : CUT_PLAIN);
}

#include "nr_xess_watch.h"

/* The setup window's Enable NR, looked at once a second: a file's attributes, on the calling thread.
 * Every call of the upscaler comes through here, which is what the watch over the game counts. */
static void look_at_trigger(void)
{
	if (trigger[0] && GetTickCount64() - trigger_checked >= 1000) {
		trigger_checked = GetTickCount64();
		LONG on = GetFileAttributesW(trigger) != INVALID_FILE_ATTRIBUTES;
		if (InterlockedExchange(&trigger_on, on) != on)
			say("NR %s by the setup window\n", on ? "turned on" : "turned off");
	}
	watch_beat(config.enabled && trigger_on, nr.device);
}

xess_result_t xessD3D12Execute(xess_context_handle_t context, ID3D12GraphicsCommandList *list,
			       const xess_d3d12_execute_params_t *params)
{
	if (!real_execute) return XESS_RESULT_ERROR_CANT_LOAD_LIBRARY;
	if (passive) return real_execute(context, list, params);
	upscales++;
#ifdef NR_PROXY_PANEL
	nr_xess_panel_list(list);
#endif
	handed = params ? params->pColorTexture : NULL;
	cut_now = 0;
	look_at_trigger();
	if (nr.broken || !config.enabled || !trigger_on || !list || !params || !params->pColorTexture)
		return real_execute(context, list, params);
	/* XeSS takes its inputs in NON_PIXEL_SHADER_RESOURCE and its output in UNORDERED_ACCESS */
	const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	if (config.cut == AFTER || config.cut == DEFERRED) {
		/* XeSS's work goes into the list first, and the cut after it. mode=deferred's cut hands
		 * the daemon the colour XeSS was given, and lays NR's edit on its output through our own
		 * XeSS; an execute it cannot take gets mode=after. */
		xess_result_t result = real_execute(context, list, params);
		if (result == 0 && params->pOutputTexture && exposure_watch(list, params, read)
		    && light_watch(list, params, config.cut == AFTER)) {
			if (config.cut == DEFERRED && own_ready(list, params))
				record_cut(list, params, 0, read, read, NULL, CUT_DEFERRED);
			else
				after_upscale(list, params, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read, read,
					      (xess.flags & XESS_INIT_FLAG_INVERTED_DEPTH) != 0);
		}
		return result;
	}
	if (!exposure_watch(list, params, read) || !light_watch(list, params, 0))
		return real_execute(context, list, params);
	ID3D12Resource *mixed = config.cut == BEFORE ? record_cut(list, params, 0, read, read, NULL, CUT_PLAIN)
							 : record(list, params);
	if (!mixed) return real_execute(context, list, params);
	handed = mixed;
	xess_d3d12_execute_params_t changed = *params;
	changed.pColorTexture = mixed;
	changed.inputColorBase.x = 0;
	changed.inputColorBase.y = 0;
	return real_execute(context, list, &changed);
}

xess_result_t xessD3D12Init(xess_context_handle_t context, const xess_d3d12_init_params_t *params)
{
	if (!real_init) return XESS_RESULT_ERROR_CANT_LOAD_LIBRARY;
	xess_result_t result = real_init(context, params);
	if (params) {
		say("XeSS init: output %ux%u, quality %d, flags 0x%x -> %d\n",
		    params->outputResolution.x, params->outputResolution.y, params->qualitySetting,
		    params->initFlags, result);
		if (result == 0) {
			xess.flags = params->initFlags;
			xess.output = params->outputResolution;
			xess.quality = params->qualitySetting;
			/* a new context's exposure is read afresh */
			game_exposure.since = game_exposure.copies;
			for (int s = 0; s < EXPOSURE_SLOTS; s++) game_exposure.multiplier[s] = game_exposure.read[s] = 1;
			game_exposure.state = 0;
			game_exposure.said = 0;
			/* ... and its light measured afresh, from what is known of the game's */
			light.cut = light.copies + 1;
			light.wait = 0;
			light.streak = 0;
		}
	}
	return result;
}

/* The two scales the game may set: they say what a motion texel and a jitter offset mean,
 * so the trackers read both the way XeSS does. Said in the log when they change. */
xess_result_t xessSetVelocityScale(xess_context_handle_t context, float x, float y)
{
	if (!real_velocity_scale) return XESS_RESULT_ERROR_CANT_LOAD_LIBRARY;
	xess_result_t result = real_velocity_scale(context, x, y);
	if (result == 0 && (x != xess.velocity[0] || y != xess.velocity[1])) {
		xess.velocity[0] = x;
		xess.velocity[1] = y;
		say("XeSS velocity scale (%g, %g)\n", x, y);
	}
	return result;
}

xess_result_t xessSetJitterScale(xess_context_handle_t context, float x, float y)
{
	if (!real_jitter_scale) return XESS_RESULT_ERROR_CANT_LOAD_LIBRARY;
	xess_result_t result = real_jitter_scale(context, x, y);
	if (result == 0 && (x != xess.jitter[0] || y != xess.jitter[1])) {
		xess.jitter[0] = x;
		xess.jitter[1] = y;
		say("XeSS jitter scale (%g, %g)\n", x, y);
	}
	return result;
}

#ifndef NR_XESS_TEST
/* One of NR's proxies to a process. A game given both of them, its XeSS's and its FSR 3.1's
 * (nr_ffx.c), would have both hook the same command-list, queue and swap-chain classes, and draw
 * two panels: the second to load forwards every call as it is and does nothing else. The claim is
 * a named mutex with the process's id, held while the module is loaded. */
static HANDLE proxy_claim;

static int another_proxy(void)
{
	wchar_t name[64];
	_snwprintf(name, 64, L"Local\\dlss-nr-d3d12-proxy-%lu", GetCurrentProcessId());
	proxy_claim = CreateMutexW(NULL, FALSE, name);
	if (proxy_claim && GetLastError() == ERROR_ALREADY_EXISTS) {
		CloseHandle(proxy_claim);
		proxy_claim = NULL;
		return 1;
	}
	return 0;
}

/* At FreeLibrary, not at the process's end: a module loaded again may claim the process again. */
static void let_go_of_claim(void)
{
	if (proxy_claim) CloseHandle(proxy_claim);
	proxy_claim = NULL;
}

/* This DLL's directory into `here`, with its backslash, and the log's path beside it; 0 when the
 * path does not fit. */
static int find_here(HINSTANCE instance)
{
	DWORD length = GetModuleFileNameW(instance, here, MAX_PATH);
	if (!length || length >= MAX_PATH) return 0;
	wchar_t *slash = wcsrchr(here, L'\\');
	if (!slash) return 0;
	slash[1] = L'\0';
	_snwprintf(log_path, MAX_PATH + 16, L"%lsnr-xess.log", here);
	return 1;
}
#endif

#if !defined(NR_XESS_TEST) && !defined(NR_PROXY_FFX)
/* What a jump lands on when the original does not export the name: an older libxess. */
static xess_result_t missing_export(void)
{
	return -7;                      /* XESS_RESULT_ERROR_NOT_IMPLEMENTED */
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
	if (reason == DLL_PROCESS_DETACH && !reserved) let_go_of_claim();
	if (reason != DLL_PROCESS_ATTACH) return TRUE;
	DisableThreadLibraryCalls(instance);
	if (!find_here(instance)) return FALSE;
	/* By its full path: the game's DLL search path need not include this directory. */
	wchar_t original[MAX_PATH + 32];
	_snwprintf(original, MAX_PATH + 32, L"%lslibxess_nr_orig.dll", here);
	HMODULE module = LoadLibraryExW(original, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!module) {
		say("cannot load libxess_nr_orig.dll beside this one (error %lu); XeSS is unavailable\n",
		    GetLastError());
		return FALSE;
	}
	for (int i = 0; i < NR_XESS_FORWARDED; i++) {
		nr_xess_forward[i] = (void *)GetProcAddress(module, nr_xess_forwarded[i]);
		if (!nr_xess_forward[i]) nr_xess_forward[i] = (void *)missing_export;
	}
	real_execute = (execute_fn)(void *)GetProcAddress(module, "xessD3D12Execute");
	real_init = (init_fn)(void *)GetProcAddress(module, "xessD3D12Init");
	real_velocity_scale = (scale_fn)(void *)GetProcAddress(module, "xessSetVelocityScale");
	real_jitter_scale = (scale_fn)(void *)GetProcAddress(module, "xessSetJitterScale");
	real_create_context = (create_context_fn)(void *)GetProcAddress(module, "xessD3D12CreateContext");
	real_destroy_context = (destroy_context_fn)(void *)GetProcAddress(module, "xessDestroyContext");
	if (another_proxy()) {
		passive = 1;
		say("NR in front of XeSS, process %lu: another of NR's proxies is in this process already, so "
		    "this one hands every call to XeSS as it is\n", GetCurrentProcessId());
		return TRUE;
	}
	build_tables();
	nr_split_set_log(say_line);
	read_settings(1);
	say("NR in front of XeSS, process %lu\n", GetCurrentProcessId());
	start_panel();
	return TRUE;
}
#endif
