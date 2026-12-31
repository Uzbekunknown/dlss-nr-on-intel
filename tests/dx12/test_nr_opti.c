/* test_nr_opti.c — OptiScaler v10's part, played to the plugin this build made (dlss-nr.asi, from
 * src/dx12/nr_opti.c): the plugin loaded by its path from a plugins folder as OptiScaler loads it, its
 * OptiPluginInit handed a table of the plugin SDK's functions, its upscalers' functions fetched by name
 * through GetProc and called with OptiScaler's descriptions on a D3D12 list, and its tab drawn by
 * widgets that answer as a player would.
 *
 *   test_nr_opti.exe            beside dlss-nr.asi, test_ffx_original.dll and test_xess_original.dll, as
 *                               build_xess.bat leaves them. FSR and XeSS are these two stand-ins and the
 *                               daemon this program, answering on a pipe with every channel ANSWER
 *                               brighter: no weights and no network. 77 where there is no D3D12 device.
 *   test_nr_opti.exe real DIR [FRAMES]   DIR\OptiScaler as it stands beside a game, with AMD's
 *                               amd_fidelityfx_upscaler_dx12.dll and plugins\dlss-nr set up for a real
 *                               daemon: FRAMES of 1281x721 upscaled to 1920x1080 through "NR + FSR", the
 *                               render scale moved in the tab half way, the last one in real-output.ppm.
 *   test_nr_opti.exe xess DIR [FRAMES]   the same with Intel's libxess.dll and "NR + XeSS". Before that,
 *                               NR off, a moving picture goes through the plugin and through an XeSS
 *                               context of this program's, told what OptiScaler tells its own XeSS: the
 *                               two outputs must be the same bytes.
 *
 * OptiScaler detours the exports of its own FSR and XeSS to take a game's calls, so the one thing the
 * plugin must never do is call those modules: a dispatch would come back to it without end. The
 * stand-ins count their calls, module by module, and OptiScaler's must count none. */
#define _CRT_SECURE_NO_WARNINGS
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/ipc/nr_gpu_wire.h"
#include "optiscaler_plugin.h"
#include "test_ffx_original.h"
#include "test_xess_original.h"

static int failures;

static void check(int ok, const char *fmt, ...)
{
	char what[512];
	va_list args;
	va_start(args, fmt);
	vsnprintf(what, sizeof what, fmt, args);
	va_end(args);
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok) failures++;
}

/* ---- The FidelityFX API, as OptiScaler calls it (nr_ffx.c has the types' source) ---- */

typedef struct ffx_header {
	uint64_t type;
	struct ffx_header *next;
} ffx_header;
struct ffx_extent { uint32_t width, height; };
struct ffx_create_upscale {
	ffx_header header;
	uint32_t flags;
	struct ffx_extent max_render, max_upscale;
	void *message;
};
struct ffx_texture {
	void *resource;
	uint32_t type, format, width, height, depth, mips, flags, usage;
	uint32_t state;
};
struct ffx_dispatch_upscale {
	ffx_header header;
	void *list;
	struct ffx_texture colour, depth, motion, exposure, reactive, transparency, output;
	float jitter[2], motion_scale[2];
	struct ffx_extent render_size, upscale_size;
	bool sharpening;
	float sharpness, frame_time, pre_exposure;
	bool reset;
	float camera_near, camera_far, camera_fov, meters;
	uint32_t flags;
};
_Static_assert(sizeof(struct ffx_dispatch_upscale) == 432, "ffxDispatchDescUpscale is 432 bytes");
struct ffx_versions {
	ffx_header header;
	uint64_t create_type;
	void *device;
	uint64_t *count, *ids;
	const char **names;
};

static struct {
	uint32_t (*create)(void **context, ffx_header *desc, const void *memory);
	uint32_t (*destroy)(void **context, const void *memory);
	uint32_t (*configure)(void **context, const ffx_header *desc);
	uint32_t (*query)(void **context, ffx_header *desc);
	uint32_t (*dispatch)(void **context, const ffx_header *desc);
} ffx;

/* ---- OptiScaler's plugin API ---- */

/* The handle OptiScaler makes for a plugin, with what the plugin registered through it. */
struct OptiPlugin {
	int providers, tabs;
	struct { char name[64]; int kind; OptiGetProcFn function; void *user; } provider[4];
	char tab[64];
	OptiDrawTabFn draw;
	void *draw_user;
	char log[4096];
};

/* What the player does at the next drawing: a widget by its label, and what is done with it. */
enum { NOTHING, CLICK, DRAG, LET_GO, PICK };
static struct { int act; const char *label; float number; } player;
/* What that drawing showed: every text and label in a line of its own. */
static char shown[8192];
static char hints[4096];         /* ... and every tooltip */
static const char *last_slider;
static size_t widest;            /* the longest line of any tooltip so far */

static void show(const char *text)
{
	size_t at = strlen(shown);
	snprintf(shown + at, sizeof shown - at, "%s\n", text);
}

static int acts(int act, const char *label)
{
	return player.act == act && player.label && !strcmp(player.label, label);
}

static bool api_tab(OptiPlugin *p, const char *name, const char *description, OptiDrawTabFn draw, void *user)
{
	(void)description;
	p->tabs++;
	snprintf(p->tab, sizeof p->tab, "%s", name);
	p->draw = draw;
	p->draw_user = user;
	return true;
}

static void api_section(const char *title) { show(title); }
static void api_nothing(void) { }
static void api_disabled(bool disabled) { (void)disabled; }
static void api_tooltip(const char *text)
{
	size_t at = strlen(hints);
	for (const char *c = text; c && *c && at + 2 < sizeof hints; c++) hints[at++] = *c == '\n' ? ' ' : *c;
	hints[at] = '\n';
	hints[at + 1] = '\0';
	for (const char *line = text; line && *line;) {
		size_t length = strcspn(line, "\n");
		widest = length > widest ? length : widest;
		line += length + (line[length] == '\n');
	}
}
static bool api_let_go(void) { return last_slider && acts(LET_GO, last_slider); }
static void api_text(const char *text) { show(text); }
static void api_coloured(float r, float g, float b, float a, const char *text)
{
	(void)r; (void)g; (void)b; (void)a;
	show(text);
}
static bool api_button(const char *label) { show(label); return acts(CLICK, label); }
static bool api_checkbox(const char *label, bool *value)
{
	char line[128];
	snprintf(line, sizeof line, "%s = %s", label, *value ? "on" : "off");
	show(line);
	if (!acts(CLICK, label)) return false;
	*value = !*value;
	return true;
}
/* Dragged, a slider has the pointer's value every frame; let go, it keeps the one it had. */
static bool api_slider(const char *label, float *value, float low, float high, const char *format)
{
	(void)format;
	char line[128];
	snprintf(line, sizeof line, "%s = %.2f (%g-%g)", label, *value, low, high);
	show(line);
	last_slider = label;
	if (!acts(DRAG, label) || *value == player.number) return false;
	*value = player.number;
	return true;
}
static bool api_slider_int(const char *label, int32_t *value, int32_t low, int32_t high, const char *format)
{
	(void)value; (void)low; (void)high; (void)format;
	show(label);
	return false;
}
static bool api_combo(const char *label, int32_t *current, const char *const *items, int32_t count, const bool *off)
{
	(void)off;
	char line[128];
	snprintf(line, sizeof line, "%s = %s", label, *current >= 0 && *current < count ? items[*current] : "?");
	show(line);
	if (!acts(PICK, label) || *current == (int32_t)player.number) return false;
	*current = (int32_t)player.number;
	return true;
}
static bool api_input(const char *label, char *text, size_t size) { (void)text; (void)size; show(label); return false; }
static bool api_colour(const char *label, float *rgba, bool alpha) { (void)rgba; (void)alpha; show(label); return false; }
static bool api_open(void) { return true; }
static bool api_get_bool(OptiPlugin *p, const char *key, bool value) { (void)p; (void)key; return value; }
static int32_t api_get_int(OptiPlugin *p, const char *key, int32_t value) { (void)p; (void)key; return value; }
static float api_get_float(OptiPlugin *p, const char *key, float value) { (void)p; (void)key; return value; }
static bool api_get_string(OptiPlugin *p, const char *key, char *text, size_t size, const char *value)
{
	(void)p; (void)key;
	snprintf(text, size, "%s", value ? value : "");
	return false;
}
static void api_set_bool(OptiPlugin *p, const char *key, bool value) { (void)p; (void)key; (void)value; }
static void api_set_int(OptiPlugin *p, const char *key, int32_t value) { (void)p; (void)key; (void)value; }
static void api_set_float(OptiPlugin *p, const char *key, float value) { (void)p; (void)key; (void)value; }
static void api_set_string(OptiPlugin *p, const char *key, const char *value) { (void)p; (void)key; (void)value; }
static void api_reset(OptiPlugin *p, const char *key) { (void)p; (void)key; }
static bool api_save(OptiPlugin *p) { (void)p; return true; }
static void api_log(OptiPlugin *p, OptiLogLevel level, const char *text)
{
	size_t at = strlen(p->log);
	snprintf(p->log + at, sizeof p->log - at, "%d %s\n", (int)level, text);
}
static bool api_reinit(OptiPlugin *p) { (void)p; return true; }
static bool api_provider(OptiPlugin *p, const char *name, OptiProviderKind kind, OptiGetProcFn function, void *user)
{
	if (p->providers == 4) return false;
	snprintf(p->provider[p->providers].name, sizeof p->provider[0].name, "%s", name);
	p->provider[p->providers].kind = (int)kind;
	p->provider[p->providers].function = function;
	p->provider[p->providers++].user = user;
	return true;
}

static OptiPluginApi api = {
	.size = sizeof(OptiPluginApi), .version = OPTI_PLUGIN_API_VERSION, .RegisterTab = api_tab,
	.Section = api_section, .Separator = api_nothing, .SameLine = api_nothing, .Spacing = api_nothing,
	.Disabled = api_disabled, .ItemTooltip = api_tooltip, .ItemDeactivatedAfterEdit = api_let_go,
	.Text = api_text, .TextDisabled = api_text, .TextColored = api_coloured, .Button = api_button,
	.Checkbox = api_checkbox, .SliderFloat = api_slider, .SliderInt = api_slider_int, .Combo = api_combo,
	.InputText = api_input, .ColorEdit = api_colour, .IsMenuOpen = api_open, .GetBool = api_get_bool,
	.GetInt = api_get_int, .GetFloat = api_get_float, .GetString = api_get_string, .SetBool = api_set_bool,
	.SetInt = api_set_int, .SetFloat = api_set_float, .SetString = api_set_string, .ResetValue = api_reset,
	.SaveSettings = api_save, .Log = api_log, .ReInitUpscalers = api_reinit, .RegisterProvider = api_provider,
};

