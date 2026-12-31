/* nr_opti.c — NR as a plugin of OptiScaler v10: dlss-nr.asi, which puts two upscalers into
 * OptiScaler's list, "NR + XeSS" and "NR + FSR", and a tab, NR, into its menu. Built from nr_ffx.c,
 * and so from nr_xess.c: the same cut, passes and daemon session as the proxies'.
 *
 * What OptiScaler offers. Its plugin SDK (third_party/optiscaler/optiscaler_plugin.h, API version 3)
 * has no place after the upscaler and hands a plugin nothing of a frame, so NR has to be the
 * upscaler: a provider of the kind OptiProvider_Ffx, whose five FidelityFX functions OptiScaler asks
 * for by name and calls as it would a DLL's. "NR + FSR"'s are nr_ffx.c's: each call goes on to a real
 * FSR, and after its dispatch NR's answer goes into its output. "NR + XeSS"'s make XeSS's calls of
 * them (below), there being no kind for XeSS.
 *
 * Which FSR and XeSS. OptiScaler's own amd_fidelityfx_upscaler_dx12.dll and libxess.dll, each as a
 * copy of the file under a name of NR's, loaded by this plugin. The modules OptiScaler has loaded
 * cannot be called: where the game brings no DLL of that name, OptiScaler detours its own one's
 * exports to take a game's calls, so a dispatch made from here would come back to it as the game's,
 * and it would hand that to its upscaler, this one, without end. Nor can a copy keep the name:
 * OptiScaler's LoadLibrary hooks answer these names, whatever the folder, with the module it has.
 * What it patches in its own FSR, the choice of FSR 4's model and preset, is not in the copy.
 *
 * When. OptiScaler loads its plugins and calls OptiPluginInit inside its own DllMain, so nothing there
 * loads a DLL, waits or starts a thread: the settings are read, the upscalers and the tab registered.
 * A DLL is copied and loaded when OptiScaler first asks for a function of its upscaler, which it does
 * once that is picked, and the process is claimed for this proxy (`another_proxy`) with the first.
 * Installed and not picked, the plugin leaves the game alone, and any other of NR's proxies in it.
 *
 * Where. OptiScaler\plugins\dlss-nr.asi, and beside it the folder OptiScaler\plugins\dlss-nr with the
 * rest of NR's: nr-xess.txt and nr-xess.log, as beside the proxies, and the copies.
 *
 * The tab moves the daemon's own settings through the panel's bridge (nr_menu_bridge.c): a change goes
 * to the daemon at once as the bridge's live preview and lasts until the game closes, and Save writes
 * it into the settings file. NR on and off is the trigger file, as in the panel and the setup window.
 * OptiScaler draws the tab on the thread that presents, so a callback only reads counters and writes
 * these small files. The panel itself, whose key is OptiScaler's too, is not in this build. */
#define NR_OPTI_PLUGIN
#include "nr_ffx.c"

#include "nr_file.h"
#include "nr_menu.h"
#include "nr_menu_bridge.h"
#include "nr_menu_strings.h"
#include "optiscaler_plugin.h"

static const OptiPluginApi *opti;
static OptiPlugin *plugin;
static wchar_t plugins_folder[MAX_PATH];   /* this file's, with its backslash; `here` is NR's in it */

/* A line for NR's log and for OptiScaler's, where somebody looks who has only that one. */
static void tell(OptiLogLevel level, const char *fmt, ...)
{
	char line[512];
	va_list args;
	va_start(args, fmt);
	vsnprintf(line, sizeof line, fmt, args);
	va_end(args);
	say("%s\n", line);
	if (opti) opti->Log(plugin, level, line);
}

/* A path for the log, in UTF-8: printf's %ls stops at the first letter outside ASCII. */
static const char *path_said(const wchar_t *path, char *out, int size)
{
	return WideCharToMultiByte(CP_UTF8, 0, path, -1, out, size, NULL, NULL) > 0 ? out : "(a path that does not fit)";
}

/* ---- The two upscalers: OptiScaler's own, each from a copy, and NR after it ---- */

static const char *take_xess(HMODULE module), *take_fsr(HMODULE module);

enum { NR_XESS, NR_FSR, PROVIDERS };
enum { UNASKED, LOADED, MISSING };
static struct provider {
	const char *name, *upscaler;             /* in OptiScaler's list; what NR comes after */
	const wchar_t *dll, *copy;               /* OptiScaler's file, and the name its copy goes by */
	const char *(*take)(HMODULE module);     /* the copy's functions; what is wrong with it, or NULL */
	volatile LONG state;
	char why[320];                           /* MISSING's reason, for the tab */
} providers[PROVIDERS] = {
	{ "NR + XeSS", "XeSS", L"libxess.dll", L"libxess_nr_orig.dll", take_xess, UNASKED, "" },
	{ "NR + FSR", "FSR", L"amd_fidelityfx_upscaler_dx12.dll", L"amd_fidelityfx_upscaler_dx12_nr_orig.dll", take_fsr,
	  UNASKED, "" },
};
static SRWLOCK providers_lock = SRWLOCK_INIT;
static struct provider *volatile picked;         /* the one OptiScaler asked or called last; NULL for neither */

static void now_picked(int which)
{
	picked = &providers[which];
	upscaler = providers[which].upscaler;
}

/* OptiScaler's DLL by its full path, into `path`: the module its LoadLibrary hook answers the name
 * with, the one it uses itself whatever OptiScaler.ini names; where nothing answers, the file in the
 * folder above the plugins', which is OptiScaler's own. Where NR's XeSS proxy was set up there before
 * the plugin, that file is NR's, and the one meant is what it stands in front of, by the same name as
 * the copy's: a copy of the proxy would load itself. */
