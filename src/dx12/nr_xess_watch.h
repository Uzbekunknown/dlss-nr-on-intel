/* nr_xess_watch.h — what a DirectX 12 game was doing when it stopped, or closed, as NR came on.
 *
 * Such a game leaves nothing to go by: NR's log ends at the last line before it, and a shipped game
 * may write no report of its own (Clair Obscur: Expedition 33 on an Arc B370, #63). So for the first
 * minutes after NR comes on a thread of this DLL's looks on, and writes into NR's log, which Save
 * report carries:
 *
 *   - where each thread of the game stands, when the game has neither called its upscaler nor
 *     presented for `stall`: its calls, newest first, as module + offset. A game may stop for a
 *     while of itself, loading or out of sight, and freeze later: three times at most;
 *   - that the game's D3D12 device was removed, and the reason Windows gives;
 *   - an access violation or the like, with the calls that led to it. It is told before the game's own
 *     handlers have it, and passed on as it is: the game may well live with it. Three at most.
 *
 * A game that runs gives none of them, and the thread ends. Nothing here takes a lock while a thread
 * is held: one is suspended for GetThreadContext alone and its stack read once it goes on. A frozen
 * one's does not move; one that moves may be read wrong, or fault, which costs its line and no more.
 * The modules come from the process's own list, not from the loader, whose lock a frozen game may hold.
 *
 * Included by nr_xess.c, whose log, device and upscaler's name it uses. */
#include <psapi.h>
#include <tlhelp32.h>

#define WATCH_FRAMES 24
#define WATCH_LINE 800           /* a stack: with its thread's name it has to fit a line of `say` */
#define WATCH_MODULES 640
#define WATCH_STACKS 512

static struct {
	ULONGLONG stall, lasts;      /* ms: without a frame, and in all */
	volatile LONG on;            /* NR, as the upscaler's last call found it */
	volatile LONG running;       /* the thread */
	volatile LONG busy;          /* the thread that writes stacks now: the tables below are one's at a time */
	volatile LONG exceptions;    /* told since NR came on */
	volatile LONG64 calls;       /* of the upscaler */
	volatile LONG64 until;       /* GetTickCount64 */
	HANDLE removed;              /* set when the device is: a fence's last value is reached by nothing else */
	SRWLOCK lock;                /* the two below */
	ID3D12Device *device;
	ID3D12Fence *fence;
	HRESULT (WINAPI *description)(HANDLE, PWSTR *);   /* GetThreadDescription: Windows 10 has it since 1607 */
	int modules;
	struct { ULONG_PTR base; DWORD size, stamp; int used; char name[48]; } module[WATCH_MODULES];
	struct { uint64_t stack; DWORD thread; int more; } seen[WATCH_STACKS];
} watch = { .stall = 20000, .lasts = 180000, .lock = SRWLOCK_INIT };

static void watch_list_modules(void)
{
	static HMODULE list[WATCH_MODULES];
	const HANDLE process = GetCurrentProcess();
	DWORD bytes = 0;
	watch.modules = 0;
	if (!EnumProcessModules(process, list, sizeof list, &bytes)) return;
	for (DWORD i = 0; i < bytes / sizeof *list && i < WATCH_MODULES; i++) {
		const int m = watch.modules;
		MODULEINFO info;
		if (!GetModuleInformation(process, list[i], &info, sizeof info)) continue;
		watch.module[m].base = (ULONG_PTR)info.lpBaseOfDll;
		watch.module[m].size = info.SizeOfImage;
		watch.module[m].stamp = 0;
		watch.module[m].used = 0;
		if (!GetModuleBaseNameA(process, list[i], watch.module[m].name, sizeof watch.module[m].name))
			strcpy(watch.module[m].name, "?");
		__try {
			const IMAGE_DOS_HEADER *dos = (const void *)watch.module[m].base;
			const IMAGE_NT_HEADERS *nt = (const void *)(watch.module[m].base + (ULONG_PTR)dos->e_lfanew);
			watch.module[m].stamp = nt->FileHeader.TimeDateStamp;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			watch.module[m].stamp = 0;   /* unloaded meanwhile */
		}
		watch.modules++;
	}
}

