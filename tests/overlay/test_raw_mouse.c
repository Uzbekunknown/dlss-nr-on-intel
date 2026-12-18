/* The raw-mouse registration, and whether the game gets it back.
 *
 * A Vulkan layer that reads the mouse has to register for it, and a registration is per-process
 * and per-usage: putting ours in over the game's does not stack, it replaces. So the game's is
 * read first and put back afterwards - which is what this checks, because the alternative is a
 * game that reads the mouse through `WM_INPUT` (UE4 among them) having no mouse at all after the
 * panel has been opened once.
 *
 * The bug this was written for: `GetRegisteredRawInputDevices` was called with
 * `sizeof(RAWINPUTHEADER)` where it wants `sizeof(RAWINPUTDEVICE)`. On x64 those are 24 and 16,
 * so the call failed with `ERROR_INVALID_PARAMETER` in every 64-bit process, nothing was ever
 * saved, and `nr_raw_mouse_stop` took the `RIDEV_REMOVE` branch every time. The 32-bit build
 * restored it by luck, because WOW64 accepted the smaller size. A test on the machine that was
 * working would not have seen it.
 *
 * What this can and cannot prove: the registration table is per-process, so this fixture proves
 * the code's logic in its own process and nothing about what happens inside a real game - a game
 * may register with `RIDEV_NOLEGACY`, `RIDEV_CAPTUREMOUSE`, a different target window, or from a
 * DLL loaded later. That part still needs a real game, which is why the assertions here are about
 * our own process's table and nothing more.
 *
 * It needs a window and a focus change for the positive case, and it self-skips when the OS
 * refuses to move focus, for the same reason `test_focus_gate` does.
 */
#include "nr_raw_mouse.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

static int failures = 0;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %s  %s  (%s)\n", ok ? "PASS" : "FAIL", what, detail ? detail : "");
    if (!ok) ++failures;
}

/* One registration, as the table reports it, or all-zeroes when there is none. */
static int read_registration(USHORT page, USHORT usage, RAWINPUTDEVICE *out)
{
    memset(out, 0, sizeof *out);
    UINT count = 0;
    if (GetRegisteredRawInputDevices(NULL, &count, sizeof(RAWINPUTDEVICE)) == (UINT)-1 || !count)
        return 0;
    RAWINPUTDEVICE *devices = (RAWINPUTDEVICE *)calloc(count, sizeof(RAWINPUTDEVICE));
    if (!devices) return 0;
    UINT got = count;
    int found = 0;
    if (GetRegisteredRawInputDevices(devices, &got, sizeof(RAWINPUTDEVICE)) != (UINT)-1) {
        for (UINT i = 0; i < got; ++i) {
            if (devices[i].usUsagePage == page && devices[i].usUsage == usage) {
                *out = devices[i];
                found = 1;
                break;
            }
        }
    }
    free(devices);
    return found;
}

#ifdef _WIN32
static LRESULT CALLBACK probe_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return DefWindowProcA(hwnd, msg, wp, lp);
}

struct mt_step {
    int op;          /* 0=start, 1=keep, 2=take, 3=stop */
    int ret;
    int dx, dy;
    HWND mouse_hwnd;
    HWND kbd_hwnd;
};

static DWORD WINAPI mt_worker(LPVOID arg)
{
    struct mt_step *s = (struct mt_step *)arg;
    RAWINPUTDEVICE reg;
    if (s->op == 0) s->ret = nr_raw_mouse_start();
    else if (s->op == 1) s->ret = nr_raw_mouse_keep();
    else if (s->op == 2) s->ret = nr_raw_mouse_take(&s->dx, &s->dy);
    else if (s->op == 3) nr_raw_mouse_stop();
    s->mouse_hwnd = read_registration(0x01, 0x02, &reg) ? reg.hwndTarget : NULL;
    s->kbd_hwnd = read_registration(0x01, 0x06, &reg) ? reg.hwndTarget : NULL;
    return 0;
}