static int find_dll(const struct provider *p, wchar_t path[MAX_PATH])
{
	HMODULE module = LoadLibraryExW(p->dll, NULL, 0);
	DWORD length = module ? GetModuleFileNameW(module, path, MAX_PATH) : 0;
	if (module) FreeLibrary(module);
	if (!length || length >= MAX_PATH) {
		int written = _snwprintf(path, MAX_PATH, L"%ls..\\%ls", plugins_folder, p->dll);
		if (written <= 0 || written >= MAX_PATH || GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return 0;
	}
	wchar_t behind[MAX_PATH];
	const wchar_t *slash = wcsrchr(path, L'\\');
	int written = slash ? _snwprintf(behind, MAX_PATH, L"%.*ls%ls", (int)(slash + 1 - path), path, p->copy) : 0;
	if (written > 0 && written < MAX_PATH && GetFileAttributesW(behind) != INVALID_FILE_ATTRIBUTES) wcscpy(path, behind);
	return 1;
}

/* Whether `copy` is `original` as it now is, by its size and its time of writing, which CopyFile keeps. */
static int same_file(const wchar_t *original, const wchar_t *copy)
{
	WIN32_FILE_ATTRIBUTE_DATA a, b;
	return GetFileAttributesExW(original, GetFileExInfoStandard, &a)
		&& GetFileAttributesExW(copy, GetFileExInfoStandard, &b) && a.nFileSizeLow == b.nFileSizeLow
		&& a.nFileSizeHigh == b.nFileSizeHigh && !CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime);
}

/* 0 with `p->why` when the upscaler cannot be had. */
static int load_copy(struct provider *p)
{
	wchar_t original[MAX_PATH], copy[MAX_PATH + 64];
	if (!find_dll(p, original)) {
		snprintf(p->why, sizeof p->why, "OptiScaler's %ls is not in its folder", p->dll);
		return 0;
	}
	_snwprintf(copy, MAX_PATH + 64, L"%ls%ls", here, p->copy);
	if (!same_file(original, copy) && !CopyFileW(original, copy, FALSE)) {
		DWORD error = GetLastError();
		if (GetFileAttributesW(copy) == INVALID_FILE_ATTRIBUTES) {
			snprintf(p->why, sizeof p->why, "%ls could not be copied into NR's folder (error %lu)", p->dll, error);
			return 0;
		}
		/* held by another game that runs from here, or read-only */
		tell(OptiLog_Warn, "%ls has changed and could not be copied (error %lu); the copy from before it runs",
		     p->dll, error);
	}
	HMODULE module = LoadLibraryExW(copy, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!module) {
		snprintf(p->why, sizeof p->why, "%ls could not be loaded (error %lu)", p->copy, GetLastError());
		return 0;
	}
	const char *wrong = p->take(module);
	if (wrong) {
		snprintf(p->why, sizeof p->why, "%ls %s", p->copy, wrong);
		return 0;
	}
	char from[MAX_PATH * 3], to[MAX_PATH * 3];
	say("%s is %s, a copy of %s\n", p->upscaler, path_said(copy, to, sizeof to), path_said(original, from, sizeof from));
	return 1;
}

/* This DLL's place in the process, once, whichever upscaler is picked first. */
static void take_process(void)
{
	static int taken;
	if (taken++) return;
	if (another_proxy()) {
		passive = 1;
		tell(OptiLog_Warn, "another of NR's DLLs is in this process already, so the upscalers of this one are "
		     "without NR");
		return;
	}
	build_tables();
	nr_split_set_log(say_line);
	if (config.cut != AFTER) say("mode=before, deferred and carry are the XeSS proxy's; here NR comes after the upscaler\n");
	config.cut = AFTER;
}

/* Once for each, when OptiScaler first asks for a function of it. */
static int take_provider(struct provider *p)
{
	AcquireSRWLockExclusive(&providers_lock);
	if (p->state == UNASKED) {
		int loaded = load_copy(p);
		if (loaded) take_process();
		if (!loaded) tell(OptiLog_Error, "%s cannot be used: %s", p->name, p->why);
		else if (!passive)
			tell(OptiLog_Info, "%s is picked: NR after OptiScaler's %s, process %lu", p->name, p->upscaler,
			     GetCurrentProcessId());
		InterlockedExchange(&p->state, loaded ? LOADED : MISSING);
	}
	int loaded = p->state == LOADED;
	ReleaseSRWLockExclusive(&providers_lock);
	return loaded;
}

/* ffxCreateBackendDX12Desc and ffxQueryDescGetVersions, as AMD's ffx_api_dx12.h and ffx_api.h have them */
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12 2u
struct ffx_backend_dx12 {
	ffxApiHeader header;
	void *device;
};
#define FFX_API_QUERY_DESC_TYPE_GET_VERSIONS 4u
struct ffx_get_versions {
	ffxApiHeader header;
	uint64_t create_type;
	void *device;
	uint64_t *count, *ids;
	const char **names;
};

/* ---- "NR + FSR": nr_ffx.c's five functions ---- */

static const char *take_fsr(HMODULE module)
{
	take_functions(module);
	return ffx.create && ffx.destroy && ffx.configure && ffx.query && ffx.dispatch ? NULL
		: "has not the FidelityFX API's five functions";
}

static ffxReturnCode_t fsr_create(ffxContext *context, ffxApiHeader *desc, const ffxAllocationCallbacks *memory)
{
	now_picked(NR_FSR);
	return ffxCreateContext(context, desc, memory);
}

/* ffxQuery, and once in the log the versions FSR has for this GPU: OptiScaler asks for them before
 * it makes a context, and takes the first unless its FFX upscaler option names another. */
static ffxReturnCode_t fsr_query(ffxContext *context, ffxApiHeader *desc)
{
	ffxReturnCode_t result = ffxQuery(context, desc);
	static volatile LONG said;
	const struct ffx_get_versions *q = (const void *)desc;
	if (result != FFX_API_RETURN_OK || !desc || desc->type != FFX_API_QUERY_DESC_TYPE_GET_VERSIONS || !q->count
	    || !q->names || InterlockedExchange(&said, 1))
		return result;
	char list[256] = "";
	for (uint64_t i = 0; i < *q->count && i < 16; i++) {
		size_t at = strlen(list);
		snprintf(list + at, sizeof list - at, "%s%s", at ? ", " : "", q->names[i] ? q->names[i] : "?");
	}
	say("FSR's versions here: %s\n", list[0] ? list : "none");
	return result;
}

static ffxReturnCode_t fsr_dispatch(ffxContext *context, const ffxApiHeader *desc)
{
	now_picked(NR_FSR);
	return ffxDispatch(context, desc);
}