/* The tab drawn once, with the player doing `act` to `label`; what it showed is in `shown`. */
static void draw(OptiPlugin *p, int act, const char *label, float number)
{
	player.act = act;
	player.label = label;
	player.number = number;
	shown[0] = hints[0] = '\0';
	last_slider = NULL;
	p->draw(p->draw_user);
	player.act = NOTHING;
}

/* ---- Files ---- */

static wchar_t here[MAX_PATH];     /* this program's folder */

static wchar_t *under(const wchar_t *folder, const wchar_t *name, wchar_t out[MAX_PATH])
{
	_snwprintf(out, MAX_PATH, L"%ls\\%ls", folder, name);
	out[MAX_PATH - 1] = L'\0';
	return out;
}

static int put(const wchar_t *path, const char *text)
{
	FILE *file = _wfopen(path, L"wb");
	if (!file) return 0;
	size_t length = strlen(text), wrote = fwrite(text, 1, length, file);
	return !fclose(file) && wrote == length;
}

/* The file's text, "" when there is none. */
static const char *text_of(const wchar_t *path)
{
	static char text[65536];
	text[0] = '\0';
	FILE *file = _wfopen(path, L"rb");
	if (!file) return text;
	text[fread(text, 1, sizeof text - 1, file)] = '\0';
	fclose(file);
	return text;
}

static int exists(const wchar_t *path)
{
	return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

/* A plugins folder `name` beside this program as a game has it, name\OptiScaler\plugins, with this
 * build's plugin in it and nothing of an earlier run's; its path into `plugins`. */
static int lay_out(const wchar_t *name, wchar_t plugins[MAX_PATH])
{
	wchar_t path[MAX_PATH], from[MAX_PATH], to[MAX_PATH];
	const wchar_t *levels[] = { name, L"OptiScaler", L"plugins", L"dlss-nr" };
	wcscpy(path, here);
	for (int i = 0; i < 4; i++) {
		size_t at = wcslen(path);
		_snwprintf(path + at, MAX_PATH - at, L"\\%ls", levels[i]);
		CreateDirectoryW(path, NULL);
		if (i == 2) wcscpy(plugins, path);
	}
	static const wchar_t *const old[] = { L"nr-xess.log", L"nr-xess.txt", L"nr-env.txt", L"nr_settings.json",
		L"nr_settings.json.live", L"nr_trigger", L"amd_fidelityfx_upscaler_dx12_nr_orig.dll",
		L"libxess_nr_orig.dll" };
	for (int i = 0; i < (int)(sizeof old / sizeof old[0]); i++) DeleteFileW(under(path, old[i], to));
	return CopyFileW(under(here, L"dlss-nr.asi", from), under(plugins, L"dlss-nr.asi", to), FALSE);
}

static PFN_OptiPluginInit load(const wchar_t *plugins)
{
	wchar_t path[MAX_PATH];
	HMODULE module = LoadLibraryExW(under(plugins, L"dlss-nr.asi", path), NULL, 0);
	if (!module) printf("     dlss-nr.asi does not load (error %lu)\n", GetLastError());
	return module ? (PFN_OptiPluginInit)(void *)GetProcAddress(module, OPTI_PLUGIN_INIT_NAME) : NULL;
}

static int claimed(void)
{
	wchar_t name[64];
	_snwprintf(name, 64, L"Local\\dlss-nr-d3d12-proxy-%lu", GetCurrentProcessId());
	HANDLE mutex = OpenMutexW(SYNCHRONIZE, FALSE, name);
	if (mutex) CloseHandle(mutex);
	return mutex != NULL;
}

/* A function of the upscaler `upscaler`, as OptiScaler asks for it. */
static void *function(OptiPlugin *p, const char *upscaler, const char *name)
{
	for (int i = 0; i < p->providers; i++)
		if (!strcmp(p->provider[i].name, upscaler) && p->provider[i].kind == OptiProvider_Ffx)
			return p->provider[i].function(p->provider[i].user, name);
	return NULL;
}

/* The upscaler picked in OptiScaler's list: its five functions into `ffx`. */
static int pick(OptiPlugin *p, const char *upscaler)
{
	ffx.create = (uint32_t (*)(void **, ffx_header *, const void *))function(p, upscaler, "ffxCreateContext");
	ffx.destroy = (uint32_t (*)(void **, const void *))function(p, upscaler, "ffxDestroyContext");
	ffx.configure = (uint32_t (*)(void **, const ffx_header *))function(p, upscaler, "ffxConfigure");
	ffx.query = (uint32_t (*)(void **, ffx_header *))function(p, upscaler, "ffxQuery");
	ffx.dispatch = (uint32_t (*)(void **, const ffx_header *))function(p, upscaler, "ffxDispatch");
	return ffx.create && ffx.destroy && ffx.configure && ffx.query && ffx.dispatch;
}

/* ---- The game's side of D3D12 ---- */

struct lane {
	ID3D12CommandQueue *queue;
	ID3D12CommandAllocator *allocator;
	ID3D12GraphicsCommandList *list;
	ID3D12Fence *fence;
	UINT64 value;
	HANDLE event;
};
static ID3D12Device *device;
static struct lane game;

static int open_lane(struct lane *l)
{
	D3D12_COMMAND_QUEUE_DESC desc = { .Type = D3D12_COMMAND_LIST_TYPE_DIRECT };
	l->event = CreateEventW(NULL, FALSE, FALSE, NULL);
	return SUCCEEDED(ID3D12Device_CreateCommandQueue(device, &desc, &IID_ID3D12CommandQueue, (void **)&l->queue))
		&& SUCCEEDED(ID3D12Device_CreateCommandAllocator(device, desc.Type, &IID_ID3D12CommandAllocator,
								 (void **)&l->allocator))
		&& SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, desc.Type, l->allocator, NULL,
							    &IID_ID3D12GraphicsCommandList, (void **)&l->list))
		&& SUCCEEDED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
						      (void **)&l->fence)) && l->event;
}

static int submit(struct lane *l)
{
	ID3D12GraphicsCommandList_Close(l->list);
	ID3D12CommandList *lists[] = { (ID3D12CommandList *)l->list };
	ID3D12CommandQueue_ExecuteCommandLists(l->queue, 1, lists);
	ID3D12CommandQueue_Signal(l->queue, l->fence, ++l->value);
	ID3D12Fence_SetEventOnCompletion(l->fence, l->value, l->event);
	if (WaitForSingleObject(l->event, 20000) != WAIT_OBJECT_0) {
		printf("FAIL the GPU did not finish (device removed: 0x%lx)\n",
		       (unsigned long)ID3D12Device_GetDeviceRemovedReason(device));
		failures++;
		return 0;
	}
	ID3D12CommandAllocator_Reset(l->allocator);
	ID3D12GraphicsCommandList_Reset(l->list, l->allocator, NULL);
	return 1;
}

static ID3D12Resource *buffer(D3D12_HEAP_TYPE type, UINT64 bytes)
{
	D3D12_HEAP_PROPERTIES heap = { .Type = type };
	D3D12_RESOURCE_DESC desc = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1,
		.DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = { 1, 0 }, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
	ID3D12Resource *made = NULL;
	ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
		type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
		NULL, &IID_ID3D12Resource, (void **)&made);
	return made;
}

/* A texture with a buffer to fill or read it by, resting in `state`. */
struct picture {
	ID3D12Resource *texture, *buffer;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT rows;
	D3D12_RESOURCE_STATES state;
	uint32_t width, height, texel, format;      /* `format` in the FidelityFX API's numbers */
	uint8_t *mapped;
};

static struct picture picture(uint32_t width, uint32_t height, DXGI_FORMAT format, uint32_t texel, uint32_t ffx_format,
			      D3D12_RESOURCE_STATES state)
{
	struct picture p = { .state = state, .width = width, .height = height, .texel = texel, .format = ffx_format };
	D3D12_RESOURCE_DESC desc = { .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height,
		.DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = { 1, 0 },
		.Flags = state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
			 : D3D12_RESOURCE_FLAG_NONE };
	D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };
	ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL,
					     &IID_ID3D12Resource, (void **)&p.texture);
	UINT64 bytes;
	ID3D12Device_GetCopyableFootprints(device, &desc, 0, 1, 0, &p.rows, NULL, NULL, &bytes);
	p.buffer = buffer(D3D12_HEAP_TYPE_UPLOAD, bytes);
	if (p.buffer) ID3D12Resource_Map(p.buffer, 0, NULL, (void **)&p.mapped);
	return p;
}

static void barrier(ID3D12GraphicsCommandList *list, ID3D12Resource *resource, D3D12_RESOURCE_STATES from,
		    D3D12_RESOURCE_STATES to)
{
	D3D12_RESOURCE_BARRIER b = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
		.Transition = { .pResource = resource, .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				.StateBefore = from, .StateAfter = to } };
	ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
}