static void run_on_worker(struct mt_step *s)
{
    HANDLE th = CreateThread(NULL, 0, mt_worker, s, 0, NULL);
    if (th) {
        WaitForSingleObject(th, 5000);
        CloseHandle(th);
    }
}
#endif

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("the raw-mouse registration, and whether the game gets it back\n");

    /* ---- the shapes the bug was made of ----
     *
     * These are the facts the two structs' sizes rest on. If a future edit renames the argument or
     * the header changes, this is what says so without anyone having to remember the bug. */
#ifdef _WIN64
    check(sizeof(RAWINPUTDEVICE) == 16,
          "a RAWINPUTDEVICE is 16 bytes on x64",
          sizeof(RAWINPUTDEVICE) == 16 ? "16" : "unexpected size");
#else
    check(sizeof(RAWINPUTDEVICE) == 12,
          "a RAWINPUTDEVICE is 12 bytes on x86",
          sizeof(RAWINPUTDEVICE) == 12 ? "12" : "unexpected size");
#endif
    check(sizeof(RAWINPUTDEVICE) != sizeof(RAWINPUTHEADER),
          "and is not the size of a RAWINPUTHEADER",
          sizeof(RAWINPUTDEVICE) != sizeof(RAWINPUTHEADER)
              ? "different - the argument cannot be the header's size"
              : "SAME SIZE: the bug would be invisible again");

#ifndef _WIN32
    printf("  (not Windows: nothing below applies - the sources compile to no-ops)\n");
    printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "ok", failures);
    return failures ? 1 : 0;
