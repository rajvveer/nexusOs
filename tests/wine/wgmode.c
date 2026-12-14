/* NexusOS games round: display modes and fullscreen (see wgcommon.h for the scene, the command line and the output).
 *
 *   wgmode.exe [--hold S --quit-file P] [--size WxH] [--mode list|crash|report]
 *
 * What a game does to go fullscreen in another resolution, with OpenGL as the renderer:
 *   desktop   (pause) the desktop before anything changed
 *   list      EnumDisplaySettings: the mode list has 640x480, 800x600, 1024x768 and the current mode at 32 bits
 *   mode      ChangeDisplaySettingsEx(--size, CDS_FULLSCREEN); the system metrics, the primary monitor and
 *             ENUM_CURRENT_SETTINGS report that size, windows get WM_DISPLAYCHANGE; a borderless window of that size
 *             shows the scene (the host checks that it fills the screen, scaled)
 *   toggled   Alt+Enter (sent by the host; a 5 s timeout otherwise fails the check): back to the desktop's mode in an
 *             ordinary window
 *   again     Alt+Enter once more: fullscreen in --size again
 *   refocus   the host takes the focus away (the program reports WM_ACTIVATEAPP 0, minimizes itself and restores the
 *             desktop's mode, as Direct3D does for exclusive fullscreen) and gives it back (mode set again, restored)
 *   restored  ChangeDisplaySettingsEx(NULL): (pause) the desktop as before
 * --mode crash: sets the mode, shows the window and dies without restoring anything (TerminateProcess).
 * --mode report: only prints the current mode ("INFO current=WxH ..."). */
#include "wgcommon.h"
#include <GL/gl.h>

static HWND window; static HDC dc; static HGLRC context; static int client_w, client_h;
static volatile LONG display_changes, toggles, app_active = 1, activations, deactivations;
static WNDPROC base_proc;