/* The buffer's pixels into the texture, or the texture's into `read`. */
static void move(ID3D12GraphicsCommandList *list, const struct picture *p, ID3D12Resource *read)
{
	D3D12_TEXTURE_COPY_LOCATION texture = { .pResource = p->texture, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	D3D12_TEXTURE_COPY_LOCATION rows = { .pResource = read ? read : p->buffer,
		.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = p->rows };
	const D3D12_RESOURCE_STATES busy = read ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
	barrier(list, p->texture, p->state, busy);
	ID3D12GraphicsCommandList_CopyTextureRegion(list, read ? &rows : &texture, 0, 0, 0, read ? &texture : &rows, NULL);
	barrier(list, p->texture, busy, p->state);
}

static uint16_t to_half(float v)     /* 0 and the normal numbers, which are all this uses */
{
	union { float f; uint32_t u; } in = { v };
	int exponent = (int)(in.u >> 23 & 255) - 112;
	return (uint16_t)((in.u >> 16 & 0x8000) | (exponent <= 0 ? 0 : (uint32_t)exponent << 10 | (in.u >> 13 & 1023)));
}

static float from_half(uint16_t h)
{
	int exponent = h >> 10 & 31;
	float value = exponent ? ldexpf(1.0f + (h & 1023) / 1024.0f, exponent - 15) : ldexpf((h & 1023) / 1024.0f, -14);
	return h & 0x8000 ? -value : value;
}

static struct ffx_texture described(const struct picture *p)
{
	return (struct ffx_texture){ p->texture, 2, p->format, p->width, p->height, 1, 1, 0,
		p->state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ? 2u : 0u,
		p->state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ? 1u << 1 : 1u << 2 };
}

/* ---- The daemon's side: protocol 3 on a pipe of this process's ---- */

#define ANSWER 40                   /* levels each channel of the answer is above the frame */
#define NETWORK_US 5000u

/* What the plugin shares, by its handle. The daemon of a game opens the handle in a process and an API
 * of its own; opened here, in the process that made it, a buffer is another mapping of the memory, and
 * on Xe2 (Windows, 32.0.101.9261) one with other compression: what is copied into it reads back as
 * noise through the plugin's. So the handles are noted as the plugin makes them, and the buffer itself
 * is used. */
static struct { HANDLE handle; ID3D12DeviceChild *object; } shares[64];
static unsigned shared;
static HRESULT (STDMETHODCALLTYPE *share)(ID3D12Device *, ID3D12DeviceChild *, const SECURITY_ATTRIBUTES *, DWORD,
					  LPCWSTR, HANDLE *);

static HRESULT STDMETHODCALLTYPE share_noted(ID3D12Device *self, ID3D12DeviceChild *object,
					     const SECURITY_ATTRIBUTES *security, DWORD access, LPCWSTR name, HANDLE *handle)
{
	HRESULT hr = share(self, object, security, access, name, handle);
	if (SUCCEEDED(hr)) {
		shares[shared % 64].handle = *handle;
		shares[shared++ % 64].object = object;
	}
	return hr;
}

static int note_shares(void)
{
	void **slot = (void **)(void *)&((ID3D12DeviceVtbl *)device->lpVtbl)->CreateSharedHandle;
	DWORD was;
	if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &was)) return 0;
	share = device->lpVtbl->CreateSharedHandle;
	*slot = (void *)share_noted;
	return VirtualProtect(slot, sizeof *slot, was, &was);
}

/* The newest object shared under `handle`, whose number may have been another's before, held. */
static void *shared_as(uint64_t handle)
{
	for (unsigned i = shared; i-- > 0 && shared - i <= 64;)
		if (shares[i % 64].handle == (HANDLE)(uintptr_t)handle) {
			ID3D12DeviceChild_AddRef(shares[i % 64].object);
			return shares[i % 64].object;
		}
	return NULL;
}

static struct {
	char name[64];
	HANDLE pipe;
	struct lane lane;
	ID3D12Resource *input, *output, *readback, *upload;
	ID3D12Fence *fence;
	uint64_t session, bytes;
	volatile LONG hellos, frames, width, height, lost;
} daemon;

static int serve_hello(const struct nr_gpu_packet *p)
{
	daemon.session = 0;
	if (daemon.input) ID3D12Resource_Release(daemon.input);
	if (daemon.output) ID3D12Resource_Release(daemon.output);
	if (daemon.fence) ID3D12Fence_Release(daemon.fence);
	if (daemon.readback) ID3D12Resource_Release(daemon.readback);
	if (daemon.upload) ID3D12Resource_Release(daemon.upload);
	daemon.input = shared_as(p->input_memory);
	daemon.output = shared_as(p->output_memory);
	daemon.fence = shared_as(p->ready_sem);
	daemon.readback = buffer(D3D12_HEAP_TYPE_READBACK, p->bytes);
	daemon.upload = buffer(D3D12_HEAP_TYPE_UPLOAD, p->bytes + sizeof(struct nr_gpu_stamp));
	if (p->version != NR_GPU_D3D12_VERSION || !daemon.input || !daemon.output || !daemon.fence || !daemon.readback
	    || !daemon.upload)
		return 0;
	daemon.session = p->session;
	daemon.bytes = p->bytes;
	daemon.width = (LONG)p->width;
	daemon.height = (LONG)p->height;
	InterlockedIncrement(&daemon.hellos);
	return 1;
}

/* A frame: read back once the game's queue has written it, answered, and V + 1 signalled. */
static int serve_frame(const struct nr_gpu_packet *p)
{
	const uint64_t v = p->done_sem;
	struct lane *l = &daemon.lane;
	if (p->session != daemon.session) return 0;
	ID3D12Fence_SetEventOnCompletion(daemon.fence, v, l->event);
	if (WaitForSingleObject(l->event, 10000) != WAIT_OBJECT_0) return 0;
	ID3D12GraphicsCommandList_CopyBufferRegion(l->list, daemon.readback, 0, daemon.input, 0, daemon.bytes);
	if (!submit(l)) return 0;
	uint8_t *given, *answer;
	ID3D12Resource_Map(daemon.readback, 0, NULL, (void **)&given);
	ID3D12Resource_Map(daemon.upload, 0, NULL, (void **)&answer);
	for (uint64_t i = 0; i < daemon.bytes; i++)
		answer[i] = i % 4 == 3 ? given[i] : (uint8_t)(given[i] + ANSWER > 255 ? 255 : given[i] + ANSWER);
	struct nr_gpu_stamp stamp = { NR_GPU_STAMP_MAGIC, (uint32_t)v, (uint32_t)(v >> 32), 0 };
	memcpy(answer + daemon.bytes, &stamp, sizeof stamp);
	ID3D12Resource_Unmap(daemon.upload, 0, NULL);
	ID3D12Resource_Unmap(daemon.readback, 0, NULL);
	ID3D12GraphicsCommandList_CopyBufferRegion(l->list, daemon.output, 0, daemon.upload, 0,
						   daemon.bytes + sizeof stamp);
	if (!submit(l)) return 0;
	ID3D12CommandQueue_Signal(l->queue, daemon.fence, v + 1);
	InterlockedIncrement(&daemon.frames);
	return 1;
}

static DWORD WINAPI serve(LPVOID unused)
{
	(void)unused;
	for (;;) {
		if (!ConnectNamedPipe(daemon.pipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) return 0;
		struct { struct nr_gpu_header header; struct nr_gpu_packet packet; } asked;
		DWORD got = 0, more;
		while (got < sizeof asked && ReadFile(daemon.pipe, (char *)&asked + got, sizeof asked - got, &more, NULL) && more)
			got += more;
		if (got == sizeof asked) {
			const struct nr_gpu_packet *p = &asked.packet;
			int hello = p->action == NR_GPU_HELLO, frame = p->action == NR_GPU_FRAME;
			int done = hello ? serve_hello(p) : frame ? serve_frame(p) : 1;
			if (!done) InterlockedIncrement(&daemon.lost);
			struct nr_gpu_reply reply = { done ? NR_GPU_SUCCESS : NR_GPU_FAILURE,
				hello ? GetCurrentProcessId() : frame ? NETWORK_US : 0, (uint32_t)p->session,
				(uint32_t)(p->session >> 32) };
			WriteFile(daemon.pipe, &reply, sizeof reply, &more, NULL);
			FlushFileBuffers(daemon.pipe);
		}
		DisconnectNamedPipe(daemon.pipe);
	}
}

static int start_daemon(void)
{
	snprintf(daemon.name, sizeof daemon.name, "\\\\.\\pipe\\nr-opti-test-%lu", GetCurrentProcessId());
	daemon.pipe = CreateNamedPipeA(daemon.name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, NULL);
	if (daemon.pipe == INVALID_HANDLE_VALUE || !open_lane(&daemon.lane) || !note_shares()) return 0;
	HANDLE thread = CreateThread(NULL, 0, serve, NULL, 0, NULL);
	if (thread) CloseHandle(thread);
	return thread != NULL;
}

/* ---- The two runs ---- */

#define HDR 1u
#define OUTPUT_VECTORS 2u
#define JITTERED_VECTORS 4u
#define INVERTED_DEPTH 8u
#define AUTO_EXPOSURE 32u

/* OptiScaler's chain for a context: the upscaler's description first, the DX12 backend's, and the
 * version it picked, the first listed. The versions' names go to `names`. */
static void *make_context(struct ffx_extent render, struct ffx_extent output, uint32_t flags, char *names, size_t size)
{
	uint64_t count = 0, ids[16] = { 0 };
	const char *named[16] = { NULL };
	struct ffx_versions versions = { { 4u, NULL }, 0x00010000u, device, &count, NULL, NULL };
	if (ffx.query(NULL, &versions.header) || !count || count > 16) return NULL;
	versions.ids = ids;
	versions.names = named;
	if (ffx.query(NULL, &versions.header)) return NULL;
	names[0] = '\0';
	for (uint64_t i = 0; i < count; i++) {
		size_t at = strlen(names);
		snprintf(names + at, size - at, "%s%s", i ? ", " : "", named[i] ? named[i] : "?");
	}
	struct { ffx_header header; uint64_t id; } version = { { 5u, NULL }, ids[0] };
	struct { ffx_header header; void *device; } backend = { { 2u, &version.header }, device };
	struct ffx_create_upscale upscale = { { 0x00010000u, &backend.header }, flags, render, output, NULL };
	void *context = NULL;
	return ffx.create(&context, &upscale.header, NULL) ? NULL : context;
}

/* What a frame has beside its colour, depth, vectors and output. */
static struct {
	const struct picture *exposure, *mask;
	float jitter[2], motion_scale[2], pre_exposure, sharpness;
	bool reset;
} also = { NULL, NULL, { 0, 0 }, { 1, 1 }, 1, 0, false };

/* A frame as OptiScaler has one upscaled, on the game's list: the pictures' buffers into them, and the
 * dispatch, whose result this is. */
static uint32_t dispatch(void **context, const struct picture *in, int inputs, const struct picture *output,
			 int fill_output, float ms)
{
	for (int i = 0; i < inputs; i++) move(game.list, &in[i], NULL);
	if (fill_output) move(game.list, output, NULL);
	struct ffx_dispatch_upscale d = { .header = { 0x00010001u, NULL }, .list = game.list,
		.colour = described(&in[0]), .output = described(output), .jitter = { also.jitter[0], also.jitter[1] },
		.motion_scale = { also.motion_scale[0], also.motion_scale[1] },
		.render_size = { in[0].width, in[0].height }, .upscale_size = { output->width, output->height },
		.sharpening = also.sharpness > 0, .sharpness = also.sharpness, .frame_time = ms,
		.pre_exposure = also.pre_exposure, .reset = also.reset, .camera_near = 0.1f, .camera_far = 1000,
		.camera_fov = 1 };
	if (inputs > 1) {
		d.depth = described(&in[1]);
		d.motion = described(&in[2]);
	}
	if (also.exposure) {
		move(game.list, also.exposure, NULL);
		d.exposure = described(also.exposure);
	}
	if (also.mask) {
		move(game.list, also.mask, NULL);
		d.reactive = described(also.mask);
	}
	return ffx.dispatch(context, &d.header);
}

/* ... and the output read back into `read`. */
static int frame(void **context, const struct picture *in, int inputs, const struct picture *output, int fill_output,
		 ID3D12Resource *read, float ms)
{
	uint32_t result = dispatch(context, in, inputs, output, fill_output, ms);
	move(game.list, output, read);
	return submit(&game) && result == 0;
}

/* The red of the output's middle pixel as `read` has it. */
static float red_of(ID3D12Resource *read, const struct picture *p, uint32_t x, uint32_t y)
{
	uint8_t *rows;
	if (FAILED(ID3D12Resource_Map(read, 0, NULL, (void **)&rows))) return -1;
	uint16_t half;
	memcpy(&half, rows + (size_t)y * p->rows.Footprint.RowPitch + (size_t)x * p->texel, 2);
	ID3D12Resource_Unmap(read, 0, NULL);
	return from_half(half);
}

static double linear_of(double level) { double s = level / 255; return s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4); }

