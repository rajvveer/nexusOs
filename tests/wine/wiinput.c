/* NexusOS games round (io): mouse and keyboard the way Windows games read them, in a plain GDI window.
 *
 *   wiinput.exe [COMMAND-FILE]      (x86_64-windows-gnu and x86-windows-gnu, zig cc -municode; default Z:\home\nexus\wi\cmd.txt)
 *
 * The program polls COMMAND-FILE every 10 ms. Its text is "<serial> <word> ..."; when it changes the program prints the
 * report of the phase that ends ("WI INFO input: report serial=N ...") and starts the next one with these words:
 *   hide       hide the cursor (ShowCursor(FALSE) until negative, WM_SETCURSOR sets no cursor)
 *   clip       ClipCursor to the client area (again on every activation, as games do)
 *   look       mouselook from WM_MOUSEMOVE: each move adds (position - centre) and SetCursorPos(centre) follows
 *   raw        raw input mouse (RegisterRawInputDevices usage 1/2): WM_INPUT lLastX/lLastY are summed
 *   rawonly    the same with RIDEV_NOLEGACY (no WM_MOUSEMOVE / button messages)
 *   dimouse    DirectInput8 mouse, DISCL_FOREGROUND | DISCL_EXCLUSIVE, buffered data read every 10 ms
 *   dikbd      DirectInput8 keyboard, DISCL_FOREGROUND | DISCL_NONEXCLUSIVE, GetDeviceState every 10 ms
 *   rawkbd     raw input keyboard (usage 1/6)
 *   keylog     one line per key message ("WI INFO input: key down vk=0x57 scan=0x11 ext=0 repeat=0 sys=0")
 *   full       a borderless window that covers the screen (what a game's "borderless fullscreen" is; back to the
 *              window when a phase without the word starts): "WI INFO input: fullscreen 1 size=WxH"
 *   keepopen   the program takes Alt+F4 itself ("alt+f4 taken by the program") and refuses a close request
 *              ("close request refused": the compositor asked)
 *   quit       leave normally (ClipCursor(NULL), cursor shown)        die    ExitProcess while hidden/clipped/locked
 * Always counted: WM_MOUSEMOVE (count, last client position, largest single step), buttons, wheel, key downs/ups, the
 * largest number of keys held at once as seen by window messages, GetAsyncKeyState and DirectInput.
 * Other lines: "WI INFO input: ready hwnd=.. client=X,Y size=W,H" (client origin on screen), "activate state=N",
 * "focus gained|lost", "phase serial=N words=...". */
#define DIRECTINPUT_VERSION 0x0800
#include <initguid.h>
#include "wi_common.h"
#include <dinput.h>

static HWND window; static HINSTANCE instance; static wchar_t command_path[MAX_PATH] = L"Z:\\home\\nexus\\wi\\cmd.txt";
static char command[256]; static int serial;
static struct { int hide, clip, look, raw, rawonly, dimouse, dikbd, rawkbd, keylog, full, keepopen; } mode;
static int is_full; static RECT windowed_rect; static LONG windowed_style;
static struct {
    long moves, max_step; long long dx, dy; int last_x, last_y, have_last;
    long raw_events, raw_absolute; long long raw_dx, raw_dy; int raw_down, raw_up, raw_wheel;
    long di_events; long long di_dx, di_dy, di_dz; int di_down, di_up, di_errors, di_lost;
    int down[5], up[5], wheel, hwheel;
    int key_down, key_up, key_repeat, sys_down, held, max_held, max_async, max_di, rawkey_down, rawkey_up, chars;
    int activations, deactivations, focus_lost, focus_gained, capture_lost;
} n;
static unsigned char held_vk[256];
static IDirectInput8W* dinput; static IDirectInputDevice8W *di_mouse, *di_keyboard;
static int cursor_hidden, raw_registered;
static const int WATCH[] = {'W', 'A', 'S', 'D', 'Q', 'E', 'R', 'F', '1', '2', '3', VK_SPACE, VK_SHIFT, VK_CONTROL, VK_MENU, VK_TAB, VK_ESCAPE, VK_RETURN,
                            VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F10, VK_F11, VK_F12, VK_LWIN, VK_LBUTTON, VK_RBUTTON};

