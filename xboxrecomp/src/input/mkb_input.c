/*
 * mkb_input.c -- mouse + keyboard as a virtual Xbox gamepad.
 *
 * A hidden window on its own thread registers for Raw Input with
 * RIDEV_INPUTSINK, so mouse deltas and key presses arrive whether or
 * not the game's own window is the one with focus, and no matter which
 * window the runtime happens to present through (the GDI debug window,
 * the FMV window, a D3D11 swap chain -- the input layer should not
 * have to care).
 *
 * The poll side drains the accumulated deltas and turns them into a
 * stick deflection that is proportional to the movement since the last
 * poll: the title integrates deflection over its own frame, so the
 * total rotation comes out proportional to total mouse travel at any
 * frame rate, which is the property mouse aim has to keep.
 *
 * Small movements get a floor of RECOMP_MKB_DZ of full throw, because
 * every console title applies its own dead zone to the stick, and a
 * mouse correction smaller than it would be silently eaten.
 */

/* Raw input needs a modern _WIN32_WINNT; the toolkit's platform header
 * includes windows.h first, so these have to land before anything else. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WINVER
#define WINVER 0x0601
#endif
#define _CRT_SECURE_NO_WARNINGS

#include "mkb_input.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ---- configuration ----------------------------------------------------- */

typedef struct {
    double sens;        /* multiplier on the aim deflection          */
    double dz;          /* assumed game deadzone, 0..1               */
    double acc;         /* aim acceleration exponent, 1 = linear     */
    long   full;        /* mouse counts for full throw, per poll     */
    int    invert_y;    /* invert the vertical aim axis              */
    int    swap_sticks; /* mouse aims with the left stick instead    */
} MkbConfig;

static MkbConfig s_cfg = { 1.0, 0.28, 1.0, 6, 0, 0 };

/* One "key=value" line; returns 1 when the key was recognised. */
static int mkb_apply_kv(const char *key, const char *val)
{
    double d;
    long   l;

    if (!strcmp(key, "sens")) {
        d = strtod(val, NULL); if (d > 0.0 && d < 100.0) s_cfg.sens = d;
    } else if (!strcmp(key, "dz")) {
        d = strtod(val, NULL); if (d >= 0.0 && d < 0.9) s_cfg.dz = d;
    } else if (!strcmp(key, "acc")) {
        d = strtod(val, NULL); if (d > 0.0 && d < 10.0) s_cfg.acc = d;
    } else if (!strcmp(key, "full")) {
        l = strtol(val, NULL, 0); if (l > 0 && l < 1000) s_cfg.full = l;
    } else if (!strcmp(key, "invert_y")) {
        s_cfg.invert_y = atoi(val) != 0;
    } else if (!strcmp(key, "swap_sticks")) {
        s_cfg.swap_sticks = atoi(val) != 0;
    } else {
        return 0;
    }
    return 1;
}

static void mkb_load_config(void)
{
    static const char *kv[] = {
        "RECOMP_MKB_SENS", "sens",
        "RECOMP_MKB_DZ",   "dz",
        "RECOMP_MKB_ACC",  "acc",
        "RECOMP_MKB_FULL", "full",
        "RECOMP_MKB_INVERT_Y",  "invert_y",
        "RECOMP_MKB_SWAP_STICKS", "swap_sticks",
        NULL
    };
    char path[MAX_PATH];
    const char *ini;
    DWORD n;
    FILE *f;
    int i;

    for (i = 0; kv[i]; i += 2) {
        const char *v = getenv(kv[i]);
        if (v && *v)
            mkb_apply_kv(kv[i + 1], v);
    }
    {
        const char *cap = getenv("RECOMP_MKB_CAPTURE");
        if (cap && *cap && *cap != '0')
            mkb_set_captured(1, "env");
    }

    ini = getenv("RECOMP_MKB_INI");
    if (ini && *ini) {
        snprintf(path, sizeof path, "%s", ini);
    } else {
        n = GetModuleFileNameA(NULL, path, sizeof path - 12);
        if (!n || n >= sizeof path - 12)
            return;
        snprintf(path + n, 12, "\\..\\mkb.ini");   /* beside the .exe */
    }
    f = fopen(path, "r");
    if (!f)
        return;
    {
        char line[128];
        while (fgets(line, sizeof line, f)) {
            char *eq = strchr(line, '=');
            char *k, *v;
            if (!eq) continue;
            *eq = 0;
            k = line; v = eq + 1;
            while (*k == ' ' || *k == '\t') k++;
            while (*v == ' ' || *v == '\t') v++;
            k[strcspn(k, " \t\r\n")] = 0;
            v[strcspn(v, " \t\r\n")] = 0;
            if (*k && *v)
                mkb_apply_kv(k, v);
        }
    }
    fclose(f);
}