static OptiPlugin alone, second, plugin;

/* A plugin with neither upscaler to be had: OptiScaler gets no function, and its log and the tab say
 * why. Before anything else, since later the stand-ins are in the process under the real names. */
static void run_alone(void)
{
	wchar_t plugins[MAX_PATH], path[MAX_PATH];
	PFN_OptiPluginInit init = lay_out(L"optiscaler-plugin-alone", plugins) ? load(plugins) : NULL;
	check(init && init(&api, &alone) && alone.providers == 2 && !function(&alone, "NR + FSR", "ffxCreateContext")
	      && !function(&alone, "NR + FSR", "ffxQuery") && !function(&alone, "NR + XeSS", "ffxCreateContext"),
	      "with no FSR and no XeSS in OptiScaler's folder the upscalers have no functions, and OptiScaler falls back");
	if (!init) return;
	draw(&alone, NOTHING, NULL, 0);
	check(strstr(alone.log, "NR + FSR cannot be used: OptiScaler's amd_fidelityfx_upscaler_dx12.dll is not in its folder")
	      && strstr(alone.log, "NR + XeSS cannot be used: OptiScaler's libxess.dll is not in its folder")
	      && strstr(shown, "NR is not set up here"), "and OptiScaler's log says which file is missing");
	check(strstr(text_of(under(plugins, L"dlss-nr\\nr-xess.log", path)), "NR + FSR cannot be used") && !claimed(),
	      "NR's log too, and the process is left to another of NR's DLLs");
}

/* Dispatches until the daemon has answered `frames` more; how many of the frames went whole. */
static int run_frames(void **context, const struct picture *in, int inputs, const struct picture *output,
		      ID3D12Resource *read, int frames)
{
	LONG until = daemon.frames + frames;
	int whole = 0;
	for (int i = 0; i < 1500 && daemon.frames < until; i++) {
		LONG before = daemon.frames;
		if (!frame(context, in, inputs, output, 1, read, 16)) return -1;
		if (daemon.frames == before) {
			whole++;
			Sleep(2);
		}
	}
	return daemon.frames >= until ? whole : -1;
}

/* "NR + XeSS" after that, over a stand-in for OptiScaler's libxess.dll: what XeSS is handed for what
 * OptiScaler hands a FidelityFX upscaler, and NR's answer on its output. `flat` and `output` hold 0.25
 * all over, as they did for FSR, and the daemon and the settings are the ones FSR left. */