/* ---- "NR + XeSS": the five functions over XeSS's ----
 *
 * OptiScaler hands its FSR and its XeSS the same things (FFXFeature_Dx12.cpp and XeSSFeature_Dx12.cpp
 * at 7e008081), so the pictures, the vectors with their scale, the jitter and the reset go across as
 * they are. What does not:
 *   - the version. OptiScaler sends a FidelityFX upscaler FSR's tuning from version 3.1.1 on, so the
 *     one version listed here is XeSS's own, 2.0.2.
 *   - pre-exposure. FSR divides its colour by it and multiplies by the exposure texture. XeSS
 *     multiplies by the texture and by xessSetExposureMultiplier's number, which is 1 over it. Under
 *     auto-exposure XeSS finds the light's scale as the light comes: there it gets no multiplier,
 *     which would go on top of what XeSS found.
 *   - the reactive mask is XeSS's responsive one. Whether there is one XeSS settles at init: it is
 *     told there is, and a frame without gets a mask of zeros.
 *   - the quality preset, which XeSS is told at init and OptiScaler tells no FidelityFX upscaler, nor
 *     the size of the render before the first frame. Ultra Performance is documented for inputs of
 *     1.0x to 3.0x, which holds every other preset's range.
 *   - sharpening, of which XeSS has none. The tab says where OptiScaler has its own.
 * Measured on 20 frames of a moving picture, XeSS 2.0.2 on the Arc 140V, 2026-12-28: a mask of zeros
 * and no mask give the same output to the bit (the mask costs XeSS 0.25 ms at 1080p), so do all seven
 * presets, and so does an exposure whether it comes by the texture, by the multiplier or by both.
 * tests/dx12/test_nr_opti.c compares the plugin's output with XeSS's own the same way. */

/* More of xess.h, beside what nr_xess.c has of it */
struct xess_version { uint16_t major, minor, patch, reserved; };
#define XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK 8u
#define XESS_INIT_FLAG_LDR_INPUT_COLOR 64u
#define XESS_QUALITY_SETTING_ULTRA_PERFORMANCE 100
#define XESS_LOGGING_LEVEL_ERROR 3
typedef xess_result_t (*version_fn)(struct xess_version *);
typedef xess_result_t (*multiplier_fn)(xess_context_handle_t, float);
typedef xess_result_t (*logging_fn)(xess_context_handle_t, int level, void (*said)(const char *message, int level));

static struct {
	version_fn get_version;
	multiplier_fn set_exposure_multiplier;
	logging_fn set_logging_callback;
	char version[24];
	int float_mask;      /* a mask of floats is taken from 2.0.1 on; before that, none is given */
} intel;

/* A FidelityFX context OptiScaler asked for, which is XeSS's. */
struct xess_upscale {
	xess_context_handle_t xess;      /* NULL where it could not be made again */
	ID3D12Device *device;            /* the game's, which outlives it */
	uint32_t made;                   /* the FidelityFX context's flags */
	uint32_t flags;                  /* XeSS's, and the output's size, of its init */
	xess_2d_t output;
	ID3D12Resource *no_mask;         /* zeros, for a frame with no mask */
	int dispatches;                  /* the first is said in the log, and one with another result */
	xess_result_t result;
};
static volatile LONG xess_contexts;      /* made and not given back */
static volatile float unsharpened;       /* the sharpness the newest frame asked for and did not get */

static const char *take_xess(HMODULE module)
{
	real_create_context = (create_context_fn)(void *)GetProcAddress(module, "xessD3D12CreateContext");
	real_destroy_context = (destroy_context_fn)(void *)GetProcAddress(module, "xessDestroyContext");
	real_init = (init_fn)(void *)GetProcAddress(module, "xessD3D12Init");
	real_execute = (execute_fn)(void *)GetProcAddress(module, "xessD3D12Execute");
	real_velocity_scale = (scale_fn)(void *)GetProcAddress(module, "xessSetVelocityScale");
	intel.get_version = (version_fn)(void *)GetProcAddress(module, "xessGetVersion");
	intel.set_exposure_multiplier = (multiplier_fn)(void *)GetProcAddress(module, "xessSetExposureMultiplier");
	intel.set_logging_callback = (logging_fn)(void *)GetProcAddress(module, "xessSetLoggingCallback");
	struct xess_version v = { 0 };
	if (!real_create_context || !real_destroy_context || !real_init || !real_execute || !real_velocity_scale
	    || !intel.get_version || !intel.set_exposure_multiplier || intel.get_version(&v))
		return "has not the XeSS functions this needs";
	snprintf(intel.version, sizeof intel.version, "%u.%u.%u", v.major, v.minor, v.patch);
	say("XeSS's version here: %s\n", intel.version);
	intel.float_mask = v.major > 2 || (v.major == 2 && (v.minor || v.patch >= 1));
	return NULL;
}

/* XeSS's own word on an error, which its return codes do not name. */
static void xess_said(const char *message, int level)
{
	static char last[256];
	(void)level;
	if (!message || !strncmp(last, message, sizeof last - 1)) return;
	snprintf(last, sizeof last, "%s", message);
	say("XeSS says: %s\n", message);
}

static uint32_t xess_flags(uint32_t made, int exposure_texture)
{
	uint32_t flags = intel.float_mask ? XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK : 0;
	if (!(made & FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE)) flags |= XESS_INIT_FLAG_LDR_INPUT_COLOR;
	if (made & FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) flags |= XESS_INIT_FLAG_HIGH_RES_MV;
	if (made & FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION) flags |= XESS_INIT_FLAG_JITTERED_MV;
	if (made & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) flags |= XESS_INIT_FLAG_INVERTED_DEPTH;
	if (made & FFX_UPSCALE_ENABLE_AUTO_EXPOSURE) flags |= XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
	else if (exposure_texture) flags |= XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE;
	return flags;
}

/* XeSS's context for `c`, with its flags and for its output. */
static xess_result_t make_xess(struct xess_upscale *c)
{
	xess_result_t result = real_create_context(c->device, &c->xess);
	if (result == 0) {
		if (intel.set_logging_callback) intel.set_logging_callback(c->xess, XESS_LOGGING_LEVEL_ERROR, xess_said);
		const xess_d3d12_init_params_t init = { .outputResolution = c->output,
			.qualitySetting = XESS_QUALITY_SETTING_ULTRA_PERFORMANCE, .initFlags = c->flags };
		result = xessD3D12Init(c->xess, &init);
		if (result) real_destroy_context(c->xess);
	}
	if (!result) return 0;
	c->xess = NULL;
	tell(OptiLog_Error, "XeSS %s makes no context for a %ux%u output (%d)", intel.version, c->output.x, c->output.y, result);
	return result;
}