static void scene_draw(void) {
    glViewport(0, 0, client_w, client_h);
    glClearColor(WG_CLEAR_R / 255.0f, WG_CLEAR_G / 255.0f, WG_CLEAR_B / 255.0f, 1); glClearDepth(1.0); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, 1, 1, 0, 0, 1); glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDisable(GL_CULL_FACE);
    static GLuint texture;
    if (!texture) {
        glGenTextures(1, &texture); glBindTexture(GL_TEXTURE_2D, texture); glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, wg_texture_rgba);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    for (int i = 0; i < WG_QUADS; i++) {
        const struct wg_quad* q = &wg_quads[i]; float shade = q->kind == WG_LIT ? WG_LIGHT_COS : 1.0f;
        if (q->kind == WG_TEXTURED) { glEnable(GL_TEXTURE_2D); glBindTexture(GL_TEXTURE_2D, texture); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE); }
        if (q->kind == WG_BLEND) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); }
        glColor4f(q->r * shade, q->g * shade, q->b * shade, q->a);
        glBegin(GL_QUADS);
        glTexCoord2f(0, 0); glVertex3f(q->x0, q->y0, -q->z); glTexCoord2f(1, 0); glVertex3f(q->x1, q->y0, -q->z);
        glTexCoord2f(1, 1); glVertex3f(q->x1, q->y1, -q->z); glTexCoord2f(0, 1); glVertex3f(q->x0, q->y1, -q->z);
        glEnd(); glDisable(GL_TEXTURE_2D); glDisable(GL_BLEND);
    }
}
static int frame(void* unused) { (void)unused; scene_draw(); return SwapBuffers(dc); }
static int verify(const char* stage) {
    RECT client; GetClientRect(window, &client); client_w = client.right; client_h = client.bottom;
    scene_draw(); SwapBuffers(dc); scene_draw();   /* the drawable takes a new size at a swap */
    unsigned char* pixels = malloc((size_t)client_w * client_h * 4); if (!pixels) return 0;
    glPixelStorei(GL_PACK_ALIGNMENT, 1); glReadBuffer(GL_BACK); glReadPixels(0, 0, client_w, client_h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    int ok = wg_verify(stage, pixels, client_w, client_h, client_w * 4, 1, 0); free(pixels); SwapBuffers(dc); return ok;
}
static LRESULT CALLBACK mode_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_DISPLAYCHANGE) { InterlockedIncrement(&display_changes); wg_say("INFO WM_DISPLAYCHANGE bpp=%u size=%ux%u", (unsigned)wparam, LOWORD(lparam), HIWORD(lparam)); }
    if (message == WM_SYSKEYDOWN && wparam == VK_RETURN && (lparam & (1 << 29))) { InterlockedIncrement(&toggles); return 0; }
    if (message == WM_SYSCHAR && wparam == VK_RETURN) return 0;   /* no beep for Alt+Enter */
    if (message == WM_ACTIVATEAPP) { InterlockedExchange(&app_active, wparam != 0); InterlockedIncrement(wparam ? &activations : &deactivations); wg_say("INFO WM_ACTIVATEAPP active=%d", wparam != 0); }
    return CallWindowProcW(base_proc, hwnd, message, wparam, lparam);
}
static void current_mode(DEVMODEW* mode) { memset(mode, 0, sizeof(*mode)); mode->dmSize = sizeof(*mode); EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, mode); }
static LONG set_mode(int width, int height, DWORD flags) {
    DEVMODEW mode; memset(&mode, 0, sizeof(mode)); mode.dmSize = sizeof(mode);
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL; mode.dmPelsWidth = (DWORD)width; mode.dmPelsHeight = (DWORD)height; mode.dmBitsPerPel = 32;
    return ChangeDisplaySettingsExW(NULL, &mode, NULL, flags, NULL);
}
static int wait_for(volatile LONG* counter, LONG wanted, int ms) {
    double end = wg_now() + ms / 1000.0; while (*counter < wanted && wg_now() < end) { wg_pump(); Sleep(10); } return *counter >= wanted;
}
/* The mode is in effect: metrics, monitor and current settings agree. */
static void check_reported(const char* stage, int width, int height) {
    DEVMODEW mode; current_mode(&mode); MONITORINFO info = {.cbSize = sizeof(info)}; POINT origin = {0, 0};
    GetMonitorInfoW(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &info); char what[160];
    snprintf(what, sizeof(what), "%s: current settings, system metrics and the primary monitor report %dx%d", stage, width, height);
    wg_check((int)mode.dmPelsWidth == width && (int)mode.dmPelsHeight == height && GetSystemMetrics(SM_CXSCREEN) == width && GetSystemMetrics(SM_CYSCREEN) == height &&
             info.rcMonitor.right - info.rcMonitor.left == width && info.rcMonitor.bottom - info.rcMonitor.top == height, what,
             "settings=%lux%lu metrics=%dx%d monitor=%ldx%ld", mode.dmPelsWidth, mode.dmPelsHeight, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
             info.rcMonitor.right - info.rcMonitor.left, info.rcMonitor.bottom - info.rcMonitor.top);
}
static void go_fullscreen(int width, int height) {
    SetWindowLongW(window, GWL_STYLE, (LONG)(WS_POPUP | WS_VISIBLE));
    SetWindowPos(window, HWND_TOPMOST, 0, 0, width, height, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    for (int i = 0; i < 10; i++) { wg_pump(); Sleep(20); }
}
static void go_windowed(void) {
    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE; RECT r = {0, 0, 640, 480}; AdjustWindowRect(&r, style, FALSE);
    SetWindowLongW(window, GWL_STYLE, (LONG)style);
    SetWindowPos(window, HWND_NOTOPMOST, 100, 80, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    for (int i = 0; i < 10; i++) { wg_pump(); Sleep(20); }
}

int main(int argc, char** argv) {
    wg_parse(argc, argv, "mode");
    const char* mode_argument = wg_args.mode ? wg_args.mode : "";
    DEVMODEW original; current_mode(&original); int native_w = (int)original.dmPelsWidth, native_h = (int)original.dmPelsHeight;
    wg_say("INFO current=%dx%d bpp=%lu hz=%lu metrics=%dx%d", native_w, native_h, original.dmBitsPerPel, original.dmDisplayFrequency, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    if (!strcmp(mode_argument, "report")) { wg_pause("after"); return wg_summary(); }   /* the host looks at the desktop meanwhile */
    int width = wg_args.width, height = wg_args.height, crash = !strcmp(mode_argument, "crash");

    if (!crash) wg_pause("desktop");

    /* list */
    DEVMODEW mode; int count = 0, has_640 = 0, has_800 = 0, has_1024 = 0, has_native = 0, has_target = 0; char list[900] = ""; size_t used = 0; DWORD last = 0;
    memset(&mode, 0, sizeof(mode)); mode.dmSize = sizeof(mode);
    for (DWORD i = 0; EnumDisplaySettingsW(NULL, i, &mode); i++) {
        count++; if (mode.dmBitsPerPel != 32) continue;
        DWORD key = mode.dmPelsWidth << 16 | mode.dmPelsHeight;
        if (key != last && used < sizeof(list) - 16) used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%lux%lu", used ? "," : "", mode.dmPelsWidth, mode.dmPelsHeight);
        last = key;
        has_640 |= mode.dmPelsWidth == 640 && mode.dmPelsHeight == 480; has_800 |= mode.dmPelsWidth == 800 && mode.dmPelsHeight == 600;
        has_1024 |= mode.dmPelsWidth == 1024 && mode.dmPelsHeight == 768; has_native |= (int)mode.dmPelsWidth == native_w && (int)mode.dmPelsHeight == native_h;
        has_target |= (int)mode.dmPelsWidth == width && (int)mode.dmPelsHeight == height;
    }
    wg_say("INFO modes=%d modes32=%s", count, list);
    wg_check(has_640 && has_800 && has_1024 && has_native, "list: 640x480, 800x600, 1024x768 and the current mode are offered at 32 bits", "640=%d 800=%d 1024=%d native=%d", has_640, has_800, has_1024, has_native);
    wg_check(has_target, "list: the requested mode is offered", "%dx%d", width, height);
    LONG tested = set_mode(12345, 678, CDS_TEST);
    wg_check(tested == DISP_CHANGE_BADMODE, "list: a mode that does not exist is refused (CDS_TEST, DISP_CHANGE_BADMODE)", "result=%ld", tested);

    /* a window first (it receives WM_DISPLAYCHANGE), then the mode */
    window = wg_window(640, 480, 0); if (!window) return wg_summary();
    base_proc = (WNDPROC)SetWindowLongPtrW(window, GWLP_WNDPROC, (LONG_PTR)mode_proc);
    dc = GetDC(window);
    PIXELFORMATDESCRIPTOR wanted = {.nSize = sizeof(wanted), .nVersion = 1, .dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, .iPixelType = PFD_TYPE_RGBA,
                                    .cColorBits = 32, .cDepthBits = 24, .iLayerType = PFD_MAIN_PLANE};
    int format = ChoosePixelFormat(dc, &wanted);
    if (!wg_check(format && SetPixelFormat(dc, format, &wanted) && (context = wglCreateContext(dc)) && wglMakeCurrent(dc, context), "OpenGL context on the window", "error=%lu", GetLastError()))
        return wg_summary();
    LONG changed = set_mode(width, height, CDS_FULLSCREEN);
    if (!wg_check(changed == DISP_CHANGE_SUCCESSFUL, "mode: ChangeDisplaySettingsEx (CDS_FULLSCREEN) succeeds", "result=%ld size=%dx%d", changed, width, height)) return wg_summary();
    wg_check(wait_for(&display_changes, 1, 3000), "mode: the window receives WM_DISPLAYCHANGE", "count=%ld", display_changes);
    check_reported("mode", width, height);
    go_fullscreen(width, height);
    if (crash) {   /* a game that dies in fullscreen: nothing is restored by the program */
        verify("crash"); wg_hold(window, "crash", frame, NULL);
        wg_say("INFO terminating without restoring the display mode"); TerminateProcess(GetCurrentProcess(), 3);
    }
    verify("mode"); wg_hold(window, "mode", frame, NULL);

    /* Alt+Enter: the game's own toggle */
    if (wg_args.hold_ms > 0) {
        LONG before = toggles; wg_say("WAITKEY alt-enter n=1");
        if (wg_check(wait_for(&toggles, before + 1, 20000), "toggled: Alt+Enter reaches the fullscreen window (WM_SYSKEYDOWN VK_RETURN)", NULL)) {
            wg_check(ChangeDisplaySettingsExW(NULL, NULL, NULL, 0, NULL) == DISP_CHANGE_SUCCESSFUL, "toggled: back to the desktop's mode", NULL);
            go_windowed(); check_reported("toggled", native_w, native_h);
            verify("toggled"); wg_hold(window, "toggled", frame, NULL);
            before = toggles; wg_say("WAITKEY alt-enter n=2");
            if (wg_check(wait_for(&toggles, before + 1, 20000), "again: Alt+Enter reaches the window", NULL)) {
                wg_check(set_mode(width, height, CDS_FULLSCREEN) == DISP_CHANGE_SUCCESSFUL, "again: the mode is set a second time", NULL);
                go_fullscreen(width, height); check_reported("again", width, height); verify("again"); wg_hold(window, "again", frame, NULL);
            }
        }
        /* focus lost and regained */
        LONG lost = deactivations; wg_say("WAITFOCUS lose");
        if (wg_check(wait_for(&deactivations, lost + 1, 20000), "refocus: the window is told when it loses the focus (WM_ACTIVATEAPP 0)", NULL)) {
            ChangeDisplaySettingsExW(NULL, NULL, NULL, 0, NULL); ShowWindow(window, SW_MINIMIZE); for (int i = 0; i < 10; i++) { wg_pump(); Sleep(20); }
            check_reported("refocus (minimized)", native_w, native_h);
            LONG gained = activations; wg_say("WAITFOCUS gain");
            if (wg_check(wait_for(&activations, gained + 1, 20000), "refocus: the window is told when it gets the focus back (WM_ACTIVATEAPP 1)", NULL)) {
                wg_check(set_mode(width, height, CDS_FULLSCREEN) == DISP_CHANGE_SUCCESSFUL, "refocus: the mode is set again", NULL);
                ShowWindow(window, SW_RESTORE); go_fullscreen(width, height); SetForegroundWindow(window);
                check_reported("refocus", width, height); verify("refocus"); wg_hold(window, "refocus", frame, NULL);
            }
        }
    }

    /* restored */
    LONG restored = ChangeDisplaySettingsExW(NULL, NULL, NULL, 0, NULL);
    wg_check(restored == DISP_CHANGE_SUCCESSFUL, "restored: ChangeDisplaySettingsEx(NULL) succeeds", "result=%ld", restored);
    for (int i = 0; i < 10; i++) { wg_pump(); Sleep(20); }
    check_reported("restored", native_w, native_h);
    wglMakeCurrent(NULL, NULL); wglDeleteContext(context); ReleaseDC(window, dc); DestroyWindow(window); wg_pump();
    wg_pause("restored");
    return wg_summary();
}