/* `c`'s calls into `out`, newest first: "module+offset < module+offset ...". `c` is used up. */
static void watch_stack(char *out, size_t size, CONTEXT *c)
{
	out[0] = '\0';
	__try {
		size_t used = 0;
		for (int i = 0; i < WATCH_FRAMES && c->Rip && used + 72 < size; i++) {
			int m = 0;
			while (m < watch.modules && c->Rip - watch.module[m].base >= watch.module[m].size) m++;
			if (m < watch.modules) watch.module[m].used = 1;
			used += (size_t)snprintf(out + used, size - used, "%s%s+%llx", i ? " < " : "",
						 m < watch.modules ? watch.module[m].name : "?",
						 (unsigned long long)(c->Rip - (m < watch.modules ? watch.module[m].base : 0)));
			DWORD64 base = 0, frame = 0;
			void *data = NULL;
			RUNTIME_FUNCTION *function = RtlLookupFunctionEntry(c->Rip, &base, NULL);
			if (function) {
				RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c->Rip, function, c, &data, &frame, NULL);
			} else {          /* a function that calls nothing: what called it is on top */
				c->Rip = *(const DWORD64 *)c->Rsp;
				c->Rsp += 8;
			}
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		out[size - 1] = '\0';                /* what was read so far stands */
	}
}

static void watch_name(char *out, int size, HANDLE thread)
{
	PWSTR name = NULL;
	out[0] = '\0';
	if (!watch.description || FAILED(watch.description(thread, &name)) || !name) return;
	if (wcslen(name) > 40) name[40] = L'\0';
	if (!WideCharToMultiByte(CP_UTF8, 0, name, -1, out, size, NULL, NULL)) out[0] = '\0';
	LocalFree(name);
}

/* Every thread but this one, a stack that several share once. */
static void watch_threads(void)
{
	static CONTEXT c;
	static char line[WATCH_LINE];
	char name[128];
	int stacks = 0, threads = 0;
	watch_list_modules();
	HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	if (all == INVALID_HANDLE_VALUE) return;
	THREADENTRY32 e = { .dwSize = sizeof e };
	for (BOOL more = Thread32First(all, &e); more; more = Thread32Next(all, &e)) {
		if (e.th32OwnerProcessID != GetCurrentProcessId() || e.th32ThreadID == GetCurrentThreadId()) continue;
		HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
					   FALSE, e.th32ThreadID);
		if (!thread) continue;
		BOOL held = FALSE;
		memset(&c, 0, sizeof c);
		c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
		if (SuspendThread(thread) != (DWORD)-1) {
			held = GetThreadContext(thread, &c);
			ResumeThread(thread);
		}
		if (held) {
			threads++;
			watch_stack(line, sizeof line, &c);
			uint64_t hash = 14695981039346656037ull;
			for (const char *p = line; *p; p++) hash = (hash ^ (unsigned char)*p) * 1099511628211ull;
			int s = 0;
			while (s < stacks && watch.seen[s].stack != hash) s++;
			if (s < stacks) {
				watch.seen[s].more++;
			} else {
				watch_name(name, sizeof name, thread);
				say("  thread %lu \"%s\": %s\n", e.th32ThreadID, name, line);
				if (stacks < WATCH_STACKS) {
					watch.seen[stacks].stack = hash;
					watch.seen[stacks].thread = e.th32ThreadID;
					watch.seen[stacks++].more = 0;
				}
			}
		}
		CloseHandle(thread);
	}
	CloseHandle(all);
	size_t used = 0;
	line[0] = '\0';
	for (int s = 0; s < stacks; s++)
		if (watch.seen[s].more && used + 40 < sizeof line)
			used += (size_t)snprintf(line + used, sizeof line - used, "%s%d as %lu", used ? ", " : "",
						 watch.seen[s].more, watch.seen[s].thread);
	say("  %d threads%s%s\n", threads, used ? "; the ones not listed stand where another does: " : "", line);
	/* which build of each the offsets are of: its size and link time */
	used = 0;
	for (int m = 0; m <= watch.modules; m++) {
		if (m < watch.modules && watch.module[m].used)
			used += (size_t)snprintf(line + used, sizeof line - used, "%s%s %lx %08lx", used ? ", " : "",
						 watch.module[m].name, watch.module[m].size, watch.module[m].stamp);
		if (used && (m == watch.modules || used + 80 > sizeof line)) {
			say("  modules: %s\n", line);
			used = 0;
		}
	}
}

