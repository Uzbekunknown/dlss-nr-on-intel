/* nr_opti.c — NR as a plugin of OptiScaler v10: dlss-nr.asi, which puts an upscaler called "NR + FSR"
 * into OptiScaler's list and a tab, NR, into its menu. Built from nr_ffx.c, and so from nr_xess.c:
 * the same cut, passes and daemon session as the FidelityFX proxy's.
 *
 * What OptiScaler offers. Its plugin SDK (third_party/optiscaler/optiscaler_plugin.h, API version 3)
 * has no place after the upscaler and hands a plugin nothing of a frame, so NR has to be the
 * upscaler: a provider of the kind OptiProvider_Ffx, whose five FidelityFX functions OptiScaler asks
 * for by name and calls as it would a DLL's. They are nr_ffx.c's: each call goes on to a real FSR,
 * and after its dispatch NR's answer goes into its output.
 *
 * Which FSR. OptiScaler's own amd_fidelityfx_upscaler_dx12.dll, as a copy of the file under a name of
 * NR's, loaded by this plugin. The module OptiScaler has loaded cannot be called: where the game
 * brings no DLL of that name, OptiScaler detours its own one's exports to take a game's FSR calls, so
 * a dispatch made from here would come back to it as the game's, and it would hand that to its
 * upscaler, this one, without end. Nor can the copy keep the name: OptiScaler's LoadLibrary hooks
 * answer the FidelityFX SDK's names, whatever the folder, with the module it has. What it patches in
 * its own module, the choice of FSR 4's model and preset, is not in the copy.
 *
 * When. OptiScaler loads its plugins and calls OptiPluginInit inside its own DllMain, so nothing there
 * loads a DLL, waits or starts a thread: the settings are read, the upscaler and the tab registered.
 * FSR is copied and loaded, and the process claimed for this proxy (`another_proxy`), when OptiScaler
 * first asks for one of the functions, which it does once "NR + FSR" is picked. Installed and not
 * picked, the plugin leaves the game alone, and any other of NR's proxies in it.
 *
 * Where. OptiScaler\plugins\dlss-nr.asi, and beside it the folder OptiScaler\plugins\dlss-nr with the
 * rest of NR's: nr-xess.txt and nr-xess.log, as beside the proxies, and the copy of FSR.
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
#include "optiscaler_plugin.h"

#define PROVIDER "NR + FSR"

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

/* ---- The upscaler: OptiScaler's FSR, and NR after it ---- */

#define FSR_DLL L"amd_fidelityfx_upscaler_dx12.dll"
#define FSR_COPY L"amd_fidelityfx_upscaler_dx12_nr_orig.dll"

enum { FSR_UNASKED, FSR_LOADED, FSR_MISSING };
static struct {
	SRWLOCK lock;
	volatile LONG state;
	char why[320];       /* FSR_MISSING's reason, for the tab */
} fsr = { SRWLOCK_INIT, FSR_UNASKED, "" };

/* OptiScaler's FSR by its full path, into `path`: the module its LoadLibrary hook answers the SDK's
 * name with, the one it uses itself whatever OptiScaler.ini names; where nothing answers, the file in
 * the folder above the plugins', which is OptiScaler's own. */
static int find_fsr(wchar_t *path, DWORD size)
{
	HMODULE module = LoadLibraryExW(FSR_DLL, NULL, 0);
	DWORD length = module ? GetModuleFileNameW(module, path, size) : 0;
	if (module) FreeLibrary(module);
	if (length && length < size) return 1;
	int written = _snwprintf(path, size, L"%ls..\\%ls", plugins_folder, FSR_DLL);
	return written > 0 && (DWORD)written < size && GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

/* Whether `copy` is `original` as it now is, by its size and its time of writing, which CopyFile keeps. */
static int same_file(const wchar_t *original, const wchar_t *copy)
{
	WIN32_FILE_ATTRIBUTE_DATA a, b;
	return GetFileAttributesExW(original, GetFileExInfoStandard, &a)
		&& GetFileAttributesExW(copy, GetFileExInfoStandard, &b) && a.nFileSizeLow == b.nFileSizeLow
		&& a.nFileSizeHigh == b.nFileSizeHigh && !CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime);
}

