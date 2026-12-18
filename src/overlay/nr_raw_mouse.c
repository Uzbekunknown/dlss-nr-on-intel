/* Raw mouse movement, for a panel that pins the system cursor.
 *
 * See nr_raw_mouse.h. The short version: once `ClipCursor` holds the cursor inside a one-pixel
 * box, `GetCursorPos` cannot report movement - it returns the box. The movement still arrives as
 * raw input, which is independent of where the cursor is being held, and that is what this reads.
 * The keyboard's registration is taken with it, so a game that reads its keys as raw input gets
 * none while the panel has them (nr_input_guard.h).
 *
 * Why a dedicated message-pump thread owns the hidden window:
 *   1. `GetRawInputBuffer` is broken under 32-bit WOW64: Windows writes 64-bit RAWINPUT structs
 *      (24-byte RAWINPUTHEADER) into a 32-bit caller's buffer, shifting RAWMOUSE by +8 bytes so
 *      header.wParam (RIM_INPUTSINK == 1) lands on mouse.usFlags (MOUSE_MOVE_ABSOLUTE == 1) and
 *      every movement in 32-bit games (e.g. DOA5 LR via DXVK) is dropped. `WM_INPUT` +
 *      `GetRawInputData` is properly WOW64-thunked on all Windows versions.
 *   2. Multi-threaded DX12 engines (e.g. Cyberpunk 2077 / REDengine 4) call `Present()` from a
 *      job/render thread pool rather than a single fixed thread. Creating `g_window` on whichever
 *      thread called `Present()` either strands `WM_INPUT` on another thread's queue or leaks
 *      unpumped `WS_POPUP` windows and drops deltas on every thread switch.
 *
 * A single pinned background thread owns one hidden window for the lifetime of the process, pumps
 * `WM_INPUT` via `GetMessageW` + `GetRawInputData`, and accumulates relative deltas atomically.
 * `nr_raw_mouse_take` is then lock-free and thread-agnostic from any presenting thread.
 */
#include "nr_raw_mouse.h"

#ifdef _WIN32

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

#define WM_NR_RAW_DRAIN (WM_APP + 1)

static SRWLOCK g_lock = SRWLOCK_INIT;
static HWND g_window;
static HANDLE g_thread;
static HANDLE g_ready_event;
static int g_registered;
static volatile LONG g_active;
static volatile LONG g_pending_x;
static volatile LONG g_pending_y;

/* Read one WM_INPUT packet through GetRawInputData (WOW64-safe on 32-bit and native on 64-bit). */
static void consume_raw_input(HRAWINPUT hraw)
{
    if (!hraw) return;
    union {
        RAWINPUT raw;
        BYTE bytes[128];
    } stack_buf;
    UINT size = (UINT)sizeof stack_buf;
    UINT got = GetRawInputData(hraw, RID_INPUT, stack_buf.bytes, &size, sizeof(RAWINPUTHEADER));
    const RAWINPUT *input = NULL;
    BYTE *heap_buf = NULL;
    if (got != (UINT)-1) {
        if (got < sizeof(RAWINPUTHEADER)) return;
        input = &stack_buf.raw;
    } else if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        UINT needed = 0;
        if (GetRawInputData(hraw, RID_INPUT, NULL, &needed, sizeof(RAWINPUTHEADER)) != 0 ||
            needed < sizeof(RAWINPUTHEADER))
            return;
        heap_buf = (BYTE *)HeapAlloc(GetProcessHeap(), 0, needed);
        if (!heap_buf) return;
        size = needed;
        got = GetRawInputData(hraw, RID_INPUT, heap_buf, &size, sizeof(RAWINPUTHEADER));
        if (got == (UINT)-1 || got < sizeof(RAWINPUTHEADER)) {
            HeapFree(GetProcessHeap(), 0, heap_buf);
            return;
        }
        input = (const RAWINPUT *)heap_buf;
    } else {
        return;
    }

    if (input->header.dwType == RIM_TYPEMOUSE) {
        const RAWMOUSE *mouse = &input->data.mouse;
        /* `MOUSE_MOVE_ABSOLUTE` is a tablet or a remote session: those coordinates are not
         * deltas, and adding them would fling the pointer across the picture. */
        if ((mouse->usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
            if (mouse->lLastX) InterlockedExchangeAdd(&g_pending_x, mouse->lLastX);
            if (mouse->lLastY) InterlockedExchangeAdd(&g_pending_y, mouse->lLastY);
        }
    }
    if (heap_buf) HeapFree(GetProcessHeap(), 0, heap_buf);
}