static void run_stand_in_xess(const wchar_t *plugins, const wchar_t *folder, const wchar_t *trigger,
			      const struct picture *flat, const struct picture *output, ID3D12Resource *read)
{
	wchar_t own[MAX_PATH], copy[MAX_PATH], path[MAX_PATH];
	char names[64];
	under(plugins, L"..\\libxess.dll", own);
	under(folder, L"libxess_nr_orig.dll", copy);
	CopyFileW(under(here, L"test_xess_original.dll", path), own, FALSE);
	HMODULE optis = LoadLibraryExW(own, NULL, 0);
	test_xess_seen_fn optis_seen = optis ? (test_xess_seen_fn)(void *)GetProcAddress(optis, "test_xess_original_seen") : NULL;
	int fresh = !exists(copy), picked = pick(&plugin, "NR + XeSS");
	HMODULE copied = GetModuleHandleW(L"libxess_nr_orig.dll");
	test_xess_seen_fn seen = copied ? (test_xess_seen_fn)(void *)GetProcAddress(copied, "test_xess_original_seen") : NULL;
	test_xess_fail_fn fail = copied ? (test_xess_fail_fn)(void *)GetProcAddress(copied, "test_xess_original_fail") : NULL;
	check(optis_seen && picked && seen && fail && fresh && copied != optis, "\"NR + XeSS\" picked: XeSS is a copy of "
	      "OptiScaler's, made now");
	if (!optis_seen || !picked || !seen || !fail || copied == optis) return;

	/* a game's frame with everything OptiScaler can hand over */
	const uint32_t width = flat->width, height = flat->height;
	const struct ffx_extent size = { width, height }, twice = { width * 2, height * 2 };
	const D3D12_RESOURCE_STATES reads = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	struct picture in[3] = { *flat, picture(width, height, DXGI_FORMAT_R32_FLOAT, 4, 28, reads),
				 picture(width, height, DXGI_FORMAT_R16G16_FLOAT, 4, 18, reads) };
	struct picture exposure = picture(1, 1, DXGI_FORMAT_R32_FLOAT, 4, 28, reads);
	struct picture mask = picture(width, height, DXGI_FORMAT_R8_UNORM, 1, 25, reads);
	void *context = make_context(size, size, HDR | INVERTED_DEPTH, names, sizeof names);
	const struct test_xess_seen *x = seen();
	check(context && !strcmp(names, TEST_XESS_VERSION_NAME) && x->device == device && x->create == 1 && x->init == 1
	      && x->last_init.width == width && x->last_init.height == height && x->last_init.flags == (2 | 4 | 8),
	      "the one version is XeSS's (%s), and a context is XeSS's, made for %ux%u with flags 0x%x", names,
	      x->last_init.width, x->last_init.height, x->last_init.flags);
	*(float *)exposure.mapped = 0.5f;
	also.exposure = &exposure;
	also.mask = &mask;
	also.jitter[0] = 0.25f;
	also.jitter[1] = -0.125f;
	also.motion_scale[0] = (float)width;
	also.motion_scale[1] = (float)height;
	also.pre_exposure = 0.25f;
	also.sharpness = 0.2f;
	also.reset = true;
	int sent = frame(&context, in, 3, output, 1, read, 16);
	check(sent && x->last.colour == in[0].texture && x->last.depth == in[1].texture && x->last.velocity == in[2].texture
	      && x->last.output == output->texture && x->last.exposure == exposure.texture && x->last.mask == mask.texture
	      && x->last.width == width && x->last.height == height && x->last.reset == 1,
	      "a frame's pictures, sizes and reset are XeSS's");
	check(x->last.jitter[0] == 0.25f && x->last.jitter[1] == -0.125f && x->velocity[0] == (float)width
	      && x->velocity[1] == (float)height && x->multiplier == 4 && x->last.exposure_scale == 1,
	      "so are the jitter and the vectors' scale; a pre-exposure of 0.25 is an exposure multiplier of %g", x->multiplier);
	also.reset = false;

	/* NR is shown the light at the exposure texture over the pre-exposure, 2 here, and both are of
	 * one frame: when the game doubles the two together, nothing changes for NR */
	double level = floor(255 * (1.055 * pow(0.5, 1 / 2.4) - 0.055) + 0.5);
	const double exposed = 0.25 + (linear_of(level + ANSWER) - linear_of(level)) / 2;
	int whole = run_frames(&context, in, 3, output, read, 5), more = run_frames(&context, in, 3, output, read, 10);
	float middle = red_of(read, output, width / 2, height / 2);
	check(whole >= 0 && more == 0 && fabs(middle - exposed) < 0.01, "NR answers every frame on XeSS's output, at the "
	      "game's exposure: %.3f, %.3f expected", middle, exposed);
	*(float *)exposure.mapped = 1;
	also.pre_exposure = 0.5f;
	LONG answered = daemon.frames;
	sent = frame(&context, in, 3, output, 1, read, 16);
	float next = red_of(read, output, width / 2, height / 2);
	check(sent && daemon.frames == answered + 1 && x->multiplier == 2 && fabs(next - middle) < 0.002, "the game's exposure "
	      "and pre-exposure doubled: XeSS's multiplier is %g, and NR's picture the same in that very frame (%.3f)",
	      x->multiplier, next);

	/* another scene: the exposure is the new one's two frames before the pre-exposure is */
	int steady = 1;
	for (int i = 0; i < 6; i++) {
		static const float pre[6] = { 0.5f, 0.5f, 0.0005f, 0.0005f, 0.0005f, 0.0005f };
		*(float *)exposure.mapped = 0.001f;
		also.pre_exposure = pre[i];
		answered = daemon.frames;
		sent = frame(&context, in, 3, output, 1, read, 16);
		next = red_of(read, output, width / 2, height / 2);
		steady &= sent && daemon.frames == answered + 1 && fabs(next - middle) < 0.002
			&& fabs(x->multiplier * pre[i] - 1) < 1e-4;
	}
	check(steady, "at a change of scene the two are apart by 1000 for two frames: XeSS is told so, and NR's picture stays "
	      "(%.3f)", next);
	*(float *)exposure.mapped = 1;
	also.pre_exposure = 0.5f;

	/* the tab, with XeSS under NR */
	Sleep(1050);
	frame(&context, in, 3, output, 1, read, 16);
	draw(&plugin, NOTHING, NULL, 0);
	check(strstr(shown, "On: ") && strstr(shown, "XeSS does not sharpen") && strstr(hints, "on XeSS's picture")
	      && !strstr(hints, "FSR"), "the tab speaks of XeSS, and of the sharpening it has not got");
	draw(&plugin, CLICK, "Enabled", 0);
	also.sharpness = 0;
	answered = daemon.frames;
	frame(&context, in, 3, output, 1, read, 16);
	middle = red_of(read, output, width / 2, height / 2);
	draw(&plugin, NOTHING, NULL, 0);
	check(!exists(trigger) && daemon.frames == answered && fabs(middle - 0.25f) < 0.001
	      && strstr(shown, "Off: the game gets XeSS's picture") && !strstr(shown, "does not sharpen"),
	      "Enabled off: XeSS's output as it is (%.3f), and nothing on sharpening when none is asked for", middle);

	/* a frame with no mask gets one that says nothing */
	also.mask = NULL;
	ID3D12Resource *back = buffer(D3D12_HEAP_TYPE_READBACK, (UINT64)mask.rows.Footprint.RowPitch * height);
	frame(&context, in, 3, output, 1, read, 16);
	struct picture none = mask;
	none.texture = x->last.mask;
	size_t marked = 0;
	uint8_t *rows = NULL;
	if (none.texture && none.texture != mask.texture) {
		move(game.list, &none, back);
		if (submit(&game) && SUCCEEDED(ID3D12Resource_Map(back, 0, NULL, (void **)&rows)))
			for (size_t i = 0; i < (size_t)mask.rows.Footprint.RowPitch * height; i++)
				marked += i % mask.rows.Footprint.RowPitch < width && rows[i];
	}
	check(rows && !marked && x->of_context.flags == (2 | 4 | 8), "a frame without a mask gets one of zeros, with no new "
	      "context for it");

	/* what XeSS settles at init, changed: another output size, no exposure texture */
	int made = x->create;
	struct picture part = *output;
	part.width = width / 2;
	part.height = height / 2;
	frame(&context, in, 3, &part, 1, read, 16);
	int resized = x->create == made + 1 && x->of_context.width == width / 2 && x->of_context.height == height / 2;
	also.exposure = NULL;
	frame(&context, in, 3, &part, 1, read, 16);
	check(resized && x->create == made + 2 && x->of_context.flags == (2 | 8) && !x->last.exposure && x->multiplier == 1
	      && x->last.exposure_scale == 2, "another output size and an exposure texture that stops coming are a new context "
	      "of XeSS's each; without the texture 1 over the pre-exposure is its exposure (%g)", x->last.exposure_scale);
	for (int i = 0; i < 12; i++) frame(&context, in, 3, &part, 1, read, 16);
	check(x->live == 1 && x->destroy == 2, "and the ones before are destroyed some frames later");
	uint32_t gone = ffx.destroy(&context, NULL);
	draw(&plugin, NOTHING, NULL, 0);
	check(!gone && !context && !x->live && strstr(shown, "Not in use."), "the context given back is XeSS's too, and the tab "
	      "says NR is not in use");

	/* the exposure left to XeSS: NR measures the light first, which is a picture's at exposure 1 */
	draw(&plugin, CLICK, "Enabled", 0);
	context = make_context(size, size, HDR | INVERTED_DEPTH | AUTO_EXPOSURE, names, sizeof names);
	also.exposure = &exposure;
	also.pre_exposure = 0.25f;
	answered = daemon.frames;
	sent = context && frame(&context, in, 3, output, 1, read, 16);
	int measured = sent && daemon.frames == answered;
	whole = run_frames(&context, in, 3, output, read, 5);
	middle = red_of(read, output, width / 2, height / 2);
	level = floor(255 * (1.055 * pow(0.25, 1 / 2.4) - 0.055) + 0.5);
	const double brighter = 0.25 + linear_of(level + ANSWER) - linear_of(level);
	check(sent && x->of_context.flags == (2 | 8 | 256) && !x->last.exposure && x->multiplier == 1
	      && x->last.exposure_scale == 1, "auto-exposure is XeSS's own, with no texture and no multiplier");
	check(measured && whole >= 0 && fabs(middle - brighter) < 0.01, "NR waits for a first look at the light, and takes "
	      "it as it is: %.3f, %.3f expected", middle, brighter);
	ffx.destroy(&context, NULL);

	/* the flags no frame here has */
	context = make_context(size, size, OUTPUT_VECTORS | JITTERED_VECTORS, names, sizeof names);
	check(context && x->last_init.flags == (1 | 4 | 8 | 64 | 128), "vectors at the output's resolution, jitter in them and a "
	      "colour of low range are XeSS's flags for them (0x%x)", x->last_init.flags);
	ffx.destroy(&context, NULL);

	/* what XeSS refuses */
	void *refused = make_context(twice, size, HDR, names, sizeof names);
	made = x->create;
	fail(-1000, 0);
	void *failed = make_context(size, size, HDR, names, sizeof names);
	fail(0, 0);
	check(!refused && !failed && x->create == made + 1 && !x->live
	      && strstr(plugin.log, "XeSS " TEST_XESS_VERSION_NAME " makes no context for a 640x360 output (-1000)"),
	      "no context for a render larger than the output, nor where XeSS makes none, which OptiScaler's log has");
	context = make_context(size, size, HDR, names, sizeof names);
	fail(0, -4);
	answered = daemon.frames;
	int bad = !frame(&context, in, 3, output, 1, read, 16) && !frame(&context, in, 3, output, 1, read, 16);
	fail(0, 0);
	check(bad && daemon.frames == answered && frame(&context, in, 3, output, 1, read, 16), "a frame XeSS refuses is "
	      "refused, and NR leaves it alone");
	ffx.destroy(&context, NULL);

	/* from one to the other and back, as a player goes through OptiScaler's list */
	also.exposure = NULL;
	also.pre_exposure = 1;
	int turns = 0;
	for (int i = 0; i < 6; i++) {
		context = pick(&plugin, i & 1 ? "NR + XeSS" : "NR + FSR") ? make_context(size, size, HDR, names, sizeof names) : NULL;
		whole = context ? run_frames(&context, in, 3, output, read, 8) : -1;
		middle = red_of(read, output, width / 2, height / 2);
		turns += whole >= 0 && fabs(middle - brighter) < 0.01 && !ffx.destroy(&context, NULL);
	}
	check(turns == 6 && !x->live && !x->stray, "from FSR to XeSS and back three times: NR answers on each, and every "
	      "context is given back");
	check(!optis_seen()->version && !optis_seen()->create && !optis_seen()->execute,
	      "OptiScaler's own XeSS module was never called; the copy took %d frames", x->execute);

	/* and the plugin that stands aside has XeSS without NR: here the libxess that NR's XeSS proxy, had it
	 * been set up in OptiScaler's folder before the plugin, would stand in front of */
	answered = daemon.frames;
	wchar_t behind[MAX_PATH], other_log[MAX_PATH];
	CopyFileW(own, under(plugins, L"..\\libxess_nr_orig.dll", behind), FALSE);
	context = pick(&second, "NR + XeSS") ? make_context(size, size, HDR, names, sizeof names) : NULL;
	DeleteFileW(behind);
	const char *said = text_of(under(here, L"optiscaler-plugin-second\\OptiScaler\\plugins\\dlss-nr\\nr-xess.log", other_log));
	check(strstr(said, "a copy of ") && strstr(strstr(said, "a copy of "), "optiscaler-plugin\\OptiScaler\\libxess_nr_orig.dll"),
	      "where NR's XeSS proxy stands in OptiScaler's folder, XeSS is a copy of the one behind it");
	sent = context && frame(&context, in, 3, output, 1, read, 16);
	middle = red_of(read, output, width / 2, height / 2);
	draw(&second, NOTHING, NULL, 0);
	check(sent && daemon.frames == answered && fabs(middle - 0.25f) < 0.001 && strstr(shown, "this one is XeSS alone"),
	      "another of NR's DLLs in the process: XeSS alone too");
	if (context) ffx.destroy(&context, NULL);
	also.motion_scale[0] = also.motion_scale[1] = 1;
	also.jitter[0] = also.jitter[1] = 0;
	also.mask = NULL;
}