static POINT centre(void) { RECT r; GetClientRect(window, &r); POINT p = {(r.right - r.left) / 2, (r.bottom - r.top) / 2}; return p; }
static void recentre(void) { POINT p = centre(); ClientToScreen(window, &p); SetCursorPos(p.x, p.y); }
static void show_cursor(int show) {
    if (show && cursor_hidden) { while (ShowCursor(TRUE) < 0) {} cursor_hidden = 0; }
    if (!show && !cursor_hidden) { while (ShowCursor(FALSE) >= 0) {} cursor_hidden = 1; }
    SetCursor(show ? LoadCursorW(NULL, (LPCWSTR)IDC_ARROW) : NULL);
}
static void apply_clip(void) {
    if (mode.clip && GetForegroundWindow() == window) {
        RECT r; POINT origin = {0, 0}; GetClientRect(window, &r); ClientToScreen(window, &origin); OffsetRect(&r, origin.x, origin.y);
        if (!ClipCursor(&r)) wi_info("input", "ClipCursor failed error=%lu", GetLastError());
    } else ClipCursor(NULL);
}
static void register_raw(int mouse, int keyboard, int no_legacy) {
    RAWINPUTDEVICE device[2]; UINT count = 0;
    if (mouse) { device[count].usUsagePage = 1; device[count].usUsage = 2; device[count].dwFlags = no_legacy ? RIDEV_NOLEGACY : 0; device[count].hwndTarget = window; count++; }
    if (keyboard) { device[count].usUsagePage = 1; device[count].usUsage = 6; device[count].dwFlags = 0; device[count].hwndTarget = window; count++; }
    if (count && !RegisterRawInputDevices(device, count, sizeof(RAWINPUTDEVICE))) wi_info("input", "RegisterRawInputDevices failed error=%lu", GetLastError());
    raw_registered = (mouse ? 1 : 0) | (keyboard ? 2 : 0);
}
static void unregister_raw(void) {
    RAWINPUTDEVICE device[2]; UINT count = 0;
    if (raw_registered & 1) { device[count].usUsagePage = 1; device[count].usUsage = 2; device[count].dwFlags = RIDEV_REMOVE; device[count].hwndTarget = NULL; count++; }
    if (raw_registered & 2) { device[count].usUsagePage = 1; device[count].usUsage = 6; device[count].dwFlags = RIDEV_REMOVE; device[count].hwndTarget = NULL; count++; }
    if (count) RegisterRawInputDevices(device, count, sizeof(RAWINPUTDEVICE));
    raw_registered = 0;
}
static void di_release(void) {
    if (di_mouse) { IDirectInputDevice8_Unacquire(di_mouse); IDirectInputDevice8_Release(di_mouse); di_mouse = NULL; }
    if (di_keyboard) { IDirectInputDevice8_Unacquire(di_keyboard); IDirectInputDevice8_Release(di_keyboard); di_keyboard = NULL; }
}
static void di_open(void) {
    HRESULT hr;
    if (!dinput && FAILED(hr = DirectInput8Create(instance, DIRECTINPUT_VERSION, &IID_IDirectInput8W, (void**)&dinput, NULL))) { wi_info("input", "DirectInput8Create failed hr=0x%08lx", (unsigned long)hr); return; }
    if (mode.dimouse) {
        hr = IDirectInput8_CreateDevice(dinput, &GUID_SysMouse, &di_mouse, NULL);
        if (SUCCEEDED(hr)) hr = IDirectInputDevice8_SetDataFormat(di_mouse, &c_dfDIMouse2);
        if (SUCCEEDED(hr)) hr = IDirectInputDevice8_SetCooperativeLevel(di_mouse, window, DISCL_FOREGROUND | DISCL_EXCLUSIVE);
        DIPROPDWORD size; memset(&size, 0, sizeof(size)); size.diph.dwSize = sizeof(size); size.diph.dwHeaderSize = sizeof(DIPROPHEADER); size.diph.dwHow = DIPH_DEVICE; size.dwData = 512;
        if (SUCCEEDED(hr)) hr = IDirectInputDevice8_SetProperty(di_mouse, DIPROP_BUFFERSIZE, &size.diph);
        HRESULT acquired = SUCCEEDED(hr) ? IDirectInputDevice8_Acquire(di_mouse) : hr;
        wi_info("input", "dinput mouse setup hr=0x%08lx acquire=0x%08lx", (unsigned long)hr, (unsigned long)acquired);
    }
    if (mode.dikbd) {
        hr = IDirectInput8_CreateDevice(dinput, &GUID_SysKeyboard, &di_keyboard, NULL);
        if (SUCCEEDED(hr)) hr = IDirectInputDevice8_SetDataFormat(di_keyboard, &c_dfDIKeyboard);
        if (SUCCEEDED(hr)) hr = IDirectInputDevice8_SetCooperativeLevel(di_keyboard, window, DISCL_FOREGROUND | DISCL_NONEXCLUSIVE);
        HRESULT acquired = SUCCEEDED(hr) ? IDirectInputDevice8_Acquire(di_keyboard) : hr;
        wi_info("input", "dinput keyboard setup hr=0x%08lx acquire=0x%08lx", (unsigned long)hr, (unsigned long)acquired);
    }
}
static void di_poll(void) {
    if (di_mouse) {
        DIDEVICEOBJECTDATA data[64]; DWORD count = 64; HRESULT hr = IDirectInputDevice8_GetDeviceData(di_mouse, sizeof(DIDEVICEOBJECTDATA), data, &count, 0);
        if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) { n.di_lost++; if (GetForegroundWindow() == window) IDirectInputDevice8_Acquire(di_mouse); count = 0; }
        else if (FAILED(hr)) { n.di_errors++; count = 0; }
        for (DWORD i = 0; i < count; i++) {
            n.di_events++;
            if (data[i].dwOfs == DIMOFS_X) n.di_dx += (LONG)data[i].dwData;
            else if (data[i].dwOfs == DIMOFS_Y) n.di_dy += (LONG)data[i].dwData;
            else if (data[i].dwOfs == DIMOFS_Z) n.di_dz += (LONG)data[i].dwData;
            else if (data[i].dwOfs >= DIMOFS_BUTTON0 && data[i].dwOfs <= DIMOFS_BUTTON7) { if (data[i].dwData & 0x80) n.di_down++; else n.di_up++; }
        }
    }
    if (di_keyboard) {
        BYTE keys[256]; HRESULT hr = IDirectInputDevice8_GetDeviceState(di_keyboard, sizeof(keys), keys);
        if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) { if (GetForegroundWindow() == window) IDirectInputDevice8_Acquire(di_keyboard); }
        else if (SUCCEEDED(hr)) { int down = 0; for (int i = 0; i < 256; i++) if (keys[i] & 0x80) down++; if (down > n.max_di) n.max_di = down; }
    }
}
static void report(void) {
    POINT cursor = {0, 0}; GetCursorPos(&cursor); POINT client = cursor; ScreenToClient(window, &client); RECT clip; GetClipCursor(&clip);
    CURSORINFO info; memset(&info, 0, sizeof(info)); info.cbSize = sizeof(info); GetCursorInfo(&info);
    int async = 0; char held[160] = "";
    for (unsigned i = 0; i < sizeof(WATCH) / sizeof(WATCH[0]); i++) if (GetAsyncKeyState(WATCH[i]) & 0x8000) { char one[8]; snprintf(one, sizeof(one), "%02x,", WATCH[i]); if (strlen(held) < 150) strcat(held, one); async++; }
    wi_info("input", "report serial=%d moves=%ld dx=%lld dy=%lld last=%d,%d maxstep=%ld cursor=%ld,%ld client=%ld,%ld clip=%ld,%ld,%ld,%ld showing=%d "
            "raw=%ld rawabs=%ld rawdx=%lld rawdy=%lld rawdown=%d rawup=%d rawwheel=%d di=%ld didx=%lld didy=%lld didz=%lld didown=%d diup=%d dierr=%d dilost=%d "
            "L=%d/%d R=%d/%d M=%d/%d X1=%d/%d X2=%d/%d wheel=%d hwheel=%d keydown=%d keyup=%d repeat=%d sysdown=%d chars=%d maxheld=%d maxasync=%d maxdi=%d rawkeydown=%d rawkeyup=%d "
            "heldnow=%d asyncnow=%d[%s] act=%d deact=%d focuslost=%d focusgained=%d foreground=%d",
            serial, n.moves, n.dx, n.dy, n.last_x, n.last_y, n.max_step, (long)cursor.x, (long)cursor.y, (long)client.x, (long)client.y,
            (long)clip.left, (long)clip.top, (long)clip.right, (long)clip.bottom, (info.flags & CURSOR_SHOWING) ? 1 : 0,
            n.raw_events, n.raw_absolute, n.raw_dx, n.raw_dy, n.raw_down, n.raw_up, n.raw_wheel, n.di_events, n.di_dx, n.di_dy, n.di_dz, n.di_down, n.di_up, n.di_errors, n.di_lost,
            n.down[0], n.up[0], n.down[1], n.up[1], n.down[2], n.up[2], n.down[3], n.up[3], n.down[4], n.up[4], n.wheel, n.hwheel,
            n.key_down, n.key_up, n.key_repeat, n.sys_down, n.chars, n.max_held, n.max_async, n.max_di, n.rawkey_down, n.rawkey_up,
            n.held, async, held, n.activations, n.deactivations, n.focus_lost, n.focus_gained, GetForegroundWindow() == window);
}
static void leave_modes(void) { unregister_raw(); di_release(); ClipCursor(NULL); show_cursor(1); }
static void set_full(int on) {
    if (on == is_full) return;
    if (on) {
        GetWindowRect(window, &windowed_rect); windowed_style = GetWindowLongW(window, GWL_STYLE);
        SetWindowLongW(window, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(window, HWND_TOP, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_FRAMECHANGED);
    } else {
        SetWindowLongW(window, GWL_STYLE, windowed_style);
        SetWindowPos(window, NULL, windowed_rect.left, windowed_rect.top, windowed_rect.right - windowed_rect.left, windowed_rect.bottom - windowed_rect.top, SWP_FRAMECHANGED | SWP_NOZORDER);
    }
    is_full = on; RECT r; GetClientRect(window, &r); wi_info("input", "fullscreen %d size=%ldx%ld", on, (long)r.right, (long)r.bottom);
}
static void begin_phase(const char* text) {
    int number = atoi(text); const char* words = strchr(text, ' '); words = words ? words + 1 : "";
    if (serial) report();
    leave_modes(); memset(&n, 0, sizeof(n)); memset(&mode, 0, sizeof(mode)); serial = number;
    for (int i = 0; i < 256; i++) if (held_vk[i]) n.held++;      /* keys still down keep counting */
    char copy[256]; snprintf(copy, sizeof(copy), "%s", words);
    for (char* word = strtok(copy, " \r\n\t"); word; word = strtok(NULL, " \r\n\t")) {
        if (!strcmp(word, "hide")) mode.hide = 1; else if (!strcmp(word, "clip")) mode.clip = 1; else if (!strcmp(word, "look")) mode.look = 1;
        else if (!strcmp(word, "raw")) mode.raw = 1; else if (!strcmp(word, "rawonly")) mode.raw = mode.rawonly = 1; else if (!strcmp(word, "dimouse")) mode.dimouse = 1;
        else if (!strcmp(word, "dikbd")) mode.dikbd = 1; else if (!strcmp(word, "rawkbd")) mode.rawkbd = 1; else if (!strcmp(word, "keylog")) mode.keylog = 1;
        else if (!strcmp(word, "full")) mode.full = 1; else if (!strcmp(word, "keepopen")) mode.keepopen = 1;
        else if (!strcmp(word, "quit")) { wi_info("input", "quit"); DestroyWindow(window); return; }
        else if (!strcmp(word, "die")) { wi_info("input", "die (exit while the pointer is held)"); wi_summary("wiinput"); ExitProcess(0); }
    }
    if (mode.hide) show_cursor(0);
    if (mode.raw || mode.rawkbd) register_raw(mode.raw, mode.rawkbd, mode.rawonly);
    if (mode.dimouse || mode.dikbd) di_open();
    apply_clip();
    if (mode.look) recentre();
    POINT cursor; GetCursorPos(&cursor);
    wi_info("input", "phase serial=%d words=%s cursor=%ld,%ld foreground=%d", serial, words, (long)cursor.x, (long)cursor.y, GetForegroundWindow() == window);
    set_full(mode.full);
}
static void poll_command(void) {
    HANDLE file = CreateFileW(command_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    char text[256]; DWORD got = 0; BOOL ok = ReadFile(file, text, sizeof(text) - 1, &got, NULL); CloseHandle(file);
    if (!ok || !got) return;
    text[got] = 0; while (got && (text[got - 1] == '\n' || text[got - 1] == '\r' || text[got - 1] == ' ')) text[--got] = 0;
    if (!got || !strcmp(text, command)) return;
    snprintf(command, sizeof(command), "%s", text); begin_phase(text);
}
static void mouse_message(UINT message, WPARAM wparam, LPARAM lparam) {
    int x = (short)LOWORD(lparam), y = (short)HIWORD(lparam);
    switch (message) {
    case WM_MOUSEMOVE: {
        n.moves++;
        if (mode.look) {
            POINT c = centre(); long sx = x - c.x, sy = y - c.y;
            if (sx || sy) { n.dx += sx; n.dy += sy; long step = labs(sx) > labs(sy) ? labs(sx) : labs(sy); if (step > n.max_step) n.max_step = step; recentre(); }
        } else {
            if (n.have_last) { long sx = x - n.last_x, sy = y - n.last_y, step = labs(sx) > labs(sy) ? labs(sx) : labs(sy); n.dx += sx; n.dy += sy; if (step > n.max_step) n.max_step = step; }
            n.have_last = 1;
        }
        n.last_x = x; n.last_y = y; break; }
    case WM_LBUTTONDOWN: n.down[0]++; break; case WM_LBUTTONUP: n.up[0]++; break;
    case WM_RBUTTONDOWN: n.down[1]++; break; case WM_RBUTTONUP: n.up[1]++; break;
    case WM_MBUTTONDOWN: n.down[2]++; break; case WM_MBUTTONUP: n.up[2]++; break;
    case WM_XBUTTONDOWN: n.down[GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? 3 : 4]++; break;
    case WM_XBUTTONUP: n.up[GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? 3 : 4]++; break;
    case WM_MOUSEWHEEL: n.wheel += GET_WHEEL_DELTA_WPARAM(wparam); break;
    case WM_MOUSEHWHEEL: n.hwheel += GET_WHEEL_DELTA_WPARAM(wparam); break;
    }
}
static void raw_message(LPARAM lparam) {
    RAWINPUT input; UINT size = sizeof(input);
    if (GetRawInputData((HRAWINPUT)lparam, RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) == (UINT)-1) return;
    if (input.header.dwType == RIM_TYPEMOUSE) {
        n.raw_events++;
        if (input.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) n.raw_absolute++;
        else { n.raw_dx += input.data.mouse.lLastX; n.raw_dy += input.data.mouse.lLastY; }
        USHORT flags = input.data.mouse.usButtonFlags;
        for (int b = 0; b < 5; b++) { if (flags & (1 << (b * 2))) n.raw_down++; if (flags & (2 << (b * 2))) n.raw_up++; }
        if (flags & RI_MOUSE_WHEEL) n.raw_wheel += (short)input.data.mouse.usButtonData;
    } else if (input.header.dwType == RIM_TYPEKEYBOARD) {
        if (input.data.keyboard.Flags & RI_KEY_BREAK) n.rawkey_up++; else n.rawkey_down++;
    }
}
static void key_message(UINT message, WPARAM wparam, LPARAM lparam) {
    int down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN, sys = message == WM_SYSKEYDOWN || message == WM_SYSKEYUP, repeat = down && (lparam & (1 << 30));
    unsigned vk = (unsigned)wparam & 0xFF;
    if (down) { if (repeat) n.key_repeat++; else { n.key_down++; if (sys) n.sys_down++; if (!held_vk[vk]) { held_vk[vk] = 1; n.held++; } if (n.held > n.max_held) n.max_held = n.held; } }
    else { n.key_up++; if (held_vk[vk]) { held_vk[vk] = 0; n.held--; } }
    if (mode.keylog && !repeat) wi_info("input", "key %s vk=0x%02x scan=0x%02x ext=%d sys=%d", down ? "down" : "up", vk, (unsigned)(lparam >> 16) & 0xFF, (int)((lparam >> 24) & 1), sys);
}
static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_TIMER: {
        poll_command(); di_poll();
        int async = 0; for (unsigned i = 0; i < sizeof(WATCH) / sizeof(WATCH[0]); i++) if (GetAsyncKeyState(WATCH[i]) & 0x8000) async++;
        if (async > n.max_async) n.max_async = async;
        return 0; }
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        mouse_message(message, wparam, lparam); return 0;
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: mouse_message(message, wparam, lparam); return TRUE;
    case WM_INPUT: raw_message(lparam); return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        key_message(message, wparam, lparam);
        if (message == WM_SYSKEYDOWN && wparam == VK_F4 && mode.keepopen) { wi_info("input", "alt+f4 taken by the program"); return 0; }
        if (message == WM_SYSKEYDOWN && wparam == VK_F4) break;      /* Alt+F4 closes, as in a game without its own handling */
        return 0;                                                   /* no menu activation on Alt / F10 */
    case WM_CHAR: n.chars++; return 0;
    case WM_SYSCOMMAND: if ((wparam & 0xFFF0) == SC_KEYMENU) return 0; break;
    case WM_SETCURSOR: if (LOWORD(lparam) == HTCLIENT) { SetCursor(mode.hide ? NULL : LoadCursorW(NULL, (LPCWSTR)IDC_ARROW)); return TRUE; } break;
    case WM_ACTIVATE:
        if (LOWORD(wparam) != WA_INACTIVE) { n.activations++; wi_info("input", "activate state=%d", (int)LOWORD(wparam)); apply_clip(); if (mode.look) recentre(); }
        else { n.deactivations++; wi_info("input", "activate state=0"); ClipCursor(NULL); }
        return 0;
    case WM_SETFOCUS: n.focus_gained++; wi_info("input", "focus gained"); return 0;
    case WM_KILLFOCUS: n.focus_lost++; wi_info("input", "focus lost"); return 0;
    case WM_CAPTURECHANGED: n.capture_lost++; return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint; HDC dc = BeginPaint(hwnd, &paint); RECT r; GetClientRect(hwnd, &r);
        HBRUSH brush = CreateSolidBrush(RGB(0x20, 0x40, 0x80)); FillRect(dc, &r, brush); DeleteObject(brush);
        RECT mark = {r.right / 2 - 6, r.bottom / 2 - 6, r.right / 2 + 6, r.bottom / 2 + 6}; brush = CreateSolidBrush(RGB(0xff, 0xff, 0x00)); FillRect(dc, &mark, brush); DeleteObject(brush);
        EndPaint(hwnd, &paint); return 0; }
    case WM_CLOSE:
        if (mode.keepopen) { wi_info("input", "close request refused"); return 0; }
        wi_info("input", "close"); DestroyWindow(hwnd); return 0;
    case WM_DESTROY: if (serial) report(); leave_modes(); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}