static LRESULT CALLBACK nr_raw_mouse_proc(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    if (msg == WM_INPUT) {
        if (InterlockedCompareExchange(&g_active, 0, 0))
            consume_raw_input((HRAWINPUT)l);
        return DefWindowProcW(h, msg, w, l);
    }
    if (msg == WM_NR_RAW_DRAIN) {
        MSG m;
        while (PeekMessageW(&m, h, WM_INPUT, WM_INPUT, PM_REMOVE))
            DefWindowProcW(m.hwnd, m.message, m.wParam, m.lParam);
        return 1;
    }
    return DefWindowProcW(h, msg, w, l);
}

static DWORD WINAPI raw_mouse_thread(LPVOID param)
{
    HINSTANCE hinst = param ? (HINSTANCE)param : GetModuleHandleW(NULL);

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = nr_raw_mouse_proc;
    wc.hInstance = hinst;
    wc.lpszClassName = L"DLSSNRRawMouse";
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        if (g_ready_event) SetEvent(g_ready_event);
        return 0;
    }

    /* A hidden top-level popup window owned solely by this pumped thread: never shown, never
     * activated, excluded from Alt+Tab, and responsive to all desktop broadcasts. */
    HWND w = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                             L"DLSSNRRawMouse", L"", WS_POPUP,
                             0, 0, 0, 0, NULL, NULL, hinst, NULL);
    g_window = w;
    MemoryBarrier();
    if (g_ready_event) SetEvent(g_ready_event);
    if (!w) return 0;

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        DispatchMessageW(&msg);
    }
    return 0;
}

/* Must be called with `g_lock` held exclusively. */
static int ensure_window_locked(void)
{
    if (g_window && IsWindow(g_window)) return 1;

    /* Pin this module so the dedicated message-pump thread and its window procedure can never
     * outlive an unloaded Vulkan layer or proxy DLL. */
    HMODULE self = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       (LPCWSTR)(uintptr_t)&raw_mouse_thread, &self);

    if (g_thread) {
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    if (g_ready_event) {
        CloseHandle(g_ready_event);
        g_ready_event = NULL;
    }
    g_window = NULL;

    g_ready_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_ready_event) return 0;

    g_thread = CreateThread(NULL, 0, raw_mouse_thread, (LPVOID)self, 0, NULL);
    if (!g_thread) {
        CloseHandle(g_ready_event);
        g_ready_event = NULL;
        return 0;
    }

    WaitForSingleObject(g_ready_event, 5000);
    return (g_window && IsWindow(g_window)) ? 1 : 0;
}

/* The game's own registrations for the mouse (usage page 1, usage 2) and the keyboard (usage 6),
 * if it has them.
 *
 * A process holds ONE registration per usage: registering here REPLACES the game's, and a plain
 * `RIDEV_REMOVE` on the way out would leave the game with none - a game that reads the mouse
 * through `WM_INPUT` (most do, UE4 and REDengine among them) has no mouse after the panel has been
 * opened once. So the game's registration is read before ours goes in, and put back, target window
 * and flags, when ours comes out. PR #20 review, item 1.
 *
 * The keyboard's is taken too since 2026-10-31, and there replacing the game's is the point: while
 * ours is in, the game's raw keys go to our window, where the dedicated thread drains and discards
 * them so a game that reads its keyboard as raw input - by `WM_INPUT`, `GetRawInputBuffer`, or
 * DirectInput8 (`DIEmWin`) - does not act on what is typed into the panel. -1 in `g_have_saved` is
 * a registration of ours that did not go in, with nothing to put back. */
#define RAW_MOUSE 0
#define RAW_KEYBOARD 1
static const USHORT   g_usage[2] = { 0x02, 0x06 };
static RAWINPUTDEVICE g_saved_device[2];
static int            g_have_saved[2];

/* The game's own registration, read before ours goes in so it can be put back.
 *
 * **`cbSize` is `sizeof(RAWINPUTDEVICE)`, not `sizeof(RAWINPUTHEADER)`.** On x64 those are 16 vs
 * 24 bytes; passing the header's size failed with `ERROR_INVALID_PARAMETER` in every 64-bit game.
 *
 * **Never saves our own `g_window`:** if our window is still in the table for any reason, the
 * previously saved game registration is preserved instead of being overwritten with `g_window`. */
