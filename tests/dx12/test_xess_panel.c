/* The panel in a DirectX 12 swap chain, offline: what nr_xess_panel.cpp does in a game, in a process
 * that is its own game.
 *
 * It starts the panel as the proxy's DllMain does - the probe in a process of its own, DXGI's
 * Present hooked through the vtable it finds - then makes a D3D12 device, a queue and a swap chain
 * on a window that is never shown, clears each back buffer green on that queue and presents it, with
 * the panel open (NR_MENU_OPEN) and the 30th frame it is drawn over written out (NR_MENU_DUMP). What
 * that proves: the probe's answer fits this process's dxgi.dll, the hook is called, the queue is
 * found (read out of the swap chain, or the thread's), the panel is drawn over the frame with the
 * game's pixels kept round it, and the frame still presents.
 *
 * Then the frame counter (2026-11-05), in a second process of its own, started by the first as
 * `test_xess_panel.exe corner`, since the hook is the process's: the panel shut, the settings file
 * putting the counter in the top right corner, frames presented for two seconds so the counter has
 * readings, and its frame written out. The counter must be in its corner and every other pixel the
 * game's, every Present counted, and the line built from the presents and the proxy's answers.
 *
 * The window is never shown, so it is never in front: the panel reads no keys and takes no pointer,
 * and the fixture runs while somebody uses the machine. It needs a D3D12 device, so it skips with 77
 * where there is none.
 *
 *   test_xess_panel.exe          (beside nr_present_probe.exe, as build_xess.bat leaves them)
 */
#define _CRT_SECURE_NO_WARNINGS
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nr_xess_panel.h"

static int failures = 0;
static char said_all[16384];

static void check(int ok, const char *what, const char *detail)
{
	printf("  %s  %s  (%s)\n", ok ? "PASS" : "FAIL", what, detail ? detail : "");
	if (!ok) ++failures;
}

static void said(const char *line)
{
	printf("  [panel] %s\n", line);
	strncat(said_all, line, sizeof said_all - strlen(said_all) - 2);
	strcat(said_all, "\n");
}

static int trigger = 1;
static int trigger_get(void *user) { (void)user; return trigger; }
static void trigger_set(void *user, int on) { (void)user; trigger = on; }

/* The proxy's answers, for the frame counter: one for every second Present, 24 ms of network each -
 * frame generation's x2, as Hogwarts Legacy runs it. The panel asks once a Present. */
static uint64_t asked;
static void nr_counts(void *user, uint64_t *frames, uint64_t *network_us, uint64_t *reported)
{
	(void)user;
	++asked;
	*frames = asked / 2;
	*network_us = (asked / 2) * 24000;
	*reported = asked / 2;
}

/* One pixel of a binary PPM, as read back; 0 when the file is not one this wrote. */
static int pixel(const unsigned char *ppm, size_t size, int x, int y, unsigned char rgb[3])
{
	unsigned w = 0, h = 0, max = 0;
	int used = 0;
	if (sscanf((const char *)ppm, "P6 %u %u %u%n", &w, &h, &max, &used) != 3 || max != 255) return 0;
	size_t at = (size_t)used + 1 + ((size_t)y * w + (size_t)x) * 3;
	if (x < 0 || y < 0 || (unsigned)x >= w || (unsigned)y >= h || at + 3 > size) return 0;
	memcpy(rgb, ppm + at, 3);
	return 1;
}

static int green(const unsigned char rgb[3])
{
	return rgb[0] <= 2 && rgb[1] >= 151 && rgb[1] <= 155 && rgb[2] <= 2;
}