int WINAPI wWinMain(HINSTANCE hinstance, HINSTANCE previous, PWSTR arguments, int show) {
    (void)previous; (void)show; instance = hinstance;
    if (arguments && arguments[0]) lstrcpynW(command_path, arguments, MAX_PATH);
    WNDCLASSW class; memset(&class, 0, sizeof(class)); class.lpfnWndProc = window_proc; class.hInstance = instance; class.lpszClassName = L"WiInput";
    class.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW); RegisterClassW(&class);
    RECT r = {0, 0, 640, 480}; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    window = CreateWindowExW(0, L"WiInput", L"Wine Input Test", WS_OVERLAPPEDWINDOW, 200, 150, r.right - r.left, r.bottom - r.top, NULL, NULL, instance, NULL);
    if (!window) { wi_check(0, "input", "CreateWindow failed error=%lu", GetLastError()); return wi_summary("wiinput"); }
    ShowWindow(window, SW_SHOW); UpdateWindow(window); SetForegroundWindow(window); SetTimer(window, 1, 10, NULL);
    RECT client, frame; POINT origin = {0, 0}; GetClientRect(window, &client); ClientToScreen(window, &origin); GetWindowRect(window, &frame);
    wi_info("input", "ready bits=%d hwnd=%p client=%ld,%ld size=%ld,%ld window=%ld,%ld,%ld,%ld", WI_BITS, (void*)window, (long)(origin.x - frame.left), (long)(origin.y - frame.top),
            (long)client.right, (long)client.bottom, (long)frame.left, (long)frame.top, (long)frame.right, (long)frame.bottom);
    MSG message; while (GetMessageW(&message, NULL, 0, 0) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
    if (dinput) IDirectInput8_Release(dinput);
    wi_check(1, "input", "message loop ended normally");
    return wi_summary("wiinput");
}