static void save_game_registration(int which)
{
    UINT count = 0;
    if (GetRegisteredRawInputDevices(NULL, &count, sizeof(RAWINPUTDEVICE)) == (UINT)-1)
        return;
    if (!count) {
        g_have_saved[which] = 0;
        return;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        RAWINPUTDEVICE *devices = (RAWINPUTDEVICE *)HeapAlloc(GetProcessHeap(), 0,
                                                             count * sizeof(RAWINPUTDEVICE));
        if (!devices) return;
        UINT got = count;
        if (GetRegisteredRawInputDevices(devices, &got, sizeof(RAWINPUTDEVICE)) != (UINT)-1) {
            int found = 0;
            for (UINT i = 0; i < got && i < count; ++i) {
                if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == g_usage[which]) {
                    found = 1;
                    if (devices[i].hwndTarget != g_window) {
                        g_saved_device[which] = devices[i];
                        g_have_saved[which] = 1;
                    }
                    break;
                }
            }
            if (!found) g_have_saved[which] = 0;
            HeapFree(GetProcessHeap(), 0, devices);
            return;
        }
        HeapFree(GetProcessHeap(), 0, devices);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return;   /* a real failure: give up */
        count *= 2;                                               /* more devices: ask for more room */
    }
}

int nr_raw_mouse_start(void)
{
    AcquireSRWLockExclusive(&g_lock);
    if (g_registered) {
        ReleaseSRWLockExclusive(&g_lock);
        return 1;
    }
    if (!ensure_window_locked()) {
        ReleaseSRWLockExclusive(&g_lock);
        return 0;
    }

    InterlockedExchange(&g_active, 0);
    save_game_registration(RAW_MOUSE);
    save_game_registration(RAW_KEYBOARD);

    RAWINPUTDEVICE device;
    device.usUsagePage = 0x01;
    device.usUsage = 0x02;
    device.dwFlags = RIDEV_INPUTSINK;   /* also while the game, not us, is foreground */
    device.hwndTarget = g_window;
    if (!RegisterRawInputDevices(&device, 1, sizeof device)) {
        g_have_saved[RAW_MOUSE] = 0;
        g_have_saved[RAW_KEYBOARD] = 0;
        ReleaseSRWLockExclusive(&g_lock);
        return 0;
    }
    /* The keyboard's too, so the game's raw keys come here while the panel is open. Not fatal when
     * it fails: the pointer works without it, and the window's messages are held either way. */
    device.usUsage = 0x06;
    if (!RegisterRawInputDevices(&device, 1, sizeof device)) g_have_saved[RAW_KEYBOARD] = -1;

    /* Movement queued before the panel opened belongs to the game's last frames, not to the
     * pointer. Draining it on the dedicated thread keeps the pointer from lurching on frame 1. */
    {
        DWORD_PTR ignored = 0;
        SendMessageTimeoutW(g_window, WM_NR_RAW_DRAIN, 0, 0,
                            SMTO_ABORTIFHUNG | SMTO_BLOCK, 100, &ignored);
    }
    InterlockedExchange(&g_pending_x, 0);
    InterlockedExchange(&g_pending_y, 0);
    g_registered = 1;
    InterlockedExchange(&g_active, 1);
    ReleaseSRWLockExclusive(&g_lock);
    return 1;
}

/* Whether ours is still the process's registration for `usage`: the one whose target is our window.
 * 0 when another window holds it, or nothing does. */
static int ours_in_place(USHORT usage)
{
    RAWINPUTDEVICE local[16];
    RAWINPUTDEVICE *devices = local;
    UINT count = (UINT)(sizeof local / sizeof local[0]);
    UINT got = GetRegisteredRawInputDevices(devices, &count, sizeof(RAWINPUTDEVICE));
    if (got == (UINT)-1) {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || !count) return 1;   /* cannot tell: leave it */
        devices = (RAWINPUTDEVICE *)HeapAlloc(GetProcessHeap(), 0, count * sizeof(RAWINPUTDEVICE));
        if (!devices) return 1;
        got = GetRegisteredRawInputDevices(devices, &count, sizeof(RAWINPUTDEVICE));
        if (got == (UINT)-1) {
            HeapFree(GetProcessHeap(), 0, devices);
            return 1;
        }
    }
    int ours = 0;
    for (UINT i = 0; i < got; ++i)
        if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == usage) {
            ours = devices[i].hwndTarget == g_window;
            break;
        }
    if (devices != local) HeapFree(GetProcessHeap(), 0, devices);
    return ours;
}