/* The second phase, this program again with `corner`; its own lines print beside these. */
static void run_corner_phase(const wchar_t *dir)
{
	wchar_t self[MAX_PATH], command[MAX_PATH + 32];
	if (!GetModuleFileNameW(NULL, self, MAX_PATH)) return;
	_snwprintf(command, sizeof command / sizeof command[0], L"\"%ls\" corner", self);
	STARTUPINFOW si;
	memset(&si, 0, sizeof si);
	si.cb = sizeof si;
	/* Its lines go where these go, a console or a log. */
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
	si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
	PROCESS_INFORMATION pi;
	printf("\n");
	if (!CreateProcessW(self, command, NULL, NULL, TRUE, 0, NULL, dir, &si, &pi)) {
		check(0, "the frame counter's phase starts", "CreateProcess refused");
		return;
	}
	DWORD waited = WaitForSingleObject(pi.hProcess, 120000), code = 1;
	if (waited != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	char detail[64];
	snprintf(detail, sizeof detail, "exit %lu", (unsigned long)code);
	check(code == 0 || code == 77, "the frame counter in a corner, with the panel shut", detail);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	const int corner = argc > 1 && !strcmp(argv[1], "corner");
	printf(corner ? "the frame counter in a corner of a DirectX 12 swap chain, the panel shut\n"
		      : "the panel over a DirectX 12 swap chain\n");

	wchar_t dir[MAX_PATH];
	DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
	wchar_t *slash = n ? wcsrchr(dir, L'\\') : NULL;
	if (!slash) return 1;
	slash[1] = L'\0';
	static nr_xess_panel_host host;
	memset(&host, 0, sizeof host);
	host.say = said;
	host.trigger_get = trigger_get;
	host.trigger_set = trigger_set;
	host.nr_counts = nr_counts;
	_snwprintf(host.probe, 1024, L"%lsnr_present_probe.exe", dir);
	_snwprintf(host.answer, 1024, L"%lstest_xess_panel_present.txt", dir);
	/* The probe runs, rather than an earlier answer being read; the second phase takes the first's,
	 * which the first removes when both are done. */
	if (!corner) DeleteFileW(host.answer);
	char dir_a[MAX_PATH * 2], dump[MAX_PATH * 2];
	WideCharToMultiByte(CP_ACP, 0, dir, -1, dir_a, sizeof dir_a, NULL, NULL);
	snprintf(host.settings, sizeof host.settings,
		 corner ? "%stest_xess_panel_corner_settings.json" : "%stest_xess_panel_settings.json", dir_a);
	snprintf(dump, sizeof dump, corner ? "%stest_xess_panel_corner.ppm" : "%stest_xess_panel.ppm", dir_a);
	remove(dump);
	FILE *settings = fopen(host.settings, "wb");
	if (settings) {
		fputs(corner ? "{\"render_scale\": 0.4, \"menu_counter\": 2}\n" : "{\"render_scale\": 0.4}\n",
		      settings);
		fclose(settings);
	}
	_putenv_s("NR_MENU_OPEN", corner ? "0" : "1");
	_putenv_s("NR_MENU_DUMP", dump);

	int skipped = 0;
	nr_xess_panel_start(&host);
	for (int i = 0; i < 300 && !nr_xess_panel_hooked(); ++i) Sleep(100);
	check(nr_xess_panel_hooked(), "DXGI's Present is hooked through the probe's answer",
	      nr_xess_panel_hooked() ? "hooked" : "not within 30 s");
	if (!nr_xess_panel_hooked()) goto out;

	{
		ID3D12Device *device = NULL;
		if (FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device))) {
			printf("  skipped: no D3D12 device here\n");
			skipped = 1;
			goto out;
		}
		WNDCLASSEXW wc;
		memset(&wc, 0, sizeof wc);
		wc.cbSize = sizeof wc;
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(NULL);
		wc.lpszClassName = L"NrXessPanelTest";
		RegisterClassExW(&wc);
		/* Never shown: never in front, so no keys and no pointer are the panel's. */
		HWND window = CreateWindowExW(0, wc.lpszClassName, L"the game", WS_OVERLAPPEDWINDOW, 0, 0, 1280, 720,
					      NULL, NULL, wc.hInstance, NULL);
		D3D12_COMMAND_QUEUE_DESC qd;
		memset(&qd, 0, sizeof qd);
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		ID3D12CommandQueue *queue = NULL;
		IDXGIFactory2 *factory = NULL;
		IDXGISwapChain1 *chain = NULL;
		IDXGISwapChain3 *chain3 = NULL;
		ID3D12CommandAllocator *allocator = NULL;
		ID3D12GraphicsCommandList *list = NULL;
		ID3D12DescriptorHeap *rtvs = NULL;
		ID3D12Fence *fence = NULL;
		HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
		DXGI_SWAP_CHAIN_DESC1 sd;
		memset(&sd, 0, sizeof sd);
		sd.Width = 1280;
		sd.Height = 720;
		sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		sd.SampleDesc.Count = 1;
		sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		sd.BufferCount = 2;
		sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		D3D12_DESCRIPTOR_HEAP_DESC hd;
		memset(&hd, 0, sizeof hd);
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		hd.NumDescriptors = 1;
		int ready = window && event
			&& SUCCEEDED(ID3D12Device_CreateCommandQueue(device, &qd, &IID_ID3D12CommandQueue, (void **)&queue))
			&& SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&factory))
			&& SUCCEEDED(IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)queue, window, &sd, NULL, NULL, &chain))
			&& SUCCEEDED(IDXGISwapChain1_QueryInterface(chain, &IID_IDXGISwapChain3, (void **)&chain3))
			&& SUCCEEDED(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
									 &IID_ID3D12CommandAllocator, (void **)&allocator))
			&& SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
								    &IID_ID3D12GraphicsCommandList, (void **)&list))
			&& SUCCEEDED(ID3D12Device_CreateDescriptorHeap(device, &hd, &IID_ID3D12DescriptorHeap, (void **)&rtvs))
			&& SUCCEEDED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
		check(ready, "a D3D12 swap chain on a window of its own", ready ? "made" : "refused");
		if (ready) ID3D12GraphicsCommandList_Close(list);
		UINT64 value = 0;
		int presented = 0;
		/* The open panel draws from its first frame. The counter has its first reading half a
		 * second in, so the corner's phase presents for two seconds, at about 100 frames a second. */
		const int frames = corner ? 200 : 40;
		const uint64_t counted_before = nr_xess_panel_presents();
		D3D12_CPU_DESCRIPTOR_HANDLE rtv = { 0 };
		if (ready) ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtvs, &rtv);
		for (int frame = 0; ready && frame < frames; ++frame) {
			ID3D12Resource *back = NULL;
			UINT index = IDXGISwapChain3_GetCurrentBackBufferIndex(chain3);
			if (FAILED(IDXGISwapChain3_GetBuffer(chain3, index, &IID_ID3D12Resource, (void **)&back))) break;
			ID3D12CommandAllocator_Reset(allocator);
			ID3D12GraphicsCommandList_Reset(list, allocator, NULL);
			ID3D12Device_CreateRenderTargetView(device, back, NULL, rtv);
			D3D12_RESOURCE_BARRIER b;
			memset(&b, 0, sizeof b);
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = back;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
			ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
			const float colour[4] = { 0.0f, 0.6f, 0.0f, 1.0f };
			ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, colour, 0, NULL);
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
			ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
			ID3D12GraphicsCommandList_Close(list);
			ID3D12CommandList *lists[1] = { (ID3D12CommandList *)list };
			ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
			ID3D12Resource_Release(back);
			/* The game's frame is on the queue; the panel goes in front of the Present, after it. */
			if (SUCCEEDED(IDXGISwapChain3_Present(chain3, 0, 0))) ++presented;
			ID3D12CommandQueue_Signal(queue, fence, ++value);
			if (ID3D12Fence_GetCompletedValue(fence) < value) {
				ID3D12Fence_SetEventOnCompletion(fence, value, event);
				WaitForSingleObject(event, 5000);
			}
			if (corner) Sleep(10);
		}
		char detail[256];
		snprintf(detail, sizeof detail, "%d of %d", presented, frames);
		check(presented == frames, "every frame presents with the hook in front of it", detail);

		FILE *f = fopen(dump, "rb");
		static unsigned char ppm[1280 * 720 * 3 + 64];
		size_t size = f ? fread(ppm, 1, sizeof ppm, f) : 0;
		if (f) fclose(f);
		check(size > 1280 * 720 * 3, corner ? "the counter's frame was written out" : "the panel's frame was written out",
		      size ? dump : "no file");
		unsigned char rgb[3] = { 0, 0, 0 };
		int got;
		if (!corner) {
			got = pixel(ppm, size, 1200, 400, rgb);
			snprintf(detail, sizeof detail, "(%u, %u, %u) at 1200,400", rgb[0], rgb[1], rgb[2]);
			check(got && green(rgb), "the game's frame is kept beside the panel", detail);
			got = pixel(ppm, size, 4, 4, rgb);
			snprintf(detail, sizeof detail, "(%u, %u, %u) at 4,4", rgb[0], rgb[1], rgb[2]);
			check(got && green(rgb), "and above it", detail);
			got = pixel(ppm, size, 200, 560, rgb);
			snprintf(detail, sizeof detail, "(%u, %u, %u) at 200,560", rgb[0], rgb[1], rgb[2]);
			check(got && green(rgb), "and below the compact panel", detail);
			/* The compact panel: auto-sized tightly to its rows at (16,16), ~378x351 for the
			 * twelve D3D12 rows without live graphs yet. */
			int panel = 0, total = 0;
			for (int y = 36; y < 340; y += 8)
				for (int x = 32; x < 368; x += 8) {
					++total;
					if (pixel(ppm, size, x, y, rgb) && !green(rgb)) ++panel;
				}
			snprintf(detail, sizeof detail, "%d of %d samples inside it are not the game's", panel, total);
			check(total && panel * 10 >= total * 9, "the panel is drawn over the frame", detail);
			/* The counter's line at its top: the presents and the answers have readings by now only
			 * if the frames took half a second, so it is not asked for here. */
		} else {
			/* Every Present counted, on the one swap chain there is. */
			uint64_t counted = nr_xess_panel_presents() - counted_before;
			snprintf(detail, sizeof detail, "%llu counted of %d", (unsigned long long)counted, presented);
			check(counted == (uint64_t)presented, "every Present is counted for the screen's rate", detail);
			const char *line = nr_xess_panel_rates();
			snprintf(detail, sizeof detail, "'%s'", line);
			check(strstr(line, "Screen ") && strstr(line, "NR ") && strstr(line, "network 24.0 ms"),
			      "the line has the screen's rate, NR's and the network's time", detail);
			/* The counter: a dark box against the top right corner. Its text sets its width, so
			 * only the strip nearest the corner is asked for. */
			int box = 0, total = 0;
			for (int y = 12; y <= 24; y += 4)
				for (int x = 1230; x <= 1266; x += 6) {
					++total;
					if (pixel(ppm, size, x, y, rgb) && !green(rgb)) ++box;
				}
			snprintf(detail, sizeof detail, "%d of %d samples by the corner are not the game's", box, total);
			check(total && box * 10 >= total * 9, "the counter is drawn in the top right corner", detail);
			/* And nothing else: where the panel would be, the middle, the other three corners.
			 * The right-hand points stay clear of the counter's corner WINDOW, which the graphs
			 * made taller and wider than the number row it replaced: measured on this very
			 * dump, its drawing reaches x >= 986 and y <= 170, so (1100, 120) - the point this
			 * test used for two releases - fell inside it and read the corner's own text.
			 * (900, 400) is below the window's reach and clear of the centre point. */
			static const int kept[][2] = { {4, 4}, {300, 300}, {640, 360}, {4, 715}, {1275, 715},
						       {900, 400}, {60, 30} };
			int all = 1;
			int bad = 0;
			for (size_t i = 0; i < sizeof kept / sizeof kept[0]; ++i) {
				/* Cleared before every sample: a point whose pixel() fails leaves `rgb` as it
				 * was, and the diagnostic then printed the PREVIOUS point's colour beside this
				 * point's coordinates - a failure message that points at the wrong place. The
				 * count is reported too, because `detail` keeps only the last one. */
				rgb[0] = rgb[1] = rgb[2] = 0u;
				got = pixel(ppm, size, kept[i][0], kept[i][1], rgb);
				if (!got || !green(rgb)) {
					all = 0;
					++bad;
					snprintf(detail, sizeof detail, "(%u, %u, %u)%s at %d,%d%s",
						 rgb[0], rgb[1], rgb[2], got ? "" : " unreadable",
						 kept[i][0], kept[i][1],
						 bad > 1 ? " (later failures not shown)" : "");
				}
			}
			if (all) snprintf(detail, sizeof detail, "%d points the game's", (int)(sizeof kept / sizeof kept[0]));
			check(all, "and the rest of the frame is the game's, the panel shut", detail);
		}
		check(strstr(said_all, "the panel over the back buffer is in") != NULL,
		      "the panel said where it wrote the frame", "NR_MENU_DUMP");

		if (fence) ID3D12Fence_Release(fence);
		if (rtvs) ID3D12DescriptorHeap_Release(rtvs);
		if (list) ID3D12GraphicsCommandList_Release(list);
		if (allocator) ID3D12CommandAllocator_Release(allocator);
		if (chain3) IDXGISwapChain3_Release(chain3);
		if (chain) IDXGISwapChain1_Release(chain);
		if (factory) IDXGIFactory2_Release(factory);
		if (queue) ID3D12CommandQueue_Release(queue);
		if (event) CloseHandle(event);
		if (window) DestroyWindow(window);
		ID3D12Device_Release(device);
	}
	if (!corner) run_corner_phase(dir);
out:
	if (!corner) DeleteFileW(host.answer);
	remove(host.settings);
	{
		char live[1200];
		snprintf(live, sizeof live, "%s.live", host.settings);
		remove(live);
	}
	if (skipped && !failures) return 77;
	printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "ok", failures);
	return failures ? 1 : 0;
}