static ffxReturnCode_t xess_create(ffxContext *context, ffxApiHeader *desc, const ffxAllocationCallbacks *memory)
{
	(void)memory;
	now_picked(NR_XESS);
	const struct ffx_create_upscale *upscale = NULL;
	ID3D12Device *device = NULL;
	for (const ffxApiHeader *h = desc; h; h = h->pNext) {
		if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE) upscale = (const void *)h;
		else if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12) device = ((const struct ffx_backend_dx12 *)h)->device;
	}
	if (!context || !upscale || !device) return FFX_API_RETURN_ERROR_PARAMETER;
	/* XeSS makes no picture smaller. Told so, OptiScaler asks for one of the render's size and
	 * brings that down itself. */
	if (upscale->max_render.width > upscale->max_upscale.width || upscale->max_render.height > upscale->max_upscale.height) {
		say("XeSS does not take a render of up to %ux%u down to %ux%u\n", upscale->max_render.width,
		    upscale->max_render.height, upscale->max_upscale.width, upscale->max_upscale.height);
		return FFX_API_RETURN_ERROR_PARAMETER;
	}
	struct xess_upscale *c = calloc(1, sizeof *c);
	if (!c) return FFX_API_RETURN_ERROR_MEMORY;
	c->device = device;
	c->made = upscale->flags;
	c->flags = xess_flags(upscale->flags, 1);
	c->output.x = upscale->max_upscale.width;
	c->output.y = upscale->max_upscale.height;
	if (intel.float_mask) {
		/* a new resource's memory is zeros */
		const D3D12_RESOURCE_DESC mask = { .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
			.Width = upscale->max_render.width, .Height = upscale->max_render.height, .DepthOrArraySize = 1,
			.MipLevels = 1, .Format = DXGI_FORMAT_R8_UNORM, .SampleDesc = { 1, 0 } };
		c->no_mask = own_make(device, &mask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}
	if ((intel.float_mask && !c->no_mask) || make_xess(c)) {
		if (c->no_mask) ID3D12Resource_Release(c->no_mask);
		free(c);
		return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
	}
	InterlockedIncrement(&xess_contexts);
	*context = c;
	return FFX_API_RETURN_OK;
}

/* OptiScaler gives a context back once the GPU is done with it, and so with those of XeSS's that were
 * let go before it; with the last one they go too. */
static ffxReturnCode_t xess_destroy(ffxContext *context, const ffxAllocationCallbacks *memory)
{
	(void)memory;
	struct xess_upscale *c = context ? *context : NULL;
	if (!c) return FFX_API_RETURN_ERROR_PARAMETER;
	if (c->xess) real_destroy_context(c->xess);
	if (c->no_mask) ID3D12Resource_Release(c->no_mask);
	free(c);
	*context = NULL;
	if (InterlockedDecrement(&xess_contexts) == 0)
		for (int i = 0; i < OWN_RETIRED; i++) own_let_go(i);
	return FFX_API_RETURN_OK;
}

static ffxReturnCode_t xess_configure(ffxContext *context, const ffxApiHeader *desc)
{
	(void)context;
	(void)desc;
	return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;   /* FSR's tuning, which XeSS has none of */
}

/* The one version, XeSS's: the count when the arrays are not given, then its id and name into them. */
static ffxReturnCode_t xess_query(ffxContext *context, ffxApiHeader *desc)
{
	(void)context;
	const struct ffx_get_versions *q = (const void *)desc;
	if (!desc || desc->type != FFX_API_QUERY_DESC_TYPE_GET_VERSIONS) return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
	if (!q->count) return FFX_API_RETURN_ERROR_PARAMETER;
	if (*q->count) {
		if (q->ids) q->ids[0] = 1;
		if (q->names) q->names[0] = intel.version;
	}
	*q->count = 1;
	return FFX_API_RETURN_OK;
}

static ffxReturnCode_t xess_dispatch(ffxContext *context, const ffxApiHeader *desc)
{
	struct xess_upscale *c = context ? *context : NULL;
	const struct ffx_dispatch_upscale *d = (const void *)desc;
	if (!c || !d) return FFX_API_RETURN_ERROR_PARAMETER;
	if (desc->type != FFX_API_DISPATCH_DESC_TYPE_UPSCALE) return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
	ID3D12GraphicsCommandList *list = d->command_list;
	if (!list || !d->colour.resource || !d->output.resource) return FFX_API_RETURN_ERROR_PARAMETER;
	now_picked(NR_XESS);
	upscales++;
	handed = d->colour.resource;
	cut_now = 0;
	look_at_trigger();

	/* What XeSS settles at init can change from one FidelityFX dispatch to the next: the output's
	 * size, and whether an exposure texture comes. Then it is made again, and the one before it let
	 * go once the GPU is past its last frame. */
	own_collect();
	const uint32_t flags = xess_flags(c->made, d->exposure.resource != NULL);
	const xess_2d_t output = { d->upscale_size.width ? d->upscale_size.width : c->output.x,
				   d->upscale_size.height ? d->upscale_size.height : c->output.y };
	if (!c->xess || flags != c->flags || output.x != c->output.x || output.y != c->output.y) {
		own_retire(NULL, c->xess);
		c->flags = flags;
		c->output = output;
		if (make_xess(c)) return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
	}
	const float from_pre_exposure = d->pre_exposure > 0 ? 1 / d->pre_exposure : 1;
	const int texture = (flags & XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE) != 0;
	xess.flags = flags;
	xess.output = output;
	xess.jitter[0] = xess.jitter[1] = 1;
	xess.multiplier = texture ? from_pre_exposure : 1;
	const xess_d3d12_execute_params_t p = {
		.pColorTexture = d->colour.resource,
		.pVelocityTexture = d->motion.resource,
		.pDepthTexture = d->depth.resource,
		.pExposureScaleTexture = texture ? d->exposure.resource : NULL,
		.pResponsivePixelMaskTexture = !intel.float_mask ? NULL : d->reactive.resource ? d->reactive.resource : c->no_mask,
		.pOutputTexture = d->output.resource,
		.jitterOffsetX = d->jitter.x, .jitterOffsetY = d->jitter.y,
		/* read where neither the texture nor XeSS itself gives the exposure: then it is 1, as FSR takes it */
		.exposureScale = texture || (flags & XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE) ? 1 : from_pre_exposure,
		.resetHistory = d->reset,
		.inputWidth = d->render_size.width, .inputHeight = d->render_size.height,
	};
	xessSetVelocityScale(c->xess, d->motion_scale.x, d->motion_scale.y);
	intel.set_exposure_multiplier(c->xess, xess.multiplier);
	const xess_result_t result = real_execute(c->xess, list, &p);
	unsharpened = d->sharpening ? d->sharpness : 0;
	const int first = c->dispatches++ == 0;
	if (first || result != c->result)
		say("XeSS dispatch on context %p: render %ux%u, output %ux%u, output state 0x%x, vectors state 0x%x and "
		    "scale (%g, %g), pre-exposure %g, exposure texture %s, mask %s, sharpening %d (%g), flags 0x%x -> %d\n",
		    (void *)c, p.inputWidth, p.inputHeight, output.x, output.y, d->output.state, d->motion.state, d->motion_scale.x,
		    d->motion_scale.y, d->pre_exposure, d->exposure.resource ? "given" : "none",
		    d->reactive.resource ? "given" : "none", d->sharpening, d->sharpness, d->flags, result);
	c->result = result;
	if (result) return FFX_API_RETURN_ERROR;
	if (passive || nr.broken || !config.enabled || !trigger_on) return FFX_API_RETURN_OK;

	/* XeSS's work is in the list, and NR's comes after it, as in nr_xess.c's xessD3D12Execute.
	 * OptiScaler hands the inputs and the output in the states XeSS wants them in. */
	const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	if (colour_taken(c->made, d, first) && exposure_watch(list, &p, read) && light_watch(list, &p, 1))
		after_upscale(list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read, read,
			      (flags & XESS_INIT_FLAG_INVERTED_DEPTH) != 0);
	return FFX_API_RETURN_OK;
}