int nr_raw_mouse_keep(void)
{
    AcquireSRWLockExclusive(&g_lock);
    if (!g_registered) {
        ReleaseSRWLockExclusive(&g_lock);
        return 0;
    }
    if (!ensure_window_locked()) {
        ReleaseSRWLockExclusive(&g_lock);
        return 0;
    }
    int taken = 0;
    for (int which = RAW_MOUSE; which <= RAW_KEYBOARD; ++which) {
        if (g_have_saved[which] < 0) continue;          /* ours never went in for this one */
        if (ours_in_place(g_usage[which])) continue;
        /* The game registered over ours, or removed it: Unreal turns its high-precision mouse off
         * and on with its window's activation (`RIDEV_REMOVE`, then its own window), and a
         * Win+Shift+S over the game did exactly that while the panel saw no frame of it - the
         * panel's pointer stood still, and the game, whose WM_INPUT the panel holds, did not move
         * either, until another change of focus (the owner, Hogwarts Legacy, 2026-11-20). What the
         * game registered last is what it gets back when the panel lets go. */
        save_game_registration(which);
        RAWINPUTDEVICE device;
        device.usUsagePage = 0x01;
        device.usUsage = g_usage[which];
        device.dwFlags = RIDEV_INPUTSINK;
        device.hwndTarget = g_window;
        if (RegisterRawInputDevices(&device, 1, sizeof device)) taken = 1;
        else if (which == RAW_KEYBOARD) g_have_saved[RAW_KEYBOARD] = -1;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return taken;
}

void nr_raw_mouse_stop(void)
{
    AcquireSRWLockExclusive(&g_lock);
    if (!g_registered) {
        ReleaseSRWLockExclusive(&g_lock);
        return;
    }
    InterlockedExchange(&g_active, 0);
    for (int which = RAW_MOUSE; which <= RAW_KEYBOARD; ++which) {
        if (g_have_saved[which] < 0) {   /* ours never went in: nothing to put back */
            g_have_saved[which] = 0;
            continue;
        }
        RAWINPUTDEVICE device;
        if (g_have_saved[which]) {
            /* The game had its own registration: put it back exactly as it was - same target
             * window, same flags - rather than removing it. A REMOVE here is what would strip a
             * WM_INPUT game of its mouse. A restore can fail if the game's target window died while
             * the panel was open; nothing recoverable is left either way, and the state is cleared
             * regardless. */
            device = g_saved_device[which];
        } else {
            device.usUsagePage = 0x01;
            device.usUsage = g_usage[which];
            device.dwFlags = RIDEV_REMOVE;
            device.hwndTarget = NULL;
        }
        /* The restore is the whole point of this file, so a failure to restore is worth a line. */
        if (!RegisterRawInputDevices(&device, 1, sizeof device))
            fprintf(stderr, "[dlss-nr] raw %s: could not put the game's registration back "
                            "(err %lu); a WM_INPUT game may have no %s until restarted\n",
                    which == RAW_MOUSE ? "mouse" : "keyboard", GetLastError(),
                    which == RAW_MOUSE ? "mouse" : "keyboard");
        g_have_saved[which] = 0;
    }
    g_registered = 0;
    InterlockedExchange(&g_pending_x, 0);
    InterlockedExchange(&g_pending_y, 0);
    ReleaseSRWLockExclusive(&g_lock);
}

int nr_raw_mouse_take(int *dx, int *dy)
{
    LONG x = 0, y = 0;
    if (InterlockedCompareExchange(&g_active, 0, 0)) {
        x = InterlockedExchange(&g_pending_x, 0);
        y = InterlockedExchange(&g_pending_y, 0);
    }
    if (dx) *dx = (int)x;
    if (dy) *dy = (int)y;
    return (x != 0 || y != 0);
}

#else /* not Windows */

int nr_raw_mouse_start(void) { return 0; }
int nr_raw_mouse_keep(void) { return 0; }
void nr_raw_mouse_stop(void) { }
int nr_raw_mouse_take(int *dx, int *dy) { if (dx) *dx = 0; if (dy) *dy = 0; return 0; }

#endif /* _WIN32 */