/* ---- raw input thread -------------------------------------------------- */

/* Accumulators, written by the input thread and drained by the poll.
 * InterlockedExchange is the whole protocol: the input thread adds
 * with InterlockedAdd, the poll takes everything with Exchange(0). */
static volatile LONG s_dx, s_dy;
static volatile LONG s_wheel;        /* wheel steps since last poll   */
static volatile LONG s_mouse_btn;    /* 1 L, 2 R, 4 M, 8 X1, 16 X2    */
static volatile LONG s_btn_latch;    /* sub-poll click latch           */
static volatile unsigned char s_vk_down[256];
static volatile LONG s_latch_words[8]; /* sub-poll key tap latch       */

static volatile LONG s_active = 0;   /* Starts unlocked; click window or F9 to capture */
static volatile LONG s_thread_up;
static volatile HWND s_game_hwnd;
static volatile LONG s_suppress_lmb; /* Swallows the click that locks the cursor */
static volatile DWORD s_capture_click_tick;
static volatile LONG s_raw_mouse_seen;
static LONG s_abs_valid, s_abs_last_x, s_abs_last_y, s_abs_rem_x, s_abs_rem_y;
static int s_cam_hold_x;
static DWORD s_cam_tick_x;
static volatile LONG s_esc_from_capture;

#define WM_APP_MKB_CURSOR (WM_APP + 1)

/* F9 is read on the input thread, so the toggle works even while the
 * game is stalled on the poll side. */
#define MKB_TOGGLE_VK  VK_F9

static int game_is_foreground(void);

static void mkb_post_cursor_state(int captured)
{
    HWND hwnd = (HWND)InterlockedCompareExchangePointer((PVOID *)&s_game_hwnd, NULL, NULL);
    if (hwnd && IsWindow(hwnd))
        PostMessageA(hwnd, WM_APP_MKB_CURSOR, (WPARAM)(captured != 0), 0);
}

void mkb_set_hwnd(void *hwnd)
{
    InterlockedExchangePointer((PVOID *)&s_game_hwnd, hwnd);
}

int mkb_is_captured(void)
{
    return InterlockedCompareExchange(&s_active, 0, 0) != 0;
}

void mkb_clear_inputs(void)
{
    int i;
    InterlockedExchange(&s_dx, 0);
    InterlockedExchange(&s_dy, 0);
    InterlockedExchange(&s_wheel, 0);
    InterlockedExchange(&s_mouse_btn, 0);
    InterlockedExchange(&s_btn_latch, 0);
    InterlockedExchange(&s_suppress_lmb, 0);
    s_cam_hold_x = 0;
    memset((void *)s_vk_down, 0, sizeof s_vk_down);
    for (i = 0; i < 8; i++)
        InterlockedExchange(&s_latch_words[i], 0);
}

void mkb_set_captured(int captured, const char *reason)
{
    LONG want = captured ? 1 : 0;
    LONG prev = InterlockedExchange(&s_active, want);
    if (prev != want) {
        InterlockedExchange(&s_dx, 0);
        InterlockedExchange(&s_dy, 0);
        s_abs_valid = 0;
        s_abs_rem_x = 0;
        s_abs_rem_y = 0;
        if (!want) {
            InterlockedExchange(&s_mouse_btn, 0);
            InterlockedExchange(&s_btn_latch, 0);
            InterlockedExchange(&s_suppress_lmb, 0);
    s_cam_hold_x = 0;
        }
        fprintf(stderr, "  [MKB] %s%s%s%s\n",
                want ? "captured" : "released",
                reason ? " (" : "",
                reason ? reason : "",
                reason ? ")" : "");
        fflush(stderr);
        mkb_post_cursor_state((int)want);
    }
}