/* A provider's functions by the names a FidelityFX DLL exports them under. None when there is no
 * upscaler to call, which OptiScaler tells the player and falls back from. */
static void *provider_function(void *user, const char *name)
{
	struct provider *p = user;
	static const struct { const char *name; void *function[PROVIDERS]; } functions[] = {
		{ "ffxCreateContext", { (void *)xess_create, (void *)fsr_create } },
		{ "ffxDestroyContext", { (void *)xess_destroy, (void *)ffxDestroyContext } },
		{ "ffxConfigure", { (void *)xess_configure, (void *)ffxConfigure } },
		{ "ffxQuery", { (void *)xess_query, (void *)fsr_query } },
		{ "ffxDispatch", { (void *)xess_dispatch, (void *)fsr_dispatch } },
	};
	for (size_t i = 0; name && i < sizeof functions / sizeof functions[0]; i++)
		if (!strcmp(name, functions[i].name)) {
			now_picked((int)(p - providers));
			return take_provider(p) ? functions[i].function[p - providers] : NULL;
		}
	return NULL;
}

/* ---- The tab ---- */

#define TAB_LANGUAGE NR_MENU_LANG_EN       /* as the rest of OptiScaler's menu */

/* A number of the daemon's as a slider. While it is dragged `value` is the slider's own; the daemon
 * gets each step of it (`at_once`), or the one it is let go at. */
struct dial {
	const char *knob;
	int at_once, held;
	float value;
};

static struct {
	nr_menu_bridge *bridge;      /* NULL until the tab is first drawn, or with no NR_SETTINGS */
	int opened, unsaved, have_preset_b, backend_changed;
	char settings[1088], env[1088];
	long long stamp;             /* the settings file as last read or saved */
	ULONGLONG looked, drawn;
	/* The render scale remakes the session and its buffers, so it goes when the slider is let go. */
	struct dial render_scale, intensity, detail_strength, colour_strength, temporal;
} tab = {
	.render_scale = { "render_scale", 0, 0, 0 },
	.intensity = { "intensity", 1, 0, 0 },
	.detail_strength = { "detail_strength", 1, 0, 0 },
	.colour_strength = { "colour_strength", 1, 0, 0 },
	.temporal = { "temporal", 1, 0, 0 },
};

/* What the status line tells, taken once a second while the tab is drawn. */
static struct {
	ULONGLONG at;
	uint64_t upscales, frames, network_us, reported;
	int used;                    /* dispatches came since the look before */
	double rate, network_ms;     /* NR's frames a second, and the network's time in each; 0: not known */
} look;

static void take_look(ULONGLONG now)
{
	if (look.at && now - look.at < 1000) return;
	uint64_t frames, network_us, reported, calls = upscales;
	panel_nr_counts(NULL, &frames, &network_us, &reported);
	look.used = calls != look.upscales;
	if (look.at && now - look.at < 3000) {
		look.rate = (double)(frames - look.frames) * 1000 / (double)(now - look.at);
		look.network_ms = reported > look.reported
			? (double)(network_us - look.network_us) / 1000 / (double)(reported - look.reported) : 0;
	} else {
		look.rate = 0;           /* the tab was shut meanwhile */
	}
	look.at = now;
	look.upscales = calls;
	look.frames = frames;
	look.network_us = network_us;
	look.reported = reported;
}

/* Whether OptiScaler upscales with a context of ours: one made and not given back. */
static int have_context(void)
{
	int have = xess_contexts > 0;
	AcquireSRWLockShared(&contexts_lock);
	for (int i = 0; i < FFX_CONTEXTS; i++) have |= contexts[i].context != NULL;
	ReleaseSRWLockShared(&contexts_lock);
	return have;
}

enum { PLAIN, GOOD, WAITING };