/* One thread writes stacks at a time. A fault met while reading one comes back to watch_exception, on
 * the thread that holds this: it is watch_stack's own to take. */
static int watch_take(void)
{
	return !InterlockedCompareExchange(&watch.busy, (LONG)GetCurrentThreadId(), 0);
}

static LONG CALLBACK watch_exception(EXCEPTION_POINTERS *e)
{
	const EXCEPTION_RECORD *r = e->ExceptionRecord;
	if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && r->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION
	    && r->ExceptionCode != EXCEPTION_IN_PAGE_ERROR && r->ExceptionCode != EXCEPTION_INT_DIVIDE_BY_ZERO
	    && r->ExceptionCode != 0xC0000374 /* a broken heap */)
		return EXCEPTION_CONTINUE_SEARCH;
	if (watch.exceptions >= 3 || !watch_take()) return EXCEPTION_CONTINUE_SEARCH;
	if (InterlockedIncrement(&watch.exceptions) <= 3) {
		static char line[WATCH_LINE];
		static CONTEXT c;
		char name[128], what[48] = "";
		if ((r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || r->ExceptionCode == EXCEPTION_IN_PAGE_ERROR)
		    && r->NumberParameters >= 2)
			snprintf(what, sizeof what, " %s 0x%llx", r->ExceptionInformation[0] == 0 ? "reading"
				 : r->ExceptionInformation[0] == 1 ? "writing" : "executing",
				 (unsigned long long)r->ExceptionInformation[1]);
		c = *e->ContextRecord;
		watch_list_modules();
		watch_stack(line, sizeof line, &c);
		watch_name(name, sizeof name, GetCurrentThread());
		say("exception 0x%08lX%s, which the game may take itself; thread %lu \"%s\": %s\n", r->ExceptionCode, what,
		    GetCurrentThreadId(), name, line);
	}
	InterlockedExchange(&watch.busy, 0);
	return EXCEPTION_CONTINUE_SEARCH;
}

/* The device's removal, when `removed` says so: 0 where it is there after all. */
static int watch_device_removed(void)
{
	AcquireSRWLockShared(&watch.lock);
	const HRESULT why = watch.device ? ID3D12Device_GetDeviceRemovedReason(watch.device) : S_OK;
	ReleaseSRWLockShared(&watch.lock);
	if (why == S_OK) return 0;
	say("the game's D3D12 device was removed: 0x%08lX, %s\n", (unsigned long)why,
	    why == DXGI_ERROR_DEVICE_HUNG ? "the GPU hung or read where nothing is"
	    : why == DXGI_ERROR_DEVICE_RESET ? "the GPU was reset"
	    : why == DXGI_ERROR_DEVICE_REMOVED ? "the driver was stopped, updated or gone"
	    : why == DXGI_ERROR_DRIVER_INTERNAL_ERROR ? "an error inside the driver"
	    : why == DXGI_ERROR_INVALID_CALL ? "a call the runtime refused" : "no reason known");
	return 1;
}

