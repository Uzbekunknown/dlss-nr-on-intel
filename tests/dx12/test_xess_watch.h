/* test_xess_watch.h: test_nr_xess's cases of nr_xess_watch.h, what NR's log has when a game stands
 * still, faults or loses its device as NR comes on. Included by test_nr_xess.c. */
#include <dxgi1_4.h>

static HANDLE stuck;

static DWORD WINAPI stuck_thread(LPVOID unused)
{
	(void)unused;
	SetThreadDescription(GetCurrentThread(), L"a stuck thread");
	WaitForSingleObject(stuck, INFINITE);
	return 0;
}

/* The log from `from` on; and how many times `what` is in it. */
static char *log_from(long from)
{
	static char text[1 << 20];
	FILE *file = _wfopen(log_path, L"rb");
	size_t length = 0;
	if (file && !fseek(file, from, SEEK_SET)) length = fread(text, 1, sizeof text - 1, file);
	if (file) fclose(file);
	text[length] = '\0';
	return text;
}

static int times(const char *text, const char *what)
{
	int n = 0;
	while ((text = strstr(text, what)) != NULL) n++, text++;
	return n;
}

static void beats(int on, ID3D12Device *device, int ms)
{
	for (ULONGLONG end = GetTickCount64() + (ULONGLONG)ms; GetTickCount64() < end; Sleep(10)) watch_beat(on, device);
}

static void fault(void)
{
	__try {
		*(volatile int *)(uintptr_t)0x18 = 1;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		SwitchToThread();
	}
}

/* A device of its own to lose: WARP's, so that the GPU's stays as it is. */
static ID3D12Device *software_device(void)
{
	HRESULT (WINAPI *factory_of)(REFIID, void **);
	IDXGIFactory4 *factory = NULL;
	IDXGIAdapter *adapter = NULL;
	ID3D12Device *device = NULL;
	FARPROC found = GetProcAddress(LoadLibraryW(L"dxgi.dll"), "CreateDXGIFactory1");
	memcpy(&factory_of, &found, sizeof found);
	if (found && SUCCEEDED(factory_of(&IID_IDXGIFactory4, (void **)&factory))
	    && SUCCEEDED(IDXGIFactory4_EnumWarpAdapter(factory, &IID_IDXGIAdapter, (void **)&adapter)))
		D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device);
	if (adapter) IDXGIAdapter_Release(adapter);
	if (factory) IDXGIFactory4_Release(factory);
	return device;
}

static int run_watch(void)
{
	WIN32_FILE_ATTRIBUTE_DATA before = { 0 };
	const ULONGLONG stall = watch.stall, lasts = watch.lasts;
	stuck = CreateEventW(NULL, TRUE, FALSE, NULL);
	HANDLE threads[3];
	for (int i = 0; i < 3; i++) threads[i] = CreateThread(NULL, 0, stuck_thread, NULL, 0, NULL);
	watch.stall = 400;
	watch.lasts = 2500;
	GetFileAttributesExW(log_path, GetFileExInfoStandard, &before);
	const long from = (long)before.nFileSizeLow;

	beats(1, gpu.device, 700);                /* frames go on: nothing to tell */
	int quiet = !times(log_from(from), "no frame for") && watch.running && watch.device == gpu.device;
	for (int i = 0; i < 4; i++) fault();       /* taken by the "game" itself; told three times at most */
	Sleep(900);                                /* and now none comes */
	beats(1, gpu.device, 100);
	Sleep(700);                                /* nor here: a stop of its own, told again */
	const char *text = log_from(from);
	int faults = times(text, "exception 0xC0000005 writing 0x18"), stalls = times(text, "no frame for");
	const char *mine = strstr(text, "\"a stuck thread\": ");
	int stood = mine && !strncmp(mine + 18, "ntdll.dll+", 10) && strstr(mine, "KERNELBASE.dll+")
		    && strstr(mine, "test_nr_xess.exe+") && strstr(text, "  modules: ") && strstr(text, " threads");
	/* three threads in one place take one line of each */
	int once = times(text, "\"a stuck thread\"") == stalls && strstr(text, "2 as ") != NULL;
	for (int i = 0; i < 60 && watch.running; i++) Sleep(50);
	int ended = !watch.running && !watch.device;
	fault();
	int silent = times(log_from(from), "exception 0x") == 3;
	printf("%s a game that stands still: its threads' places in the log, once a stop; frames that come say "
	       "nothing (%d%d%d%d)\n", quiet && stalls == 2 && stood && once ? "ok  " : "FAIL", quiet, stalls, stood, once);
	printf("%s an access violation is told with its calls, three times at most, and none once the watch is over "
	       "(%d%d%d)\n", faults == 3 && ended && silent ? "ok  " : "FAIL", faults, ended, silent);

	/* NR off and on again, on a device that is then removed */
	int removed = -1;
	ID3D12Device *device = software_device();
	ID3D12Device5 *device5 = NULL;
	if (device && SUCCEEDED(ID3D12Device_QueryInterface(device, &IID_ID3D12Device5, (void **)&device5))) {
		watch_beat(0, device);
		beats(1, device, 200);
		int there = !times(log_from(from), "device was removed");
		ID3D12Device5_RemoveDevice(device5);
		beats(1, device, 400);
		removed = there && times(log_from(from), "the game's D3D12 device was removed: 0x887A00") == 1;
	}
	for (int i = 0; i < 80 && watch.running; i++) Sleep(50);
	if (device5) ID3D12Device5_Release(device5);
	if (device) ID3D12Device_Release(device);
	if (removed < 0) printf("skip a removed device: no software device here\n");
	else printf("%s a removed device is told once, with the reason\n", removed ? "ok  " : "FAIL");

	SetEvent(stuck);
	WaitForMultipleObjects(3, threads, TRUE, 2000);
	for (int i = 0; i < 3; i++) CloseHandle(threads[i]);
	CloseHandle(stuck);
	watch.stall = stall;
	watch.lasts = lasts;
	watch_beat(0, NULL);
	return !quiet + (stalls != 2) + !stood + !once + (faults != 3) + !ended + !silent + !removed;
}