static int status_line(char *text, size_t size)
{
	const struct provider *p = picked;
	if (p && p->state == MISSING) {
		snprintf(text, size, "%s cannot be used: %s.", p->name, p->why);
		return WAITING;
	}
	if (p && passive) {
		snprintf(text, size, "Another of NR's DLLs works in this game already, so this one is %s alone.", p->upscaler);
		return WAITING;
	}
	if (!p || !have_context()) {
		snprintf(text, size, "Not in use. Choose \"%s\" or \"%s\" among OptiScaler's upscalers.",
			 providers[NR_XESS].name, providers[NR_FSR].name);
		return PLAIN;
	}
	if (!look.used) {
		snprintf(text, size, "The game upscales no frames at the moment.");
		return PLAIN;
	}
	if (nr.broken) {
		snprintf(text, size, "NR has stopped in this game; nr-xess.log says why.");
		return WAITING;
	}
	if (!config.enabled || !trigger_on) {
		snprintf(text, size, "Off: the game gets %s's picture as it is.", p->upscaler);
		return PLAIN;
	}
	/* written by the game's thread and the worker's: a copy, ended whatever it caught */
	char said[sizeof cut.said];
	memcpy(said, cut.said, sizeof said);
	said[sizeof said - 1] = '\0';
	if (said[0] || !cut.answered) {
		snprintf(text, size, "%s alone for now: %s.", p->upscaler, said[0] ? said : "NR is starting");
		return WAITING;
	}
	char mode[64] = "";
	if (inproc.engine && config.async_cadence > 0) {
		if (config.async_max_lag > 0)
			snprintf(mode, sizeof mode, " (in-process, async, lag %d)", config.async_max_lag);
		else
			snprintf(mode, sizeof mode, " (in-process, async, unbounded)");
	} else if (inproc.engine) {
		snprintf(mode, sizeof mode, " (in-process)");
	} else if (config.async_cadence > 0) {
		if (config.async_max_lag > 0)
			snprintf(mode, sizeof mode, " (async, lag %d)", config.async_max_lag);
		else
			snprintf(mode, sizeof mode, " (async, unbounded)");
	}
	int n = snprintf(text, size, "On%s: %u frames answered, %u declined",
			 mode, cut.answered, cut.declined);
	if (look.rate > 0 && n > 0 && (size_t)n < size)
		n += snprintf(text + n, size - (size_t)n, "; %.0f a second", look.rate);
	if (look.rate > 0 && look.network_ms > 0 && n > 0 && (size_t)n < size)
		n += snprintf(text + n, size - (size_t)n, ", %.1f ms of network each", look.network_ms);
	if (n > 0 && (size_t)n < size) snprintf(text + n, size - (size_t)n, ".");
	return GOOD;
}

/* The bridge over the daemon's settings file, at the tab's first drawing. */
static int open_settings(void)
{
	if (tab.opened) return tab.bridge != NULL;
	tab.opened = 1;
	ansi_path(env_value(L"NR_SETTINGS"), tab.settings, sizeof tab.settings);
	if (!tab.settings[0]) return 0;
	wchar_t env[1024];
	if (config.env[0] && MultiByteToWideChar(CP_UTF8, 0, config.env, -1, env, 1024))
		ansi_path(env, tab.env, sizeof tab.env);
	nr_menu_bridge_use_env_file(tab.env);   /* keeps the pointer */
	const wchar_t *root = env_value(L"NR_ROOT");
	if (root && root[0]) {
		wchar_t weights_b[MAX_PATH * 3];
		int n = _snwprintf(weights_b, MAX_PATH * 3, L"%ls\\work\\mlxw\\dlssnr-b-logical.safetensors", root);
		tab.have_preset_b = n > 0 && n < MAX_PATH * 3 && GetFileAttributesW(weights_b) != INVALID_FILE_ATTRIBUTES;
	} else {
		tab.have_preset_b = 1;
	}
	tab.stamp = nr_file_stamp(tab.settings);
	tab.bridge = nr_menu_bridge_create_headless(tab.settings, TAB_LANGUAGE);
	return tab.bridge != NULL;
}

/* A settings file written since by the setup window or a hand: taken over, unless the tab holds
 * changes nobody has saved. */
static void look_outside(ULONGLONG now)
{
	if (tab.unsaved || now - tab.looked < 1000) return;
	tab.looked = now;
	long long stamp = nr_file_stamp(tab.settings);
	if (!stamp || stamp == tab.stamp) return;
	tab.stamp = stamp;
	nr_menu_bridge_revert(tab.bridge);
}

/* A tooltip has the line breaks its text has, and the knobs' hints are whole sentences. */
static void tooltip(const char *hint)
{
	char text[1024];
	size_t n = 0, start = 0, space = 0;
	for (; hint && *hint && n + 1 < sizeof text; hint++) {
		if (*hint == ' ') space = n;
		text[n++] = *hint;
		if (n - start > 64 && space > start) {
			text[space] = '\n';
			start = space + 1;
		}
	}
	text[n] = '\0';
	if (n) opti->ItemTooltip(text);
}

static int knob_row(const char *name)
{
	for (int i = 0; i < nr_menu_bridge_knob_count(); i++)
		if (!strcmp(nr_menu_bridge_knob_name(i), name)) return i;
	return -1;
}

static void set_knob(int row, float value)
{
	if (nr_menu_bridge_set(tab.bridge, row, value)) tab.unsaved = 1;
	else tell(OptiLog_Warn, "%s.live could not be written, so the daemon does not hear of the change", tab.settings);
}

static void draw_dial(struct dial *d)
{
	int row = knob_row(d->knob);
	float low, high, step;
	if (row < 0 || !nr_menu_bridge_knob_range(row, &low, &high, &step, NULL)) return;
	float now = (float)atof(nr_menu_bridge_row_value(tab.bridge, row));
	if (!d->held) d->value = now;
	if (opti->SliderFloat(nr_menu_bridge_row_label(tab.bridge, row, TAB_LANGUAGE), &d->value, low, high, "%.2f")) {
		d->held = 1;
		d->value = low + roundf((d->value - low) / step) * step;   /* what the knob takes, shown so */
	}
	int let_go = opti->ItemDeactivatedAfterEdit();
	tooltip(nr_menu_bridge_row_hint(tab.bridge, row, TAB_LANGUAGE));
	if (d->held && (d->at_once || let_go) && fabsf(d->value - now) > step / 2) set_knob(row, d->value);
	if (let_go) d->held = 0;
}

static void draw_choice(const char *knob)
{
	int row = knob_row(knob), count = row < 0 ? 0 : nr_menu_bridge_knob_choice_count(row);
	char names[8][NR_KNOB_CHOICE_NAME_SIZE];
	const char *items[8];
	if (count < 1 || count > 8) return;
	for (int i = 0; i < count; i++) {
		nr_menu_bridge_knob_choice_name(row, i, TAB_LANGUAGE, names[i], sizeof names[i]);
		items[i] = names[i];
	}
	int32_t current = nr_menu_bridge_knob_choice_index(tab.bridge, row);
	if (opti->Combo(nr_menu_bridge_row_label(tab.bridge, row, TAB_LANGUAGE), &current, items, count, NULL))
		set_knob(row, (float)current);
	tooltip(nr_menu_bridge_row_hint(tab.bridge, row, TAB_LANGUAGE));
}

/* One line of nr-xess.txt changed and every other as it was, setup's and a player's own. The file is
 * replaced whole or not at all: one that is there and cannot be read stays, since written with this
 * line alone it would name no daemon any more. Setup takes the change over (windows_wizard_core.py,
 * _follow_game). */