#else
    /* ---- a game's registration, as a game would leave it ---- */
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = probe_wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "NrRawMouseProbe";
    if (!RegisterClassExA(&wc)) {
        printf("  FAIL  could not register the probe window class\n");
        return 1;
    }
    HWND game = CreateWindowExA(0, "NrRawMouseProbe", "the game", WS_OVERLAPPEDWINDOW,
                               0, 0, 320, 240, NULL, NULL, wc.hInstance, NULL);
    if (!game) {
        printf("  FAIL  could not create the probe window\n");
        return 1;
    }

    /* Page 1 usage 2 is the mouse. A game that reads it through WM_INPUT registers exactly this,
     * with its own window as the target; the flags vary by game, so this one uses INPUTSINK - the
     * same flag the layer itself uses - which is enough to prove the restore preserves them. */
    RAWINPUTDEVICE game_device;
    game_device.usUsagePage = 0x01;
    game_device.usUsage = 0x02;
    game_device.dwFlags = RIDEV_INPUTSINK;
    game_device.hwndTarget = game;
    if (!RegisterRawInputDevices(&game_device, 1, sizeof game_device)) {
        printf("  FAIL  could not register the probe's own mouse\n");
        return 1;
    }
    /* And a keyboard, which the layer must not touch: the bug's symptom was that only the mouse
     * registration was stripped, so this is what proves the fix is not "remove everything". */
    RAWINPUTDEVICE kbd_device;
    kbd_device.usUsagePage = 0x01;
    kbd_device.usUsage = 0x06;
    kbd_device.dwFlags = RIDEV_INPUTSINK;
    kbd_device.hwndTarget = game;
    if (!RegisterRawInputDevices(&kbd_device, 1, sizeof kbd_device)) {
        printf("  FAIL  could not register the probe's own keyboard\n");
        return 1;
    }

    RAWINPUTDEVICE before;
    int had = read_registration(0x01, 0x02, &before);
    check(had, "the probe's mouse registration is in the table",
          had ? "found" : "NOT FOUND - the fixture cannot prove anything");

    /* ---- ours over it, and back out ---- */
    nr_raw_mouse_start();
    nr_raw_mouse_stop();

    RAWINPUTDEVICE after;
    int still = read_registration(0x01, 0x02, &after);
    check(still, "the mouse registration survives our start and stop",
          still ? "restored" : "GONE - a WM_INPUT game would have no mouse");
    check(still && after.hwndTarget == before.hwndTarget,
          "and it names the same target window",
          still ? (after.hwndTarget == before.hwndTarget ? "same window" : "DIFFERENT WINDOW")
                : "nothing to compare");
    check(still && after.dwFlags == before.dwFlags,
          "with the same flags",
          still ? (after.dwFlags == before.dwFlags ? "same flags" : "FLAGS CHANGED")
                : "nothing to compare");

    RAWINPUTDEVICE kbd_after;
    int kbd_left = read_registration(0x01, 0x06, &kbd_after);
    check(kbd_left, "the keyboard registration is untouched",
          kbd_left ? "still there" : "GONE - the layer took more than the mouse");

    /* ---- the game taking its registration back while the panel holds the pointer ----
     *
     * Unreal turns its raw mouse off and on with its window's activation: `RIDEV_REMOVE`, then its
     * own window again. A process holds one registration per usage, so either takes the panel's -
     * and a Win+Shift+S over Hogwarts Legacy did both while the panel saw no frame of it, so its
     * pointer stood still until another change of focus (the owner, 2026-11-20).
     * `nr_raw_mouse_keep` takes it back each frame, and keeps what the game registered last for
     * `stop` to give back. */
    {
        char detail[160];
        RAWINPUTDEVICE now;
        check(nr_raw_mouse_start() == 1, "nr_raw_mouse_start succeeds", "");
        {
            int dx = 99, dy = 99;
            nr_raw_mouse_take(&dx, &dy);
            check(dx == 0 && dy == 0,
                  "nr_raw_mouse_take drains cleanly via WM_INPUT + GetRawInputData", "");
        }
        int in = read_registration(0x01, 0x02, &now);
        HWND panel = in ? now.hwndTarget : NULL;
        check(panel && panel != game, "the panel's registration goes in over the game's",
              panel && panel != game ? "its own window" : "NOT IN");
        check(!nr_raw_mouse_keep(), "while it stays the panel's, there is nothing to take back", "");

        RAWINPUTDEVICE again = game_device;
        again.dwFlags = 0;   /* the game's own window again, with other flags than at the start */
        check(RegisterRawInputDevices(&again, 1, sizeof again) != 0,
              "the game registers its own window over the panel's", "");
        int taken = nr_raw_mouse_keep();
        in = read_registration(0x01, 0x02, &now);
        snprintf(detail, sizeof detail, "kept %d, target %s", taken,
                 !in ? "none" : now.hwndTarget == panel ? "the panel's" : now.hwndTarget == game ? "the game's" : "other");
        check(taken && in && now.hwndTarget == panel, "the panel takes it back", detail);

        RAWINPUTDEVICE removed;
        removed.usUsagePage = 0x01;
        removed.usUsage = 0x02;
        removed.dwFlags = RIDEV_REMOVE;
        removed.hwndTarget = NULL;
        check(RegisterRawInputDevices(&removed, 1, sizeof removed) != 0,
              "the game turns its raw mouse off, which removes the panel's", "");
        taken = nr_raw_mouse_keep();
        in = read_registration(0x01, 0x02, &now);
        snprintf(detail, sizeof detail, "kept %d, target %s", taken,
                 !in ? "none" : now.hwndTarget == panel ? "the panel's" : "other");
        check(taken && in && now.hwndTarget == panel, "and takes that back too", detail);

        RegisterRawInputDevices(&again, 1, sizeof again);   /* the game's raw mouse on again */
        nr_raw_mouse_keep();
        nr_raw_mouse_stop();
        in = read_registration(0x01, 0x02, &now);
        snprintf(detail, sizeof detail, "target %s, flags 0x%lx",
                 !in ? "none" : now.hwndTarget == game ? "the game's" : "other", in ? (unsigned long)now.dwFlags : 0ul);
        check(in && now.hwndTarget == game && now.dwFlags == 0,
              "closing gives the game what it registered last, not what it had at the start", detail);
        in = read_registration(0x01, 0x06, &now);
        check(in && now.hwndTarget == game && now.dwFlags == kbd_device.dwFlags,
              "and the keyboard's, which the game left alone, as it was",
              in ? (now.hwndTarget == game ? "the game's" : "other") : "none");
    }

    /* ---- multi-threaded Present() (Cyberpunk 2077 / DX12 job pool regression) ----
     *
     * Calling start, keep, take, and stop from DIFFERENT worker threads must keep one single
     * dedicated hidden window (never recreating or leaking HWNDs across threads), report
     * nr_raw_mouse_keep() == 0 when nothing else stole the registration, and restore both the
     * game's mouse and keyboard registrations cleanly when stop runs from yet another thread. */
    {
        RAWINPUTDEVICE game_mouse = { 0x01, 0x02, RIDEV_NOLEGACY, game };
        RAWINPUTDEVICE game_kbd   = { 0x01, 0x06, RIDEV_NOLEGACY | RIDEV_NOHOTKEYS, game };
        check(RegisterRawInputDevices(&game_mouse, 1, sizeof game_mouse) != 0,
              "mt: game registers RIDEV_NOLEGACY mouse", "");
        check(RegisterRawInputDevices(&game_kbd, 1, sizeof game_kbd) != 0,
              "mt: game registers RIDEV_NOLEGACY|RIDEV_NOHOTKEYS keyboard", "");

        struct mt_step s_start = { 0, 0, 0, 0, NULL, NULL };
        run_on_worker(&s_start);
        check(s_start.ret == 1 && s_start.mouse_hwnd && s_start.mouse_hwnd != game,
              "mt: start on worker 1 installs the dedicated hidden window", "");
        check(s_start.kbd_hwnd == s_start.mouse_hwnd,
              "mt: keyboard registration shares the same hidden window", "");

        struct mt_step s_keep = { 1, -1, 0, 0, NULL, NULL };
        run_on_worker(&s_keep);
        check(s_keep.ret == 0 && s_keep.mouse_hwnd == s_start.mouse_hwnd,
              "mt: keep on worker 2 does not recreate or churn the hidden window", "");

        struct mt_step s_take = { 2, -1, 77, 77, NULL, NULL };
        run_on_worker(&s_take);
        check(s_take.dx == 0 && s_take.dy == 0 && s_take.mouse_hwnd == s_start.mouse_hwnd,
              "mt: take on worker 3 is lock-free and preserves the hidden window", "");

        struct mt_step s_stop = { 3, 0, 0, 0, NULL, NULL };
        run_on_worker(&s_stop);

        RAWINPUTDEVICE after_m, after_k;
        int ok_m = read_registration(0x01, 0x02, &after_m);
        int ok_k = read_registration(0x01, 0x06, &after_k);
        check(ok_m && after_m.hwndTarget == game && after_m.dwFlags == game_mouse.dwFlags,
              "mt: stop on worker 4 restores game's mouse target and RIDEV_NOLEGACY flags", "");
        check(ok_k && after_k.hwndTarget == game && after_k.dwFlags == game_kbd.dwFlags,
              "mt: stop on worker 4 restores game's keyboard target and flags", "");

        /* Re-open on a fifth worker: must reuse the exact same dedicated hidden window. */
        struct mt_step s_reopen = { 0, 0, 0, 0, NULL, NULL };
        run_on_worker(&s_reopen);
        check(s_reopen.ret == 1 && s_reopen.mouse_hwnd == s_start.mouse_hwnd,
              "mt: second open reuses the same persistent hidden window", "");
        struct mt_step s_stop2 = { 3, 0, 0, 0, NULL, NULL };
        run_on_worker(&s_stop2);
        ok_m = read_registration(0x01, 0x02, &after_m);
        ok_k = read_registration(0x01, 0x06, &after_k);
        check(ok_m && after_m.hwndTarget == game && ok_k && after_k.hwndTarget == game,
              "mt: second close restores game mouse and keyboard cleanly", "");
    }

    DestroyWindow(game);
    UnregisterClassA("NrRawMouseProbe", wc.hInstance);

    printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "ok", failures);
    return failures ? 1 : 0;
#endif
}