void mkb_capture_from_click(void)
{
    if (InterlockedCompareExchange(&s_active, 1, 0) == 0) {
        InterlockedExchange(&s_suppress_lmb, 1);
        s_capture_click_tick = GetTickCount();
        InterlockedAnd(&s_mouse_btn, ~1);
        InterlockedAnd(&s_btn_latch, ~1);
        InterlockedExchange(&s_dx, 0);
        InterlockedExchange(&s_dy, 0);
        s_abs_valid = 0;
        s_abs_rem_x = 0;
        s_abs_rem_y = 0;
        fprintf(stderr, "  [MKB] captured (click)\n");
        fflush(stderr);
    }
}

void mkb_add_mouse_delta(LONG dx, LONG dy)
{
    if (mkb_is_captured()) {
        if (dx) InterlockedAdd(&s_dx, dx);
        if (dy) InterlockedAdd(&s_dy, dy);
    }
}

int mkb_raw_mouse_seen(void)
{
    return InterlockedCompareExchange(&s_raw_mouse_seen, 0, 0) != 0;
}

static void mkb_handle_raw(HRAWINPUT h)
{
    BYTE buf[sizeof(RAWINPUT) + 64];
    UINT size = sizeof buf;
    RAWINPUT *ri = (RAWINPUT *)buf;
    int fg;

    if (GetRawInputData(h, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER))
            == (UINT)-1)
        return;

    fg = game_is_foreground();
    if (!fg) {
        if (ri->header.dwType == RIM_TYPEKEYBOARD) {
            UINT vk = ri->data.keyboard.VKey;
            if (vk && vk < 256 &&
                !(ri->data.keyboard.Message == WM_KEYDOWN ||
                  ri->data.keyboard.Message == WM_SYSKEYDOWN))
                s_vk_down[vk] = 0;
        }
        return;
    }

    if (ri->header.dwType == RIM_TYPEMOUSE) {
        const RAWMOUSE *m = &ri->data.mouse;

        if (!(m->usFlags & MOUSE_MOVE_ABSOLUTE)) {
            if (m->lLastX || m->lLastY) {
                InterlockedExchange(&s_raw_mouse_seen, 1);
                if (mkb_is_captured()) {
                    if (m->lLastX) InterlockedAdd(&s_dx, m->lLastX);
                    if (m->lLastY) InterlockedAdd(&s_dy, m->lLastY);
                }
            }
        } else {
            if (m->lLastX || m->lLastY) {
                InterlockedExchange(&s_raw_mouse_seen, 1);
                if (mkb_is_captured()) {
                    if (s_abs_valid) {
                        LONG div = (m->usFlags & MOUSE_VIRTUAL_DESKTOP) ? 32 : 48;
                        LONG adx = (m->lLastX - s_abs_last_x) + s_abs_rem_x;
                        LONG ady = (m->lLastY - s_abs_last_y) + s_abs_rem_y;
                        LONG outx = adx / div;
                        LONG outy = ady / div;
                        s_abs_rem_x = adx - outx * div;
                        s_abs_rem_y = ady - outy * div;
                        if (outx) InterlockedAdd(&s_dx, outx);
                        if (outy) InterlockedAdd(&s_dy, outy);
                    }
                    s_abs_last_x = m->lLastX;
                    s_abs_last_y = m->lLastY;
                    s_abs_valid = 1;
                }
            }
        }
        if (m->usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN) {
            if (InterlockedCompareExchange(&s_suppress_lmb, 0, 1) == 1 &&
                (GetTickCount() - s_capture_click_tick) < 150) {
                /* Do not fire on the click that locked the cursor. */
            } else if (mkb_is_captured()) {
                InterlockedOr(&s_mouse_btn, 1);
                InterlockedOr(&s_btn_latch, 1);
            }
        }
        if (m->usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP) {
            InterlockedExchange(&s_suppress_lmb, 0);
    s_cam_hold_x = 0;
            InterlockedAnd(&s_mouse_btn, ~1);
        }
        if (m->usButtonFlags & RI_MOUSE_RIGHT_BUTTON_DOWN) {
            if (mkb_is_captured()) {
                InterlockedOr(&s_mouse_btn, 2);
                InterlockedOr(&s_btn_latch, 2);
            }
        }
        if (m->usButtonFlags & RI_MOUSE_RIGHT_BUTTON_UP)
            InterlockedAnd(&s_mouse_btn, ~2);
        if (m->usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_DOWN) {
            if (mkb_is_captured()) {
                InterlockedOr(&s_mouse_btn, 4);
                InterlockedOr(&s_btn_latch, 4);
            }
        }
        if (m->usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_UP)
            InterlockedAnd(&s_mouse_btn, ~4);
        if (m->usButtonFlags & RI_MOUSE_BUTTON_4_DOWN) {
            if (mkb_is_captured()) {
                InterlockedOr(&s_mouse_btn, 8);
                InterlockedOr(&s_btn_latch, 8);
            }
        }
        if (m->usButtonFlags & RI_MOUSE_BUTTON_4_UP)
            InterlockedAnd(&s_mouse_btn, ~8);
        if (m->usButtonFlags & RI_MOUSE_BUTTON_5_DOWN) {
            if (mkb_is_captured()) {
                InterlockedOr(&s_mouse_btn, 16);
                InterlockedOr(&s_btn_latch, 16);
            }
        }
        if (m->usButtonFlags & RI_MOUSE_BUTTON_5_UP)
            InterlockedAnd(&s_mouse_btn, ~16);
        if ((m->usButtonFlags & RI_MOUSE_WHEEL) && mkb_is_captured()) {
            SHORT d = (SHORT)m->usButtonData;
            InterlockedAdd(&s_wheel, d / WHEEL_DELTA);
        }
    } else if (ri->header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD *k = &ri->data.keyboard;
        UINT vk = k->VKey;
        int down = (k->Message == WM_KEYDOWN || k->Message == WM_SYSKEYDOWN);
        int was_down = (vk && vk < 256) ? s_vk_down[vk] : 0;

        if (vk && vk < 256) {
            s_vk_down[vk] = (unsigned char)(down ? 1 : 0);
            if (down && !was_down)
                InterlockedOr(&s_latch_words[vk >> 5], 1L << (vk & 31));
        }
        if (vk == MKB_TOGGLE_VK) {
            if (down && !was_down)
                mkb_set_captured(!mkb_is_captured(), "F9");
        } else if (vk == VK_ESCAPE) {
            if (down && !was_down) {
                if (mkb_is_captured()) {
                    InterlockedExchange(&s_esc_from_capture, 1);
                    mkb_set_captured(0, "Esc");
                } else {
                    InterlockedExchange(&s_esc_from_capture, 0);
                }
            }
        }
    }
}