static int write_xess_setting(const char *key, const char *value)
{
	enum { LIMIT = 1 << 16 };
	wchar_t path[MAX_PATH + 16], tmp[MAX_PATH + 24];
	_snwprintf(path, MAX_PATH + 16, L"%lsnr-xess.txt", here);
	_snwprintf(tmp, MAX_PATH + 24, L"%lsnr-xess.txt.tmp", here);
	char line[128];
	const int length = snprintf(line, sizeof line, "%s=%s\n", key, value);
	char *text = malloc(LIMIT + 1), *content = malloc(LIMIT + sizeof line + 1);
	const size_t name = strlen(key);
	size_t size = 0, used = 0;
	int found = 0;
	FILE *in = _wfopen(path, L"rb");
	int ok = text && content && length > 0 && (size_t)length < sizeof line
		 && (in || GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES);
	if (ok && in) {
		size = fread(text, 1, LIMIT + 1, in);
		ok = !ferror(in) && size <= LIMIT;
	}
	if (in) fclose(in);
	for (size_t at = 0, next; ok && at < size; at = next) {
		for (next = at; next < size && text[next] != '\n';) next++;
		if (next < size) next++;
		const int same = next - at > name && !memcmp(text + at, key, name) && text[at + name] == '=';
		if (same && found++) continue;
		memcpy(content + used, same ? line : text + at, same ? (size_t)length : next - at);
		used += same ? (size_t)length : next - at;
	}
	if (ok && !found) {
		if (used && content[used - 1] != '\n') content[used++] = '\n';
		memcpy(content + used, line, (size_t)length);
		used += (size_t)length;
	}
	FILE *out = ok ? _wfopen(tmp, L"wb") : NULL;
	if (out) {
		ok = fwrite(content, 1, used, out) == used;
		ok = fclose(out) == 0 && ok;
		ok = ok && MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING);
		if (!ok) DeleteFileW(tmp);
	}
	free(text);
	free(content);
	return ok && out;
}

static void draw_tab(void *user)
{
	(void)user;
	ULONGLONG now = GetTickCount64();
	if (now - tab.drawn > 500)   /* shut in mid-drag */
		tab.render_scale.held = tab.intensity.held = tab.detail_strength.held =
			tab.colour_strength.held = tab.temporal.held = 0;
	tab.drawn = now;
	take_look(now);
	int ready = open_settings();
	if (ready) look_outside(now);

	opti->Section("Neural rendering");
	int live = panel_trigger_get(NULL);
	bool on = live < 0 ? config.enabled != 0 : live > 0;
	opti->Disabled(live < 0);
	if (opti->Checkbox("Enabled", &on)) panel_trigger_set(NULL, on);
	opti->Disabled(false);
	const struct provider *p = picked;
	const char *whose = p && have_context() ? p->upscaler : "the upscaler";
	char hint[160];
	snprintf(hint, sizeof hint, "DLSS 5 Neural Rendering on %s's picture, before the game's interface is drawn. "
		 "Off, %s alone.", whose, whose);
	tooltip(hint);
	bool async_on = config.async_cadence > 0;
	if (opti->Checkbox("Async (low latency)", &async_on)) {
		config.async_cadence = async_on ? 1 : 0;
		if (async_on && config.cache >= 2) {
			config.cache = 0;
			if (!write_xess_setting("cache", "0"))
				tell(OptiLog_Warn, "nr-xess.txt could not be updated for cache=0");
		}
		if (!write_xess_setting("async", async_on ? "1" : "0"))
			tell(OptiLog_Warn, "nr-xess.txt could not be updated for async=%d", config.async_cadence);
		say("async mode %s from OptiScaler's menu\n", async_on ? "enabled" : "disabled");
	}
	tooltip("Runs NR without stalling the game's GPU queue, motion-warping the latest completed answer with "
		"disocclusion release. Lower latency and higher FPS when the GPU is not saturated.");
	if (async_on) {
		static const int lag_values[5] = { 1, 2, 3, 4, 0 };
		static const char *const lag_labels[5] = {
			"1 frame (freshest)",
			"2 frames (balanced)",
			"3 frames (faster)",
			"4 frames",
			"Unbounded (0)",
		};
		const char *items[6];
		char custom_label[40];
		int count = 5, current = -1;
		for (int i = 0; i < 5; i++) {
			items[i] = lag_labels[i];
			if (config.async_max_lag == lag_values[i]) current = i;
		}
		if (current < 0) {
			snprintf(custom_label, sizeof custom_label, "%d frames (custom)", config.async_max_lag);
			items[count] = custom_label;
			current = count++;
		}
		if (opti->Combo("Async max lag", &current, items, count, NULL) && current >= 0 && current < 5) {
			char val[16];
			config.async_max_lag = lag_values[current];
			snprintf(val, sizeof val, "%d", config.async_max_lag);
			if (!write_xess_setting("async_max_lag", val))
				tell(OptiLog_Warn, "nr-xess.txt could not be updated for async_max_lag=%d", config.async_max_lag);
			say("async_max_lag set to %d from OptiScaler's menu\n", config.async_max_lag);
		}
		tooltip("Max frames in flight before waiting once for the daemon reply. Lower values keep NR fresher; "
			"Unbounded may starve NR on a busy GPU.");
	}
	if (ready) {
		draw_dial(&tab.render_scale);
		draw_choice("profile");
		draw_dial(&tab.intensity);
		draw_dial(&tab.detail_strength);
		draw_dial(&tab.colour_strength);
		draw_dial(&tab.temporal);
		if (nr_menu_bridge_pacing_available(tab.bridge)) {
			const char *networks[2] = {
				nr_menu_text(TAB_LANGUAGE, NR_STR_CHOICE_WEIGHTS_HT),
				nr_menu_text(TAB_LANGUAGE, NR_STR_CHOICE_WEIGHTS_CC_SMALL_FP8),
			};
			const bool disabled[2] = { false, !tab.have_preset_b };
			int32_t preset = nr_menu_bridge_preset(tab.bridge) ? 1 : 0;
			if (opti->Combo(nr_menu_text(TAB_LANGUAGE, NR_STR_WEIGHTS), &preset, networks, 2, disabled)) {
				if (nr_menu_bridge_set_pacing(tab.bridge, NR_PACING_PRESET, preset)) tab.unsaved = 1;
				else tell(OptiLog_Warn, "%s.live could not be written, so the daemon does not hear of the change", tab.settings);
			}
			tooltip("Switches between the full network (A) and the smaller, faster one (B) live. Save keeps the choice for the next start.");
			const char *backends[NR_BACKEND_COUNT] = {
				nr_menu_text(TAB_LANGUAGE, NR_STR_BACKEND_VULKAN),
				nr_menu_text(TAB_LANGUAGE, NR_STR_BACKEND_OPENCL),
				nr_menu_text(TAB_LANGUAGE, NR_STR_BACKEND_OPENCL_FAST),
			};
			int32_t backend = nr_menu_bridge_pacing_backend(tab.bridge);
			if (backend < NR_BACKEND_VULKAN || backend >= NR_BACKEND_COUNT) backend = NR_BACKEND_VULKAN;
			if (opti->Combo(nr_menu_text(TAB_LANGUAGE, NR_STR_BACKEND), &backend, backends, NR_BACKEND_COUNT, NULL)) {
				if (nr_menu_bridge_set_pacing(tab.bridge, NR_PACING_BACKEND, backend)) {
					tab.backend_changed = 1;
					say("compute backend set to %s from OptiScaler's menu\n", backends[backend]);
				} else {
					tell(OptiLog_Warn, "%s could not be written", tab.env);
				}
			}
			tooltip(nr_menu_text(TAB_LANGUAGE, NR_STR_BACKEND_HINT));
			if (tab.backend_changed)
				opti->TextDisabled("Compute backend saved; takes effect at the next start of the game.");
		}
		if (opti->Button("Save")) {
			nr_menu_bridge_set_nr_saved(tab.bridge, panel_trigger_get(NULL) > 0);
			if (nr_menu_bridge_save(tab.bridge)) {
				tab.unsaved = 0;
				tab.stamp = nr_file_stamp(tab.settings);
				say("settings saved from OptiScaler's menu\n");
			} else {
				tell(OptiLog_Warn, "%s could not be written", tab.settings);
			}
		}
		tooltip("Keeps these settings for the next start of the game. OptiScaler's own Save Settings does not.");
		opti->SameLine();
		if (opti->Button("Revert")) {
			nr_menu_bridge_revert(tab.bridge);
			tab.unsaved = 0;
			tab.stamp = nr_file_stamp(tab.settings);
		}
		tooltip("Restores the last saved settings.");
		opti->SameLine();
		if (opti->Button("Reset")) {
			nr_menu_bridge_reset(tab.bridge);
			tab.unsaved = 1;
		}
		tooltip("Returns the sliders to their defaults until you Save or close the game.");
		if (tab.unsaved) {
			opti->SameLine();
			opti->TextDisabled("Changed, until the game closes");
		}
	}

	opti->Section("Status");
	char text[640];
	int tone = PLAIN;
	if (ready) {
		tone = status_line(text, sizeof text);
	} else {
		snprintf(text, sizeof text, "NR is not set up here: %s",
			 config.env[0] ? "nr-env.txt names no settings file." : "nr-xess.txt names no nr-env.txt.");
		tone = WAITING;
	}
	if (tone == GOOD) opti->TextColored(0.35f, 0.80f, 0.40f, 1, text);
	else if (tone == WAITING) opti->TextColored(1, 0.75f, 0.20f, 1, text);
	else opti->Text(text);
	/* OptiScaler sharpens after its own XeSS, and after a FidelityFX upscaler only when told to */
	if (p == &providers[NR_XESS] && look.used && unsharpened > 0 && have_context())
		opti->TextDisabled("XeSS does not sharpen. For the sharpening the game asks for, pick RCAS as the Method "
				   "under Sharpness in OptiScaler's menu.");
}