/* 0 with `fsr.why` when FSR cannot be had. */
static int load_fsr(void)
{
	wchar_t original[MAX_PATH], copy[MAX_PATH + 64];
	if (!find_fsr(original, MAX_PATH)) {
		snprintf(fsr.why, sizeof fsr.why, "OptiScaler's %ls is not in its folder", FSR_DLL);
		return 0;
	}
	_snwprintf(copy, MAX_PATH + 64, L"%ls%ls", here, FSR_COPY);
	if (!same_file(original, copy) && !CopyFileW(original, copy, FALSE)) {
		DWORD error = GetLastError();
		if (GetFileAttributesW(copy) == INVALID_FILE_ATTRIBUTES) {
			snprintf(fsr.why, sizeof fsr.why, "%ls could not be copied into NR's folder (error %lu)", FSR_DLL,
				 error);
			return 0;
		}
		/* held by another game that runs from here, or read-only */
		tell(OptiLog_Warn, "%ls has changed and could not be copied (error %lu); the copy from before it runs",
		     FSR_DLL, error);
	}
	HMODULE module = LoadLibraryExW(copy, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (module) take_functions(module);
	else snprintf(fsr.why, sizeof fsr.why, "%ls could not be loaded (error %lu)", FSR_COPY, GetLastError());
	if (!module) return 0;
	if (!ffx.create || !ffx.destroy || !ffx.configure || !ffx.query || !ffx.dispatch) {
		snprintf(fsr.why, sizeof fsr.why, "%ls has not the FidelityFX API's five functions", FSR_COPY);
		return 0;
	}
	char from[MAX_PATH * 3], to[MAX_PATH * 3];
	say("FSR is %s, a copy of %s\n", path_said(copy, to, sizeof to), path_said(original, from, sizeof from));
	return 1;
}

/* Once, when OptiScaler first asks for a function: FSR, and this proxy's place in the process. */
static int take_fsr(void)
{
	AcquireSRWLockExclusive(&fsr.lock);
	if (fsr.state == FSR_UNASKED) {
		upscaler = "FSR";
		int loaded = load_fsr();
		if (!loaded) {
			tell(OptiLog_Error, PROVIDER " cannot be used: %s", fsr.why);
		} else if (another_proxy()) {
			passive = 1;
			tell(OptiLog_Warn, "another of NR's DLLs is in this process already, so " PROVIDER " is FSR alone");
		} else {
			build_tables();
			nr_split_set_log(say_line);
			if (config.cut != AFTER) say("mode=before, deferred and carry are for XeSS; FSR gets NR after it\n");
			config.cut = AFTER;
			tell(OptiLog_Info, PROVIDER " is picked: NR after OptiScaler's FSR, process %lu", GetCurrentProcessId());
		}
		InterlockedExchange(&fsr.state, loaded ? FSR_LOADED : FSR_MISSING);
	}
	int loaded = fsr.state == FSR_LOADED;
	ReleaseSRWLockExclusive(&fsr.lock);
	return loaded;
}

/* ffxQueryDescGetVersions, as AMD's ffx_api.h lays it out */
#define FFX_API_QUERY_DESC_TYPE_GET_VERSIONS 4u
struct ffx_get_versions {
	ffxApiHeader header;
	uint64_t create_type;
	void *device;
	uint64_t *count, *ids;
	const char **names;
};

/* ffxQuery, and once in the log the versions FSR has for this GPU: OptiScaler asks for them before
 * it makes a context, and takes the first unless its FFX upscaler option names another. */
static ffxReturnCode_t query_said(ffxContext *context, ffxApiHeader *desc)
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

/* The provider's functions by the names a FidelityFX DLL exports them under. None when there is no
 * FSR to call, which OptiScaler tells the player and falls back from. */
static void *provider_function(void *user, const char *name)
{
	(void)user;
	static const struct { const char *name; void *function; } functions[] = {
		{ "ffxCreateContext", (void *)ffxCreateContext },
		{ "ffxDestroyContext", (void *)ffxDestroyContext },
		{ "ffxConfigure", (void *)ffxConfigure },
		{ "ffxQuery", (void *)query_said },
		{ "ffxDispatch", (void *)ffxDispatch },
	};
	for (size_t i = 0; name && i < sizeof functions / sizeof functions[0]; i++)
		if (!strcmp(name, functions[i].name)) return take_fsr() ? functions[i].function : NULL;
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
	int opened, unsaved;
	char settings[1088], env[1088];
	long long stamp;             /* the settings file as last read or saved */
	ULONGLONG looked, drawn;
	/* The render scale remakes the session and its buffers, so it goes when the slider is let go. */
	struct dial render_scale, intensity;
} tab = { .render_scale = { "render_scale", 0, 0, 0 }, .intensity = { "intensity", 1, 0, 0 } };

/* What the status line tells, taken once a second while the tab is drawn. */
static struct {
	ULONGLONG at;
	uint64_t upscales, frames, network_us, reported;
	int used;                    /* FSR's dispatches came since the look before */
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
	int have = 0;
	AcquireSRWLockShared(&contexts_lock);
	for (int i = 0; i < FFX_CONTEXTS; i++) have |= contexts[i].context != NULL;
	ReleaseSRWLockShared(&contexts_lock);
	return have;
}

enum { PLAIN, GOOD, WAITING };

static int status_line(char *text, size_t size)
{
	if (fsr.state == FSR_MISSING) {
		snprintf(text, size, PROVIDER " cannot be used: %s.", fsr.why);
		return WAITING;
	}
	if (passive) {
		snprintf(text, size, "Another of NR's DLLs works in this game already, so this one is FSR alone.");
		return WAITING;
	}
	if (fsr.state == FSR_UNASKED || !have_context()) {
		snprintf(text, size, "Not in use. Choose \"" PROVIDER "\" among OptiScaler's upscalers.");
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
		snprintf(text, size, "Off: the game gets FSR's picture as it is.");
		return PLAIN;
	}
	/* written by the game's thread and the worker's: a copy, ended whatever it caught */
	char said[sizeof cut.said];
	memcpy(said, cut.said, sizeof said);
	said[sizeof said - 1] = '\0';
	if (said[0] || !cut.answered) {
		snprintf(text, size, "FSR alone for now: %s.", said[0] ? said : "NR is starting");
		return WAITING;
	}
	int n = snprintf(text, size, "On: %u frames answered, %u declined", cut.answered, cut.declined);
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

static void draw_tab(void *user)
{
	(void)user;
	ULONGLONG now = GetTickCount64();
	if (now - tab.drawn > 500) tab.render_scale.held = tab.intensity.held = 0;   /* shut in mid-drag */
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
	tooltip("DLSS 5 Neural Rendering on FSR's picture, before the game's interface is drawn. Off, FSR alone.");
	if (ready) {
		draw_dial(&tab.render_scale);
		draw_choice("profile");
		draw_dial(&tab.intensity);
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
	if (!opti->RegisterProvider(plugin, PROVIDER, OptiProvider_Ffx, provider_function, NULL)) {
		tell(OptiLog_Error, "OptiScaler refused the upscaler " PROVIDER);
		return false;
	}
	if (!opti->RegisterTab(plugin, "NR", "DLSS 5 Neural Rendering on Intel Arc", draw_tab, NULL))
		tell(OptiLog_Warn, "OptiScaler refused the NR tab");
	say("OptiScaler's plugin, process %lu, plugin API version %u: " PROVIDER " is in its upscaler list\n",
	    GetCurrentProcessId(), opti->version);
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