static LRESULT CALLBACK mkb_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_INPUT) {
        mkb_handle_raw((HRAWINPUT)l);
        return 0;
    }
    if (m == WM_CLOSE || m == WM_DESTROY)
        return 0;
    return DefWindowProcA(h, m, w, l);
}

static DWORD WINAPI mkb_thread(LPVOID unused)
{
    WNDCLASSA wc;
    HWND hwnd;
    RAWINPUTDEVICE rid[2];
    MSG msg;

    (void)unused;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc   = mkb_wndproc;
    wc.hInstance     = GetModuleHandleA(NULL);
    wc.lpszClassName = "XboxRecompMKB";
    RegisterClassA(&wc);
    /* Not visible: it exists to own the WM_INPUT delivery, nothing else. */
    hwnd = CreateWindowExA(0, "XboxRecompMKB", "mkb", WS_OVERLAPPED,
                           0, 0, 0, 0, NULL, NULL,
                           GetModuleHandleA(NULL), NULL);
    if (!hwnd) {
        fprintf(stderr, "  [MKB] window creation failed (%lu)\n",
                (unsigned long)GetLastError());
        return 0;
    }

    memset(rid, 0, sizeof rid);
    rid[0].usUsagePage = 0x01;  rid[0].usUsage = 0x02;  /* mouse     */
    rid[1].usUsagePage = 0x01;  rid[1].usUsage = 0x06;  /* keyboard  */
    rid[0].dwFlags = RIDEV_INPUTSINK;   /* deliver without focus */
    rid[1].dwFlags = RIDEV_INPUTSINK;
    rid[0].hwndTarget = hwnd;
    rid[1].hwndTarget = hwnd;
    if (!RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE))) {
        fprintf(stderr, "  [MKB] RegisterRawInputDevices failed (%lu)\n",
                (unsigned long)GetLastError());
        return 0;
    }

    InterlockedExchange(&s_thread_up, 1);
    fprintf(stderr, "  [MKB] mouse+keyboard ready (click window or F9 to capture; "
            "F9/Esc releases; sens=%.2f dz=%.2f full=%ld)\n",
            s_cfg.sens, s_cfg.dz, s_cfg.full);
    fflush(stderr);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    InterlockedExchange(&s_thread_up, 0);
    return 0;
}