/* ---- The plugin ---- */

/* OptiScaler's call, once, inside its own DllMain (see above). False: nothing is registered. */
__declspec(dllexport) bool OptiPluginInit(const OptiPluginApi *api, OptiPlugin *given)
{
	CreateDirectoryW(here, NULL);
	if (!OPTI_API_HAS(api, RegisterProvider)) {
		say("OptiScaler's plugin API is version %u, and an upscaler from a plugin needs 3: OptiScaler v10's "
		    "nightly builds have it\n", api ? api->version : 0);
		if (OPTI_API_HAS(api, Log))
			api->Log(given, OptiLog_Error, "this OptiScaler cannot take an upscaler from a plugin (API version 3)");
		return false;
	}
	opti = api;
	plugin = given;
	/* OptiScaler lets its plugins go as the process ends, and keeps their functions until then; so do
	 * the command lists and the queue NR's cut has hooked. */
	HMODULE pinned;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
			   (LPCWSTR)(void *)&opti, &pinned);
	read_settings(1);
	say("OptiScaler's plugin, process %lu, plugin API version %u\n", GetCurrentProcessId(), opti->version);
	int listed = 0;
	for (int i = 0; i < PROVIDERS; i++) {
		if (opti->RegisterProvider(plugin, providers[i].name, OptiProvider_Ffx, provider_function, &providers[i])) {
			say("%s is in OptiScaler's upscaler list\n", providers[i].name);
			listed++;
		} else {
			tell(OptiLog_Error, "OptiScaler refused the upscaler %s", providers[i].name);
		}
	}
	if (!listed) return false;
	if (!opti->RegisterTab(plugin, "NR", "DLSS 5 Neural Rendering on Intel Arc", draw_tab, NULL))
		tell(OptiLog_Warn, "OptiScaler refused the NR tab");
	return true;
}

/* NR's folder beside this file, named as it is: OptiScaler\plugins\dlss-nr\ for dlss-nr.asi. */
static int find_folder(HINSTANCE instance)
{
	wcscpy(plugins_folder, here);
	wchar_t self[MAX_PATH];
	DWORD length = GetModuleFileNameW(instance, self, MAX_PATH);
	wchar_t *dot = length && length < MAX_PATH ? wcsrchr(self, L'.') : NULL;
	if (!dot || dot < wcsrchr(self, L'\\')) return 0;
	dot[0] = L'\\';
	dot[1] = L'\0';
	wcscpy(here, self);
	_snwprintf(log_path, MAX_PATH + 16, L"%lsnr-xess.log", here);
	return 1;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
	if (reason == DLL_PROCESS_DETACH && !reserved) let_go_of_claim();
	if (reason != DLL_PROCESS_ATTACH) return TRUE;
	DisableThreadLibraryCalls(instance);
	return find_here(instance) && find_folder(instance);
}