static void run_stand_in(void)
{
	wchar_t plugins[MAX_PATH], folder[MAX_PATH], fsr[MAX_PATH], copy[MAX_PATH], live[MAX_PATH], settings[MAX_PATH],
		trigger[MAX_PATH], log[MAX_PATH], path[MAX_PATH];
	char text[4096], names[256];

	run_alone();

	/* OptiScaler's folder, with the stand-in for its FSR, which OptiScaler loads itself and hooks */
	if (!lay_out(L"optiscaler-plugin", plugins)) {
		check(0, "dlss-nr.asi is beside this test (error %lu)", GetLastError());
		return;
	}
	under(plugins, L"dlss-nr", folder);
	under(plugins, L"..\\amd_fidelityfx_upscaler_dx12.dll", fsr);
	under(folder, L"amd_fidelityfx_upscaler_dx12_nr_orig.dll", copy);
	under(folder, L"nr_settings.json", settings);
	under(folder, L"nr_settings.json.live", live);
	under(folder, L"nr_trigger", trigger);
	under(folder, L"nr-xess.log", log);
	CopyFileW(under(here, L"test_ffx_original.dll", path), fsr, FALSE);
	HMODULE optis = LoadLibraryExW(fsr, NULL, 0);
	test_ffx_seen_fn optis_seen = optis ? (test_ffx_seen_fn)(void *)GetProcAddress(optis, "test_ffx_original_seen") : NULL;
	if (!optis_seen || !start_daemon()) {
		check(0, "the stand-ins for OptiScaler's FSR and the daemon start (error %lu)", GetLastError());
		return;
	}
	snprintf(text, sizeof text, "mode=after\npipe=%s\nenv=%ls\\nr-env.txt\n", daemon.name, folder);
	put(under(folder, L"nr-xess.txt", path), text);
	snprintf(text, sizeof text, "NR_SETTINGS=%ls\nNR_LAYER_TRIGGER=%ls\n", settings, trigger);
	put(under(folder, L"nr-env.txt", path), text);
	put(settings, "{\"render_scale\": 1.0, \"min_extent\": 128, \"kept\": \"as it was\"}");
	put(trigger, "");

	/* the plugin's start: an OptiScaler from before RegisterProvider first, then today's */
	PFN_OptiPluginInit init = load(plugins);
	if (!init) {
		check(0, "dlss-nr.asi exports OptiPluginInit");
		return;
	}
	OptiPluginApi before = api;
	before.size = (uint32_t)offsetof(OptiPluginApi, RegisterProvider);
	before.version = 2;
	bool taken = init(&before, &plugin);
	check(!taken && !plugin.providers && !plugin.tabs && strstr(plugin.log, "API version 3"),
	      "an OptiScaler with no RegisterProvider is told so, and nothing is registered");
	taken = init(&api, &plugin);
	check(taken && plugin.providers == 2 && plugin.provider[0].kind == OptiProvider_Ffx
	      && plugin.provider[1].kind == OptiProvider_Ffx && !strcmp(plugin.provider[0].name, "NR + XeSS")
	      && !strcmp(plugin.provider[1].name, "NR + FSR") && plugin.tabs == 1 && !strcmp(plugin.tab, "NR"),
	      "OptiPluginInit registers the upscalers \"%s\" and \"%s\" and the tab \"%s\"", plugin.provider[0].name,
	      plugin.provider[1].name, plugin.tab);
	draw(&plugin, NOTHING, NULL, 0);
	check(strstr(shown, "Not in use. Choose \"NR + XeSS\" or \"NR + FSR\"") && !exists(copy) && !claimed(),
	      "installed and not picked: the tab says so, no FSR is copied and the process is not claimed");

	/* picked: the functions by name, from a copy of FSR and not OptiScaler's module */
	check(!function(&plugin, "NR + FSR", "ffxNothing") && pick(&plugin, "NR + FSR") && claimed(), "picked: the five "
	      "functions by their names, none by another");
	HMODULE copied = GetModuleHandleW(L"amd_fidelityfx_upscaler_dx12_nr_orig.dll");
	test_ffx_seen_fn copy_seen = copied ? (test_ffx_seen_fn)(void *)GetProcAddress(copied, "test_ffx_original_seen") : NULL;
	if (!ffx.create || !copy_seen || copied == optis) {
		check(0, "FSR is a copy of OptiScaler's, loaded under NR's name");
		return;
	}
	const uint32_t width = 640, height = 360;
	struct ffx_extent size = { width, height };
	void *context = make_context(size, size, HDR, names, sizeof names);
	check(context == TEST_FFX_CONTEXT && !strcmp(names, TEST_FFX_VERSION_NAME),
	      "the versions and a context come from it (%s)", names);

	/* frames: a flat picture as FSR's output, NR's answer on it */
	struct picture in = picture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 4,
				    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	struct picture output = picture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 4,
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12Resource *read = buffer(D3D12_HEAP_TYPE_READBACK,
				      (UINT64)output.rows.Footprint.RowPitch * output.rows.Footprint.Height);
	const uint16_t grey[4] = { to_half(0.25f), to_half(0.25f), to_half(0.25f), to_half(1) };
	for (uint32_t y = 0; y < height; y++)
		for (uint32_t x = 0; x < width; x++) {
			size_t at = (size_t)y * output.rows.Footprint.RowPitch + (size_t)x * 8;
			memcpy(in.mapped + at, grey, 8);
			memcpy(output.mapped + at, grey, 8);
		}
	const double level = floor(255 * (1.055 * pow(0.25, 1 / 2.4) - 0.055) + 0.5);
	const double brighter = 0.25 + linear_of(level + ANSWER) - linear_of(level);
	int whole = run_frames(&context, &in, 1, &output, read, 5);
	int more = run_frames(&context, &in, 1, &output, read, 20);
	float middle = red_of(read, &output, width / 2, height / 2), corner = red_of(read, &output, 3, height - 2);
	check(whole >= 0 && more == 0 && !daemon.lost && daemon.width == (LONG)width && daemon.height == (LONG)height,
	      "the daemon takes the game and then answers every frame (%d went whole first, then %d)", whole, more);
	check(fabs(middle - brighter) < 0.01 && fabs(corner - brighter) < 0.01,
	      "NR's answer is on FSR's output: %.3f and %.3f, %.3f expected, 0.250 without", middle, corner, brighter);
	check(optis_seen()->create == 0 && optis_seen()->query == 0 && optis_seen()->dispatch == 0
	      && copy_seen()->create == 1 && copy_seen()->dispatch >= 25, "OptiScaler's own FSR module was never called; "
	      "the copy took %d dispatches", copy_seen()->dispatch);

	/* the tab, with frames going on under it */
	draw(&plugin, NOTHING, NULL, 0);
	check(strstr(shown, "Render scale = 1.00") && strstr(shown, "Profile = standard") && strstr(shown, "Intensity = 1.00")
	      && strstr(shown, "Detail strength = 1.00") && strstr(shown, "Colour strength = 1.00")
	      && strstr(shown, "Temporal history = 1.00") && strstr(shown, "Network = A:")
	      && strstr(shown, "Compute backend = Vulkan")
	      && !strstr(shown, "Changed") && widest && widest <= 80, "the tab shows the daemon's settings, nothing of "
	      "them changed; its tooltips are %zu letters wide", widest);
	ULONGLONG until = GetTickCount64() + 1100;
	while (GetTickCount64() < until && frame(&context, &in, 1, &output, 1, read, 16)) { }
	draw(&plugin, NOTHING, NULL, 0);
	const char *on = strstr(shown, "On: ");
	check(on && strstr(on, " 0 declined; ") && strstr(on, "a second, 5.0 ms of network each"), "its status: %.*s",
	      on ? (int)strcspn(on, "\n") : 40, on ? on : shown);

	draw(&plugin, DRAG, "Render scale", 0.52f);
	draw(&plugin, DRAG, "Render scale", 0.48f);
	int early = strstr(text_of(live), "render_scale") != NULL;
	draw(&plugin, LET_GO, "Render scale", 0);
	check(!early && strstr(text_of(live), "\"render_scale\": 0.5"), "the render scale goes to the daemon when the "
	      "slider is let go, on the knob's step: 0.5");
	draw(&plugin, DRAG, "Intensity", 1.31f);
	check(strstr(text_of(live), "\"intensity\": 1.3") != NULL, "the intensity goes at once: 1.3");
	draw(&plugin, LET_GO, "Intensity", 0);
	draw(&plugin, DRAG, "Detail strength", 0.84f);
	check(strstr(text_of(live), "\"detail_strength\": 0.85") != NULL, "detail strength goes at once: 0.85");
	draw(&plugin, LET_GO, "Detail strength", 0);
	draw(&plugin, PICK, "Profile", 1);
	check(strstr(text_of(live), "\"profile\": \"natural\"") != NULL && strstr(shown, "Changed, until the game closes"),
	      "and the profile: natural; the tab says they are not saved");
	draw(&plugin, PICK, "Network", 1);
	check(strstr(text_of(live), "\"preset\": \"B\"") != NULL, "network B goes to the daemon live");
	draw(&plugin, PICK, "Compute backend", 1);
	wchar_t env_path[MAX_PATH];
	under(folder, L"nr-env.txt", env_path);
	check(strstr(text_of(env_path), "XMX_OPENCL=1") != NULL, "Compute backend writes XMX_OPENCL=1 to nr-env.txt");

	/* the new scale taken up while the game runs: the proxy makes the daemon's smaller frame */
	LONG hellos = daemon.hellos;
	for (until = GetTickCount64() + 8000; GetTickCount64() < until && daemon.hellos == hellos;)
		if (!frame(&context, &in, 1, &output, 1, read, 16)) break;
	whole = run_frames(&context, &in, 1, &output, read, 5);
	more = run_frames(&context, &in, 1, &output, read, 20);
	middle = red_of(read, &output, width / 2, height / 2);
	check(daemon.hellos == hellos + 1 && daemon.width < (LONG)width && daemon.height < (LONG)height && whole >= 0
	      && more == 0 && fabs(middle - brighter) < 0.01, "the daemon's frame becomes %ldx%ld with the game running, "
	      "every frame answered again, the output %.3f", daemon.width, daemon.height, middle);

	draw(&plugin, CLICK, "Save", 0);
	const char *saved = text_of(settings);
	check(strstr(saved, "\"render_scale\": 0.5") && strstr(saved, "\"intensity\": 1.3")
	      && strstr(saved, "\"detail_strength\": 0.85") && strstr(saved, "\"profile\": \"natural\"")
	      && strstr(saved, "\"kept\": \"as it was\"") && strstr(saved, "\"min_extent\": 128")
	      && strstr(text_of(env_path), "NR_PRESET=B"),
	      "Save writes knobs into settings and NR_PRESET=B into nr-env.txt, the rest as it was");
	draw(&plugin, NOTHING, NULL, 0);
	check(!strstr(shown, "Changed") && strstr(shown, "Render scale = 0.50") && strstr(shown, "Profile = natural")
	      && strstr(shown, "Network = B:"), "and the tab has nothing unsaved");
	draw(&plugin, CLICK, "Reset", 0);
	draw(&plugin, NOTHING, NULL, 0);
	check(strstr(shown, "Render scale = 1.00") && strstr(shown, "Intensity = 1.00") && strstr(shown, "Changed"),
	      "Reset returns the sliders to defaults as an unsaved preview");
	draw(&plugin, PICK, "Network", 0);
	draw(&plugin, CLICK, "Revert", 0);
	draw(&plugin, NOTHING, NULL, 0);
	check(!strstr(shown, "Changed") && strstr(shown, "Render scale = 0.50") && strstr(shown, "Network = B:")
	      && strstr(text_of(live), "\"preset\": \"B\""), "Revert brings back the saved knobs and network");
	put(settings, "{\"render_scale\": 0.5, \"min_extent\": 128, \"intensity\": 0.7, \"profile\": \"cinematic\"}");
	Sleep(1050);
	draw(&plugin, NOTHING, NULL, 0);
	check(strstr(shown, "Intensity = 0.70") && strstr(shown, "Profile = cinematic"),
	      "a settings file written from outside is in the tab a second later");

	/* off and on */
	draw(&plugin, CLICK, "Enabled", 0);
	LONG answered = daemon.frames;
	for (int i = 0; i < 5; i++) frame(&context, &in, 1, &output, 1, read, 16);
	middle = red_of(read, &output, width / 2, height / 2);
	check(!exists(trigger) && daemon.frames == answered && fabs(middle - 0.25f) < 0.001, "Enabled off: the trigger "
	      "file is gone, the daemon gets no frame and FSR's output is left as it is (%.3f)", middle);
	Sleep(1050);
	frame(&context, &in, 1, &output, 1, read, 16);
	draw(&plugin, NOTHING, NULL, 0);
	check(strstr(shown, "Off: the game gets FSR's picture") != NULL, "and the status says so");
	draw(&plugin, CLICK, "Enabled", 0);
	whole = run_frames(&context, &in, 1, &output, read, 10);
	check(exists(trigger) && whole == 0, "on again, every frame answered from the next");

	/* async toggle and max-lag selector persisted to nr-xess.txt */
	wchar_t xess_cfg[MAX_PATH];
	under(folder, L"nr-xess.txt", xess_cfg);
	draw(&plugin, CLICK, "Async (low latency)", 0);
	draw(&plugin, NOTHING, NULL, 0);
	check(strstr(text_of(xess_cfg), "async=1") != NULL && strstr(shown, "Async max lag = 2 frames (balanced)") != NULL
	      && strstr(shown, "On (async, lag 2):") != NULL && widest <= 80,
	      "Async on writes async=1, shows Async max lag default 2, and updates status line");
	draw(&plugin, PICK, "Async max lag", 0);
	draw(&plugin, NOTHING, NULL, 0);
	check(strstr(text_of(xess_cfg), "async_max_lag=1") != NULL && strstr(shown, "On (async, lag 1):") != NULL,
	      "Async max lag picked to 1 frame writes async_max_lag=1 and updates status");
	draw(&plugin, PICK, "Async max lag", 4);
	draw(&plugin, NOTHING, NULL, 0);
	check(strstr(text_of(xess_cfg), "async_max_lag=0") != NULL && strstr(shown, "On (async, unbounded):") != NULL,
	      "Async max lag picked to Unbounded writes async_max_lag=0 and updates status");
	draw(&plugin, CLICK, "Async (low latency)", 0);
	draw(&plugin, NOTHING, NULL, 0);
	check(strstr(text_of(xess_cfg), "async=0") != NULL && !strstr(shown, "Async max lag") && strstr(shown, "On: "),
	      "Async off writes async=0, hides Async max lag, and restores plain status");
	char kept[4096];
	snprintf(kept, sizeof kept, "%s", text_of(xess_cfg));
	check(strstr(kept, "mode=after\npipe=") == kept && strstr(kept, daemon.name) && strstr(kept, "nr-env.txt\n"),
	      "and the file's other lines are as they were");
	/* an editor or a scanner holding the file: nothing of it is lost, and OptiScaler's log says so */
	HANDLE held = CreateFileW(xess_cfg, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
	draw(&plugin, CLICK, "Async (low latency)", 0);
	int whole_file = held != INVALID_HANDLE_VALUE && CloseHandle(held) && !strcmp(text_of(xess_cfg), kept);
	check(whole_file && strstr(plugin.log, "nr-xess.txt could not be updated for async=1"),
	      "a file another program holds stays whole, and OptiScaler's log says it was not written");
	draw(&plugin, CLICK, "Async (low latency)", 0);
	draw(&plugin, NOTHING, NULL, 0);

	/* the game stops upscaling, in a menu of its own say; the tab looks once a second */
	for (int i = 0; i < 2; i++) {
		Sleep(1050);
		draw(&plugin, NOTHING, NULL, 0);
	}
	check(strstr(shown, "The game upscales no frames") != NULL, "with no frames the status says that");

	/* a second NR in the process stands aside: FSR alone */
	wchar_t others[MAX_PATH], from[MAX_PATH];
	int laid = lay_out(L"optiscaler-plugin-second", others);
	snprintf(text, sizeof text, "env=%ls\\nr-env.txt\n", folder);
	put(under(others, L"dlss-nr\\nr-xess.txt", from), text);
	init = laid ? load(others) : NULL;
	struct { uint32_t (*dispatch)(void **, const ffx_header *); } first = { ffx.dispatch };
	int stood = init && init(&api, &second) && pick(&second, "NR + FSR");
	answered = daemon.frames;
	int dispatched = stood && frame(&context, &in, 1, &output, 1, read, 16);
	if (stood) draw(&second, NOTHING, NULL, 0);
	check(dispatched && daemon.frames == answered && strstr(second.log, "another of NR's DLLs is in this process")
	      && strstr(shown, "Another of NR's DLLs works in this game"), "another of NR's DLLs in the process: FSR alone, "
	      "and OptiScaler's log and the tab say why");
	ffx.dispatch = first.dispatch;
	pick(&plugin, "NR + FSR");

	void *was = context;
	uint32_t gone = ffx.destroy(&context, NULL);
	draw(&plugin, NOTHING, NULL, 0);
	check(!gone && !context && copy_seen()->destroy_context == was && strstr(shown, "Not in use."),
	      "another upscaler picked: the context is given back to the copy, and the tab says NR is not in use");
	run_stand_in_xess(plugins, folder, trigger, &in, &output, read);
	const char *said = text_of(log);
	check(strstr(said, "OptiScaler's plugin") && strstr(said, "FSR's versions here: " TEST_FFX_VERSION_NAME)
	      && strstr(said, "NR + FSR is picked") && strstr(said, "settings saved from OptiScaler's menu")
	      && strstr(said, "NR turned off from OptiScaler's menu") && strstr(said, "NR + XeSS is picked")
	      && strstr(said, "XeSS's version here: " TEST_XESS_VERSION_NAME), "NR's log tells it all");
	if (failures) printf("---- %ls\n%s", log, said);
}

/* A picture with edges, flat areas and a slope of light, in the scene's linear light, at (x, y) of `p`. */
static void scene_at(const struct picture *p, float *rgba, float x, float y)
{
	float u = x / (float)p->width, v = y / (float)p->height;
	int square = ((int)floorf(u * 32) + (int)floorf(v * 18)) & 1, disc = hypotf((u - 0.6f) * 1.78f, v - 0.5f) < 0.25f;
	rgba[0] = disc ? 0.75f - v * 0.4f : square ? 0.32f * (0.3f + u) : 0.08f + 0.2f * v;
	rgba[1] = disc ? 0.45f - v * 0.2f : square ? 0.28f * (0.3f + u) : 0.12f + 0.2f * v;
	rgba[2] = disc ? 0.32f : square ? 0.22f * (0.3f + u) : 0.18f + 0.25f * v;
	rgba[3] = 1;
}

/* xess_d3d12_init_params_t and xess_d3d12_execute_params_t whole, for this program's own calls */
struct xess_init {
	uint32_t width, height;
	int quality;
	uint32_t flags, creation_node, visible_node;
	void *buffer_heap;
	uint64_t buffer_offset;
	void *texture_heap;
	uint64_t texture_offset;
	void *pipelines;
};
struct xess_execute {
	void *colour, *velocity, *depth, *exposure, *mask, *output;
	float jitter[2], exposure_scale;
	uint32_t reset, width, height, bases[12];
	void *heap;
	uint32_t heap_offset;
};
_Static_assert(sizeof(struct xess_execute) == 136, "xess_d3d12_execute_params_t is 136 bytes");

static float halton(int i, int base)
{
	float f = 1, r = 0;
	for (; i > 0; i /= base) {
		f /= (float)base;
		r += f * (float)(i % base);
	}
	return r;
}

/* Where the plugin's XeSS picture could differ from OptiScaler's own XeSS's, NR off: a camera that
 * pans over the scene with a jitter each frame, a pre-exposure that falls and an exposure that does not
 * quite follow it, through the plugin, and on the same list through a context of this program's on the
 * same XeSS, told what OptiScaler tells its own (its flags, its quality preset for this ratio, no mask
 * where there is none), and 1 over the pre-exposure as Intel's guide has it. */
static void same_as_xess(HMODULE module, struct picture in[3], const struct picture *output, ID3D12Resource *read)
{
	int (*create)(void *, void **) = (int (*)(void *, void **))(void *)GetProcAddress(module, "xessD3D12CreateContext");
	int (*init)(void *, const struct xess_init *)
		= (int (*)(void *, const struct xess_init *))(void *)GetProcAddress(module, "xessD3D12Init");
	int (*execute)(void *, void *, const struct xess_execute *)
		= (int (*)(void *, void *, const struct xess_execute *))(void *)GetProcAddress(module, "xessD3D12Execute");
	int (*destroy)(void *) = (int (*)(void *))(void *)GetProcAddress(module, "xessDestroyContext");
	int (*velocity)(void *, float, float) = (int (*)(void *, float, float))(void *)GetProcAddress(module, "xessSetVelocityScale");
	int (*multiplier)(void *, float) = (int (*)(void *, float))(void *)GetProcAddress(module, "xessSetExposureMultiplier");
	const D3D12_RESOURCE_STATES reads = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	const uint32_t width = in[0].width, height = in[0].height;
	const struct ffx_extent full = { output->width, output->height };
	struct picture exposure = picture(1, 1, DXGI_FORMAT_R32_FLOAT, 4, 28, reads);
	struct picture mask = picture(width, height, DXGI_FORMAT_R8_UNORM, 1, 25, reads);
	struct picture mine = picture(full.width, full.height, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 4,
				      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12Resource *mine_read = buffer(D3D12_HEAP_TYPE_READBACK, (UINT64)mine.rows.Footprint.RowPitch * full.height);
	static const struct { const char *name; uint32_t made, flags; int mask; } cases[] = {
		{ "the exposure in a texture", HDR | INVERTED_DEPTH, 2 | 4, 0 },
		{ "a reactive mask too", HDR | INVERTED_DEPTH, 2 | 4 | 8, 1 },
		{ "auto-exposure", HDR | INVERTED_DEPTH | AUTO_EXPOSURE, 2 | 256, 0 },
	};
	for (uint32_t y = 0; y < height; y++)
		for (uint32_t x = 0; x < width; x++)
			mask.mapped[(size_t)y * mask.rows.Footprint.RowPitch + x] = (uint8_t)(x / 8 + y / 8 & 1 ? 200 : 0);
	for (int c = 0; c < 3; c++) {
		char names[64];
		void *context = make_context(full, full, cases[c].made, names, sizeof names), *direct = NULL;
		const struct xess_init settings = { .width = full.width, .height = full.height, .quality = 104, .flags = cases[c].flags };
		int ready = context && !create(device, &direct) && !init(direct, &settings);
		size_t differ = 0, drawn = 0;
		const int frames = 16, pan = 5;       /* of the render's pixels a frame */
		float pre = 0.12f;
		for (int f = 0; ready && f < frames; f++, pre *= 0.93f) {
			const float jitter[2] = { halton(f + 1, 2) - 0.5f, halton(f + 1, 3) - 0.5f };
			for (uint32_t y = 0; y < height; y++)
				for (uint32_t x = 0; x < width; x++) {
					float rgba[4], depth = 0.02f + 0.4f * (float)y / (float)height;
					/* from this frame to the one before, as a part of the picture */
					const float back[2] = { (float)pan / (float)width, 0 };
					uint16_t half[4];
					scene_at(&in[0], rgba, (float)x - jitter[0] + (float)(pan * f), (float)y - jitter[1]);
					for (int k = 0; k < 4; k++) half[k] = to_half(k < 3 ? rgba[k] * pre : 1);
					memcpy(in[0].mapped + (size_t)y * in[0].rows.Footprint.RowPitch + (size_t)x * 8, half, 8);
					memcpy(in[1].mapped + (size_t)y * in[1].rows.Footprint.RowPitch + (size_t)x * 4, &depth, 4);
					half[0] = to_half(back[0]);
					half[1] = to_half(back[1]);
					memcpy(in[2].mapped + (size_t)y * in[2].rows.Footprint.RowPitch + (size_t)x * 4, half, 4);
				}
			*(float *)exposure.mapped = pre * (1.2f - 0.02f * (float)f);
			also.exposure = &exposure;
			also.mask = cases[c].mask ? &mask : NULL;
			memcpy(also.jitter, jitter, sizeof jitter);
			also.motion_scale[0] = (float)width;
			also.motion_scale[1] = (float)height;
			also.pre_exposure = pre;
			also.reset = f == 0;
			ready = !dispatch(&context, in, 3, output, 0, 33);
			const struct xess_execute e = { .colour = in[0].texture, .velocity = in[2].texture, .depth = in[1].texture,
				.exposure = cases[c].flags & 4 ? exposure.texture : NULL, .mask = also.mask ? mask.texture : NULL,
				.output = mine.texture, .jitter = { jitter[0], jitter[1] }, .exposure_scale = 1, .reset = f == 0,
				.width = width, .height = height };
			ready = ready && !velocity(direct, (float)width, (float)height)
				&& !multiplier(direct, cases[c].flags & 4 ? 1 / pre : 1) && !execute(direct, game.list, &e);
			move(game.list, output, read);
			move(game.list, &mine, mine_read);
			ready = submit(&game) && ready;
			uint8_t *a = NULL, *b = NULL;
			if (FAILED(ID3D12Resource_Map(read, 0, NULL, (void **)&a)) || FAILED(ID3D12Resource_Map(mine_read, 0, NULL, (void **)&b)))
				ready = 0;
			for (uint32_t y = 0; ready && y < full.height; y++) {
				const uint8_t *p = a + (size_t)y * output->rows.Footprint.RowPitch, *q = b + (size_t)y * mine.rows.Footprint.RowPitch;
				for (uint32_t x = 0; x < full.width * 8; x += 2) {
					differ += p[x] != q[x] || p[x + 1] != q[x + 1];
					drawn += p[x] || p[x + 1];
				}
			}
			ID3D12Resource_Unmap(read, 0, NULL);
			ID3D12Resource_Unmap(mine_read, 0, NULL);
		}
		check(ready && drawn > (size_t)full.width * full.height * frames && !differ, "%s, %d frames of a moving picture: "
		      "the plugin's are XeSS's own to the byte (%zu values differ)", cases[c].name, frames, differ);
		if (context) ffx.destroy(&context, NULL);
		if (direct) destroy(direct);
	}
	also.exposure = also.mask = NULL;
	also.jitter[0] = also.jitter[1] = 0;
	also.motion_scale[0] = also.motion_scale[1] = also.pre_exposure = 1;
	also.reset = false;
}

/* The real parts: OptiScaler's own FSR, or XeSS with `xess`, and a real daemon with its network. */
static void run_real(const wchar_t *root, int frames, int xess)
{
	wchar_t plugins[MAX_PATH], path[MAX_PATH];
	char names[256];
	under(root, L"OptiScaler\\plugins", plugins);
	HMODULE optis = LoadLibraryExW(under(root, xess ? L"OptiScaler\\libxess.dll"
						    : L"OptiScaler\\amd_fidelityfx_upscaler_dx12.dll", path), NULL, 0);
	PFN_OptiPluginInit init = load(plugins);
	if (!optis || !init || !init(&api, &plugin) || !pick(&plugin, xess ? "NR + XeSS" : "NR + FSR")) {
		check(0, "the plugin and OptiScaler's upscaler load from %ls\n%s", root, plugin.log);
		return;
	}
	struct ffx_extent render = { 1281, 721 }, full = { 1920, 1080 };
	const D3D12_RESOURCE_STATES reads = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	struct picture in[3] = { picture(render.width, render.height, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 4, reads),
				 picture(render.width, render.height, DXGI_FORMAT_R32_FLOAT, 4, 28, reads),
				 picture(render.width, render.height, DXGI_FORMAT_R16G16_FLOAT, 4, 18, reads) };
	struct picture output = picture(full.width, full.height, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 4,
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12Resource *read = buffer(D3D12_HEAP_TYPE_READBACK, (UINT64)output.rows.Footprint.RowPitch * full.height);
	if (xess) {
		draw(&plugin, NOTHING, NULL, 0);
		const int was_on = strstr(shown, "Enabled = on") != NULL;
		if (was_on) draw(&plugin, CLICK, "Enabled", 0);
		same_as_xess(GetModuleHandleW(L"libxess_nr_orig.dll"), in, &output, read);
		if (was_on) draw(&plugin, CLICK, "Enabled", 0);
	}
	void *context = make_context(render, full, HDR, names, sizeof names);
	check(context != NULL, "OptiScaler's upscaler makes a context; its versions here: %s", names);
	if (!context) return;
	for (uint32_t y = 0; y < render.height; y++)
		for (uint32_t x = 0; x < render.width; x++) {
			float rgba[4], depth = 0.5f;
			uint16_t half[4];
			scene_at(&in[0], rgba, (float)x, (float)y);
			for (int c = 0; c < 4; c++) half[c] = to_half(rgba[c]);
			memcpy(in[0].mapped + (size_t)y * in[0].rows.Footprint.RowPitch + (size_t)x * 8, half, 8);
			memcpy(in[1].mapped + (size_t)y * in[1].rows.Footprint.RowPitch + (size_t)x * 4, &depth, 4);
			memset(in[2].mapped + (size_t)y * in[2].rows.Footprint.RowPitch + (size_t)x * 4, 0, 4);
		}
	LARGE_INTEGER start, now, rate;
	QueryPerformanceFrequency(&rate);
	QueryPerformanceCounter(&start);
	int bad = 0;
	for (int i = 0; i < frames && bad < 3; i++) {
		bad += !frame(&context, in, 3, &output, 0, read, 33);
		if (i == frames / 2) {
			draw(&plugin, DRAG, "Render scale", 0.3f);
			draw(&plugin, LET_GO, "Render scale", 0);
		} else if (i % 50 == 49) {
			draw(&plugin, NOTHING, NULL, 0);
			const char *status = strstr(shown, "Status\n");
			printf("     frame %d: %.*s\n", i + 1, status ? (int)strcspn(status + 7, "\n") : 0, status ? status + 7 : "");
		}
	}
	QueryPerformanceCounter(&now);
	check(!bad, "%d frames in %.1f s, each read back", frames, (double)(now.QuadPart - start.QuadPart) / rate.QuadPart);
	uint8_t *rows;
	FILE *file = fopen("real-output.ppm", "wb");
	if (file && SUCCEEDED(ID3D12Resource_Map(read, 0, NULL, (void **)&rows))) {
		fprintf(file, "P6\n%u %u\n255\n", full.width, full.height);
		for (uint32_t y = 0; y < full.height; y++)
			for (uint32_t x = 0; x < full.width; x++)
				for (int c = 0; c < 3; c++) {
					uint16_t half;
					memcpy(&half, rows + (size_t)y * output.rows.Footprint.RowPitch + (size_t)x * 8 + (size_t)c * 2, 2);
					double v = from_half(half);
					v = v <= 0 ? 0 : v >= 1 ? 1 : v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1 / 2.4) - 0.055;
					fputc((int)(v * 255 + 0.5), file);
				}
		ID3D12Resource_Unmap(read, 0, NULL);
	}
	if (file) fclose(file);
	ffx.destroy(&context, NULL);
	printf("---- OptiScaler's log\n%s", plugin.log);
}

int wmain(int argc, wchar_t **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	DWORD length = GetModuleFileNameW(NULL, here, MAX_PATH);
	wchar_t *slash = length && length < MAX_PATH ? wcsrchr(here, L'\\') : NULL;
	if (!slash) return 1;
	*slash = L'\0';
	if (FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device)) || !open_lane(&game)) {
		printf("skipped: no D3D12 device\n");
		return 77;
	}
	const int xess = argc > 2 && !wcscmp(argv[1], L"xess");
	if (xess || (argc > 2 && !wcscmp(argv[1], L"real"))) run_real(argv[2], argc > 3 ? _wtoi(argv[3]) : 400, xess);
	else run_stand_in();
	printf(failures ? "FAILED\n" : "all passed\n");
	fflush(stdout);
	/* not through DllMain: the plugin's worker and the daemon's thread are at their pipe */
	TerminateProcess(GetCurrentProcess(), failures != 0);
	return failures != 0;
}