/* ---- poll side --------------------------------------------------------- */

int mkb_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        /* Opt-in, like RECOMP_KEYBOARD: a keyboard silently acting as
         * player 1 is surprising when a real pad is what you meant to use.
         * RECOMP_MKB=1 turns the layer on. */
        const char *v = getenv("RECOMP_MKB");
        on = v && *v && *v != '0';
        if (on) {
            mkb_load_config();
            if (InterlockedCompareExchange(&s_thread_up, 0, 0) == 0) {
                static LONG started = 0;
                if (InterlockedCompareExchange(&started, 1, 0) == 0)
                    CloseHandle(CreateThread(NULL, 0, mkb_thread,
                                             NULL, 0, NULL));
            }
        }
    }
    return on;
}

/* The recompiled game's process is the foreground one. Raw input with
 * INPUTSINK keeps arriving while the user is in another app, and the
 * mouse must go on behaving normally there. */
static int game_is_foreground(void)
{
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (!fg)
        return 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

/* Hide and confine the pointer while captured. Aiming with raw deltas
 * does not move the pointer by itself, but Windows still moves it from
 * the same physical movement, so it would wander across the screen and
 * end up clicking other apps' title bars. */
static void mkb_manage_cursor(int capture)
{
    static int clipped;
    static unsigned long last;
    unsigned long now = GetTickCount();

    if (!capture) {
        if (clipped) {
            ClipCursor(NULL);
            clipped = 0;
        }
        return;
    }
    if (clipped && now - last < 250)
        return;
    last = now;

    {
        RECT r;
        HWND hwnd = (HWND)InterlockedCompareExchangePointer((PVOID *)&s_game_hwnd, NULL, NULL);
        if (!hwnd || !IsWindow(hwnd))
            hwnd = GetForegroundWindow();
        if (hwnd && GetClientRect(hwnd, &r)) {
            POINT tl = { r.left, r.top }, br = { r.right, r.bottom };
            ClientToScreen(hwnd, &tl);
            ClientToScreen(hwnd, &br);
            r.left = tl.x; r.top = tl.y; r.right = br.x; r.bottom = br.y;
            if (r.right > r.left && r.bottom > r.top) {
                ClipCursor(&r);
                clipped = 1;
            }
        }
    }
}

/* Radial deadzone compensation: an input radius in [0..1] comes out as
 * [dz..1], so the smallest mouse correction still clears the title's
 * own deadzone, and the response stays linear above it. */
static void mkb_aim_vector(double ax, double ay, SHORT *out_x, SHORT *out_y)
{
    double r = sqrt(ax * ax + ay * ay);
    double len, fx, fy;
    long v;

    if (r <= 0.0) { *out_x = 0; *out_y = 0; return; }
    if (r > 1.0) r = 1.0;
    len = s_cfg.dz + (1.0 - s_cfg.dz) * pow(r, s_cfg.acc);
    len *= s_cfg.sens;
    if (len > 1.0) len = 1.0;
    fx = ax * len / sqrt(ax * ax + ay * ay);
    fy = ay * len / sqrt(ax * ax + ay * ay);
    v = (long)(fx * 32767.0);
    *out_x = (SHORT)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    v = (long)(fy * 32767.0);
    *out_y = (SHORT)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

#define MK_VK(k)  ((unsigned)(k) < 256 && (s_vk_down[(k)] || (latch[(k) >> 5] & (1L << ((k) & 31)))))

int mkb_merge(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    SHORT aim_x = 0, aim_y = 0, mov_x = 0, mov_y = 0;
    WORD b = 0;
    BYTE analog[8];
    LONG dx, dy, wheel, btn, latch[8];
    int any = 0, i, captured;
    static DWORD packet;

    if (!pState || dwPort != 0 || !mkb_enabled())
        return 0;
    if (!s_thread_up)
        return 0;

    /* Foreground gate: while the user is elsewhere the mouse belongs to
     * whoever has it, and the game should read a pad at rest. */
    if (!game_is_foreground()) {
        mkb_manage_cursor(0);
        if (mkb_is_captured())
            mkb_set_captured(0, "unfocused");
        mkb_clear_inputs();
        return 0;
    }

    captured = mkb_is_captured();
    mkb_manage_cursor(captured);

    for (i = 0; i < 8; i++)
        latch[i] = InterlockedExchange(&s_latch_words[i], 0);
    dx    = InterlockedExchange(&s_dx, 0);
    dy    = InterlockedExchange(&s_dy, 0);
    wheel = InterlockedExchange(&s_wheel, 0);
    if (captured) {
        btn = InterlockedCompareExchange(&s_mouse_btn, 0, 0)
            | InterlockedExchange(&s_btn_latch, 0);
    } else {
        dx = 0;
        dy = 0;
        wheel = 0;
        btn = 0;
        InterlockedExchange(&s_btn_latch, 0);
    }

    memset(analog, 0, sizeof analog);

    /* ---- mouse buttons, as the Xbox pad sees them ---- */
    if (btn & 0x01) analog[XBOX_BUTTON_X] = 255;          /* LMB: Use Weapon / Attack */
    if (btn & 0x02) analog[XBOX_BUTTON_B] = 255;          /* RMB: Spin / Alt Attack   */
    if (btn & 0x04) b |= 0;                               /* M: below                 */

    /* ---- keyboard: WASD movement ---- */
    {
        int mx = 0, my = 0;
        if (MK_VK('W')) my += 1;
        if (MK_VK('S')) my -= 1;
        if (MK_VK('A')) mx -= 1;
        if (MK_VK('D')) mx += 1;
        if (mx || my) {
            double scale = (mx && my) ? 23170.0 : 32767.0;
            mov_x = (SHORT)(mx * scale);
            mov_y = (SHORT)(my * scale);
        }
    }

    /* ---- mouse: aim / camera (Right Stick + horizontal D-Pad for Whacked! camera) ---- */
    if (dx || dy) {
        double ax =  (double)dx / (double)s_cfg.full;
        double ay = -(double)dy / (double)s_cfg.full;
        DWORD now = GetTickCount();
        if (s_cfg.invert_y) ay = -ay;
        mkb_aim_vector(ax, ay, &aim_x, &aim_y);
        if (dx >= 2 || dx <= -2) {
            s_cam_hold_x = (dx > 0) ? 1 : -1;
            s_cam_tick_x = now;
        }
    }
    if (captured) {
        DWORD now = GetTickCount();
        if (s_cam_hold_x && (now - s_cam_tick_x) < 40)
            b |= (s_cam_hold_x > 0) ? XBOX_GAMEPAD_DPAD_RIGHT : XBOX_GAMEPAD_DPAD_LEFT;
        else
            s_cam_hold_x = 0;
    } else {
        s_cam_hold_x = 0;
    }

    /* ---- keyboard: PC-ready Xbox buttons ---- */
    if (MK_VK(VK_SPACE))                       analog[XBOX_BUTTON_A]        = 255; /* Jump / Select */
    if (MK_VK(VK_BACK))                        analog[XBOX_BUTTON_B]        = 255; /* Spin / Back */
    if (MK_VK('R'))                            analog[XBOX_BUTTON_X]        = 255; /* Use Weapon / Attack */
    if (MK_VK('Q'))                            analog[XBOX_BUTTON_LTRIGGER] = 255; /* Sidestep Left */
    if (MK_VK('E'))                            analog[XBOX_BUTTON_RTRIGGER] = 255; /* Sidestep Right */
    if (MK_VK('Z'))                            analog[XBOX_BUTTON_WHITE]    = 255; /* White */
    if (MK_VK('F'))                            analog[XBOX_BUTTON_BLACK]    = 255; /* Black */
    if (btn & 0x08)                            analog[XBOX_BUTTON_WHITE] = 255; /* Mouse X1 */
    if (btn & 0x10)                            analog[XBOX_BUTTON_BLACK] = 255; /* Mouse X2 */
    if (MK_VK(VK_RETURN))                      b |= XBOX_GAMEPAD_START;         /* Pause / Start */
    if (MK_VK(VK_ESCAPE)) {
        if (InterlockedCompareExchange(&s_esc_from_capture, 0, 0))
            b |= XBOX_GAMEPAD_START;         /* In-game (was captured): Pause Menu */
        else
            analog[XBOX_BUTTON_B] = 255;     /* Menus (uncaptured): Go Back */
    } else {
        InterlockedExchange(&s_esc_from_capture, 0);
    }
    if (MK_VK(VK_TAB))                         b |= XBOX_GAMEPAD_BACK;          /* Back / Scoreboard */
    if (MK_VK(VK_LSHIFT) || MK_VK(VK_SHIFT))   b |= XBOX_GAMEPAD_LEFT_THUMB;    /* Left Stick click */
    if (MK_VK(VK_LCONTROL) || MK_VK(VK_CONTROL)) b |= XBOX_GAMEPAD_RIGHT_THUMB; /* Right Stick click */
    if (MK_VK(VK_UP))    b |= XBOX_GAMEPAD_DPAD_UP;
    if (MK_VK(VK_DOWN))  b |= XBOX_GAMEPAD_DPAD_DOWN;
    if (MK_VK(VK_LEFT))  b |= XBOX_GAMEPAD_DPAD_LEFT;
    if (MK_VK(VK_RIGHT)) b |= XBOX_GAMEPAD_DPAD_RIGHT;

    /* ---- wheel / middle button / C: Y button ---- */
    if (wheel || (btn & 0x04) || MK_VK('C'))
        analog[XBOX_BUTTON_Y] = 255;

    /* ---- merge on top of whatever the host pad produced ---- */
    if (b)        { pState->Gamepad.wButtons |= b; any = 1; }
    for (i = 0; i < 8; i++) {
        if (analog[i]) {
            if (analog[i] > pState->Gamepad.bAnalogButtons[i])
                pState->Gamepad.bAnalogButtons[i] = analog[i];
            any = 1;
        }
    }
    if (aim_x || aim_y) {
        if (s_cfg.swap_sticks) {
            pState->Gamepad.sThumbLX = aim_x;
            pState->Gamepad.sThumbLY = aim_y;
        } else {
            pState->Gamepad.sThumbRX = aim_x;
            pState->Gamepad.sThumbRY = aim_y;
        }
        any = 1;
    }
    if (mov_x || mov_y) {
        if (s_cfg.swap_sticks) {
            pState->Gamepad.sThumbRX = mov_x;
            pState->Gamepad.sThumbRY = mov_y;
        } else {
            pState->Gamepad.sThumbLX = mov_x;
            pState->Gamepad.sThumbLY = mov_y;
        }
        any = 1;
    }

    /* Edge detection: a title polling for changes ignores a state whose
     * packet number did not move. */
    if (any)
        pState->dwPacketNumber = ++packet;
    return any;
}