static uint64_t watch_moved(void)
{
	uint64_t moved = (uint64_t)watch.calls;
#ifdef NR_PROXY_PANEL
	moved += nr_xess_panel_presents();
#endif
	return moved;
}

static DWORD WINAPI watch_thread(LPVOID unused)
{
	(void)unused;
	PVOID handler = AddVectoredExceptionHandler(0, watch_exception);
	uint64_t last = watch_moved();
	ULONGLONG since = GetTickCount64(), now = since;
	int gone = 0, stands = 0, told = 0;   /* `stands`: this stop has been told, or is not NR's */
	while (now < (ULONGLONG)watch.until || (!stands && now - since >= 1000)) {
		if (gone) Sleep(100);
		else if (WaitForSingleObject(watch.removed, 100) == WAIT_OBJECT_0 && !(gone = watch_device_removed()))
			ResetEvent(watch.removed);
		const uint64_t moved = watch_moved();
		now = GetTickCount64();
		if (moved != last) {
			last = moved;
			since = now;
			stands = 0;
		} else if (!stands && now - since >= watch.stall) {
			stands = 1;
			if (!watch.on || told++ >= 3) continue;
			say("no frame for %llu s, with NR on: the game is paused, loading or frozen. Where its threads "
			    "stand, newest call first:\n", (now - since) / 1000);
			for (int i = 0; i < 50 && !watch_take(); i++) Sleep(20);
			watch_threads();
			InterlockedExchange(&watch.busy, 0);
		}
	}
	if (handler) RemoveVectoredExceptionHandler(handler);
	AcquireSRWLockExclusive(&watch.lock);
	if (watch.fence) ID3D12Fence_Release(watch.fence);
	if (watch.device) ID3D12Device_Release(watch.device);
	watch.fence = NULL;
	watch.device = NULL;
	ReleaseSRWLockExclusive(&watch.lock);
	InterlockedExchange(&watch.running, 0);
	return 0;
}

static void watch_start(void)
{
	InterlockedExchange64(&watch.until, (LONG64)(GetTickCount64() + watch.lasts));
	InterlockedExchange(&watch.exceptions, 0);
	if (InterlockedExchange(&watch.running, 1)) return;   /* still there from the last time: it stays longer */
	if (!watch.removed) watch.removed = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (!watch.description) {
		FARPROC found = GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "GetThreadDescription");
		memcpy(&watch.description, &found, sizeof found);
	}
	HMODULE stays;   /* a thread of this DLL's: it is not unloaded under it */
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
			   (LPCWSTR)(void *)&watch, &stays);
	if (watch.removed) ResetEvent(watch.removed);
	HANDLE thread = watch.removed ? CreateThread(NULL, 0, watch_thread, NULL, 0, NULL) : NULL;
	if (thread) CloseHandle(thread);
	else InterlockedExchange(&watch.running, 0);
}

static void watch_device(ID3D12Device *device)
{
	ID3D12Fence *fence = NULL;
	if (FAILED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence))
	    || FAILED(ID3D12Fence_SetEventOnCompletion(fence, UINT64_MAX, watch.removed))) {
		if (fence) ID3D12Fence_Release(fence);
		fence = NULL;
	}
	ID3D12Device_AddRef(device);
	AcquireSRWLockExclusive(&watch.lock);
	ID3D12Fence *old_fence = watch.fence;
	ID3D12Device *old = watch.device;
	watch.fence = fence;
	watch.device = device;
	ReleaseSRWLockExclusive(&watch.lock);
	if (old_fence) ID3D12Fence_Release(old_fence);
	if (old) ID3D12Device_Release(old);
}

/* Every call of the upscaler: the game goes on. The call that finds NR just turned on starts the watch. */
static void watch_beat(int on, ID3D12Device *device)
{
	InterlockedIncrement64(&watch.calls);
	if (InterlockedExchange(&watch.on, on) != on && on) watch_start();
	if (watch.running && watch.removed && device && device != watch.device) watch_device(device);
}
