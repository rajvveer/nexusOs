/* NexusOS games round: shared code of the Windows graphics test programs (tests/wine/wg*.c; zig cc, x86_64-windows-gnu
 * and x86-windows-gnu). Each program draws the SAME known scene through one graphics API, reads the rendered pixels
 * back through that API, checks them and prints a verdict; tests/test_wine_gfx.py also checks a screendump of the
 * window, so "the API says it rendered" and "it is on the screen" are judged separately.
 *
 * Common command line:
 *   --size WxH         client size (default 640x480)
 *   --hold SECONDS     keep presenting the scene for that long after the checks (the host takes its screendump)
 *   --quit-file PATH   leave the hold loop as soon as PATH exists (the test's runner writes it)
 *   --title TEXT       window title (default "WG <name>")
 *   --fullscreen       API specific (see each program)
 *   --bench SCENE      tri | fill: frames per second of a benchmark scene instead of the checks (--seconds N, --vsync 0|1)
 * Output (stdout, one line each, also appended to the file named by WG_LOG):
 *   WG <name> INFO key=value ...            what the API reports (renderer, versions)
 *   WG <name> PASS|FAIL <check> [detail]    one check
 *   WG <name> SKIP <check> reason
 *   WG <name> READY stage=<s> bits=N hwnd=H client=X,Y size=W,H window=L,T,R,B     the scene of stage <s> is presented
 *   WG <name> BENCH scene=S size=WxH vsync=V frames=N seconds=T fps=F
 *   WG <name> SUMMARY bits=N pass=P fail=F skip=S                                   last line; exit code 0 iff fail == 0
 *
 * The scene (window fractions, origin top-left; colours 0..255):
 *   background (0,64,128); row 1: red, green, blue quads; middle: a quad lit at 60 degrees (fixed-function APIs:
 *   (0,128,0), others draw that colour); row 2: a 2x2 texture (yellow magenta / cyan white, nearest), a depth test
 *   (white near quad, then a red far quad over it: white must stay), a blend test (white at alpha 0.5 over black:
 *   mid grey). */
#ifndef WGCOMMON_H
#define WGCOMMON_H
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"   /* not every program uses every helper */

static const char* wg_name = "wg";
static int wg_passed, wg_failed, wg_skipped;
static const int WG_BITS = (int)(sizeof(void*) * 8);
static volatile LONG wg_closed;   /* the window got WM_CLOSE / WM_DESTROY */

static void wg_line(const char* text) {
    printf("WG %s %s\n", wg_name, text); fflush(stdout);
    const char* log = getenv("WG_LOG");   /* started from the desktop (no console): the same lines into a file */
    if (log && log[0]) { FILE* f = fopen(log, "a"); if (f) { fprintf(f, "WG %s %s\n", wg_name, text); fclose(f); } }
}
static void wg_say(const char* format, ...) {
    char text[2048]; va_list list; va_start(list, format); vsnprintf(text, sizeof(text), format, list); va_end(list); wg_line(text);
}
static int wg_check(int ok, const char* what, const char* format, ...) {
    char detail[1024] = "", text[1400];
    if (format) { va_list list; va_start(list, format); vsnprintf(detail, sizeof(detail), format, list); va_end(list); }
    snprintf(text, sizeof(text), "%s %s%s%s", ok ? "PASS" : "FAIL", what, detail[0] ? " " : "", detail); wg_line(text);
    if (ok) wg_passed++; else wg_failed++;
    return ok;
}
static void wg_skip(const char* what, const char* format, ...) {
    char detail[1024] = "", text[1400];
    if (format) { va_list list; va_start(list, format); vsnprintf(detail, sizeof(detail), format, list); va_end(list); }
    snprintf(text, sizeof(text), "SKIP %s %s", what, detail); wg_line(text); wg_skipped++;
}
static int wg_summary(void) {
    wg_say("SUMMARY bits=%d pass=%d fail=%d skip=%d", WG_BITS, wg_passed, wg_failed, wg_skipped);
    return wg_failed ? 1 : 0;
}

/* ---- arguments ---- */
struct wg_args {
    int width, height, hold_ms, fullscreen, seconds, vsync, frames, hidden;
    const char *quit_file, *title, *bench, *mode, *renderer;
};
static struct wg_args wg_args = {640, 480, 0, 0, 5, 0, 0, 0, NULL, NULL, NULL, NULL, NULL};
static void wg_parse(int argc, char** argv, const char* name) {
    wg_name = name; setvbuf(stdout, NULL, _IONBF, 0);
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i]; const char* v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--size") && v) { sscanf(v, "%dx%d", &wg_args.width, &wg_args.height); i++; }
        else if (!strcmp(a, "--hold") && v) { wg_args.hold_ms = (int)(atof(v) * 1000); i++; }
        else if (!strcmp(a, "--quit-file") && v) { wg_args.quit_file = v; i++; }
        else if (!strcmp(a, "--title") && v) { wg_args.title = v; i++; }
        else if (!strcmp(a, "--bench") && v) { wg_args.bench = v; i++; }
        else if (!strcmp(a, "--mode") && v) { wg_args.mode = v; i++; }
        else if (!strcmp(a, "--seconds") && v) { wg_args.seconds = atoi(v); i++; }
        else if (!strcmp(a, "--frames") && v) { wg_args.frames = atoi(v); i++; }
        else if (!strcmp(a, "--vsync") && v) { wg_args.vsync = atoi(v); i++; }
        else if (!strcmp(a, "--fullscreen")) wg_args.fullscreen = 1;
        else if (!strcmp(a, "--hidden")) wg_args.hidden = 1;   /* never shown (checking the programs on a Windows host) */
        else wg_say("INFO unknown-argument=%s", a);
    }
    if (wg_args.width < 64 || wg_args.height < 64 || wg_args.width > 8192 || wg_args.height > 8192) { wg_args.width = 640; wg_args.height = 480; }
}
static double wg_now(void) {
    static LARGE_INTEGER frequency; LARGE_INTEGER t;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&t); return (double)t.QuadPart / (double)frequency.QuadPart;
}

/* ---- window ---- */
static volatile LONG wg_deactivations, wg_activations;   /* WM_ACTIVATEAPP 0 / 1 seen by the window */
static volatile LONG wg_alt_enters;                      /* Alt+Enter key presses seen by the window */
static LRESULT CALLBACK wg_window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_ACTIVATEAPP: InterlockedIncrement(wparam ? &wg_activations : &wg_deactivations); break;
    case WM_SYSKEYDOWN: if (wparam == VK_RETURN && !(lparam & (1L << 30))) InterlockedIncrement(&wg_alt_enters); break;   /* not the key's auto-repeat */
    case WM_CLOSE: InterlockedExchange(&wg_closed, 1); return 0;   /* the program's loop ends and destroys the window */
    case WM_DESTROY: InterlockedExchange(&wg_closed, 1); return 0;
    case WM_ERASEBKGND: return 1;   /* the API owns every pixel of the client area */
    case WM_PAINT: ValidateRect(hwnd, NULL); return 0;
    case WM_KEYDOWN: if (wparam == VK_ESCAPE) InterlockedExchange(&wg_closed, 1); break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}
static void wg_pump(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) { if (msg.message == WM_QUIT) InterlockedExchange(&wg_closed, 1); TranslateMessage(&msg); DispatchMessageW(&msg); }
}
/* A top-level window whose client area is width x height (popup = no frame, at 0,0: fullscreen style). */
static HWND wg_window(int width, int height, int popup) {
    static int registered; HINSTANCE instance = GetModuleHandleW(NULL);
    if (!registered) {
        WNDCLASSW wc = {.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW, .lpfnWndProc = wg_window_proc, .hInstance = instance,
                        .hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW), .lpszClassName = L"NexusWgTest"};
        if (!RegisterClassW(&wc)) { wg_check(0, "RegisterClass", "error=%lu", GetLastError()); return NULL; }
        registered = 1;
    }
    wchar_t title[160]; char narrow[160];
    snprintf(narrow, sizeof(narrow), "%s", wg_args.title ? wg_args.title : "WG"); if (!wg_args.title) snprintf(narrow, sizeof(narrow), "WG %s", wg_name);
    MultiByteToWideChar(CP_UTF8, 0, narrow, -1, title, 160);
    DWORD style = popup ? WS_POPUP : WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
    RECT r = {0, 0, width, height}; AdjustWindowRect(&r, style, FALSE);
    HWND hwnd = CreateWindowExW(0, L"NexusWgTest", title, style, popup ? 0 : CW_USEDEFAULT, popup ? 0 : CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                                NULL, NULL, instance, NULL);
    if (!hwnd) { wg_check(0, "CreateWindow", "error=%lu", GetLastError()); return NULL; }
    if (!wg_args.hidden) { ShowWindow(hwnd, SW_SHOWNORMAL); UpdateWindow(hwnd); }
    wg_pump();
    return hwnd;
}
static void wg_ready(HWND hwnd, const char* stage) {
    RECT window, client; POINT origin = {0, 0};
    GetWindowRect(hwnd, &window); GetClientRect(hwnd, &client); ClientToScreen(hwnd, &origin);
    wg_say("READY stage=%s bits=%d hwnd=%p client=%ld,%ld size=%ld,%ld window=%ld,%ld,%ld,%ld", stage, WG_BITS, (void*)hwnd, origin.x - window.left,
           origin.y - window.top, client.right, client.bottom, window.left, window.top, window.right, window.bottom);
}
/* --quit-file PATH: the hold of stage S ends when "PATH.S" exists; a bare PATH ends every hold. */
static int wg_quit_requested(const char* stage) {
    if (wg_closed) return 1;
    if (!wg_args.quit_file) return 0;
    if (GetFileAttributesA(wg_args.quit_file) != INVALID_FILE_ATTRIBUTES) return 1;
    if (stage) { char path[MAX_PATH]; snprintf(path, sizeof(path), "%s.%s", wg_args.quit_file, stage); if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return 1; }
    return 0;
}
/* Present the scene again and again for at most --hold seconds (until the stage's quit file or a close): the host
 * takes its screendump between READY and the quit file. frame() returns 0 to stop. */
static void wg_hold(HWND hwnd, const char* stage, int (*frame)(void*), void* context) {
    if (wg_args.hold_ms <= 0) return;
    wg_ready(hwnd, stage);
    double end = wg_now() + wg_args.hold_ms / 1000.0; int frames = 0;
    while (wg_now() < end && !wg_quit_requested(stage)) { wg_pump(); if (frame && !frame(context)) break; frames++; Sleep(15); }
    wg_say("INFO stage=%s held-frames=%d closed=%ld", stage, frames, (long)wg_closed);
}

/* A stage without a picture of its own (the desktop before / after): "PAUSE stage=S", then wait like wg_hold. */
static void wg_pause(const char* stage) {
    if (wg_args.hold_ms <= 0) return;
    wg_say("PAUSE stage=%s", stage);
    double end = wg_now() + wg_args.hold_ms / 1000.0;
    while (wg_now() < end && !wg_quit_requested(stage)) { wg_pump(); Sleep(15); }
}

/* ---- the scene ---- */
enum { WG_PLAIN, WG_TEXTURED, WG_LIT, WG_BLEND };
struct wg_quad { float x0, y0, x1, y1, z; float r, g, b, a; int kind; };
/* In draw order. z: 0 near .. 1 far (depth test LESS, clear 1.0). */
static const struct wg_quad wg_quads[] = {
    {0.050f, 0.10f, 0.300f, 0.40f, 0.5f, 1, 0, 0, 1, WG_PLAIN},      /* red */
    {0.375f, 0.10f, 0.625f, 0.40f, 0.5f, 0, 1, 0, 1, WG_PLAIN},      /* green */
    {0.700f, 0.10f, 0.950f, 0.40f, 0.5f, 0, 0, 1, 1, WG_PLAIN},      /* blue */
    {0.375f, 0.44f, 0.625f, 0.56f, 0.5f, 0, 1, 0, 1, WG_LIT},        /* lit: material (0,1,0), light at 60 degrees */
    {0.050f, 0.60f, 0.300f, 0.90f, 0.5f, 1, 1, 1, 1, WG_TEXTURED},   /* 2x2 texture */
    {0.375f, 0.60f, 0.625f, 0.90f, 0.2f, 1, 1, 1, 1, WG_PLAIN},      /* depth: near white ... */
    {0.375f, 0.60f, 0.625f, 0.90f, 0.8f, 1, 0, 0, 1, WG_PLAIN},      /* ... then far red, must lose */
    {0.700f, 0.60f, 0.950f, 0.90f, 0.5f, 0, 0, 0, 1, WG_PLAIN},      /* blend: black ... */
    {0.700f, 0.60f, 0.950f, 0.90f, 0.4f, 1, 1, 1, 0.5f, WG_BLEND},   /* ... white at alpha 0.5 over it */
};
#define WG_QUADS ((int)(sizeof(wg_quads) / sizeof(wg_quads[0])))
#define WG_CLEAR_R 0
#define WG_CLEAR_G 64
#define WG_CLEAR_B 128
/* The 2x2 texture, row 0 = top row of the quad: yellow magenta / cyan white. RGBA bytes. */
static const unsigned char wg_texture_rgba[16] = {255, 255, 0, 255, 255, 0, 255, 255, 0, 255, 255, 255, 255, 255, 255, 255};
struct wg_sample { float x, y; unsigned char r, g, b; unsigned char tolerance; const char* what; };
static const struct wg_sample wg_samples[] = {
    {0.015f, 0.03f, 0, 64, 128, 6, "background"},      {0.500f, 0.97f, 0, 64, 128, 6, "background-bottom"},
    {0.175f, 0.25f, 255, 0, 0, 6, "red"},              {0.500f, 0.25f, 0, 255, 0, 6, "green"},
    {0.825f, 0.25f, 0, 0, 255, 6, "blue"},             {0.500f, 0.50f, 0, 128, 0, 14, "lit"},
    {0.110f, 0.67f, 255, 255, 0, 6, "texel-yellow"},   {0.240f, 0.67f, 255, 0, 255, 6, "texel-magenta"},
    {0.110f, 0.83f, 0, 255, 255, 6, "texel-cyan"},     {0.240f, 0.83f, 255, 255, 255, 6, "texel-white"},
    {0.500f, 0.75f, 255, 255, 255, 6, "depth"},        {0.825f, 0.75f, 128, 128, 128, 10, "blend"},
};
#define WG_SAMPLES ((int)(sizeof(wg_samples) / sizeof(wg_samples[0])))
/* Check a read-back image. pixels: rows of 4-byte pixels, pitch bytes per row; bottom_up: row 0 is the bottom row
 * (glReadPixels); bgr: byte order B,G,R,x (GDI, Direct3D X8R8G8B8) instead of R,G,B,x. */
static int wg_verify(const char* stage, const unsigned char* pixels, int width, int height, int pitch, int bottom_up, int bgr) {
    int bad = 0; char detail[1024] = ""; size_t used = 0;
    for (int i = 0; i < WG_SAMPLES; i++) {
        const struct wg_sample* s = &wg_samples[i];
        int x = (int)(s->x * width), y = (int)(s->y * height); if (x >= width) x = width - 1; if (y >= height) y = height - 1;
        const unsigned char* p = pixels + (size_t)(bottom_up ? height - 1 - y : y) * pitch + (size_t)x * 4;
        int r = bgr ? p[2] : p[0], g = p[1], b = bgr ? p[0] : p[2];
        if (abs(r - s->r) > s->tolerance || abs(g - s->g) > s->tolerance || abs(b - s->b) > s->tolerance) {
            bad++;
            if (used < sizeof(detail) - 80) used += (size_t)snprintf(detail + used, sizeof(detail) - used, " %s=%d,%d,%d(want %d,%d,%d)", s->what, r, g, b, s->r, s->g, s->b);
        }
    }
    char what[160]; snprintf(what, sizeof(what), "%s: read-back pixels match the scene (%d samples, %dx%d)", stage, WG_SAMPLES, width, height);
    return wg_check(!bad, what, bad ? "wrong:%s" : NULL, detail);
}
/* Lighting of the WG_LIT quad: unit normal faces the viewer, the light arrives at 60 degrees: diffuse factor 0.5. */
#define WG_LIGHT_SIN 0.8660254f
#define WG_LIGHT_COS 0.5f

/* ---- benchmark scenes (shared numbers) ---- */
#define WG_BENCH_OBJECTS 300            /* "tri": 300 objects x 12 triangles = 3600 lit textured triangles, half blended */
#define WG_BENCH_FILL_LAYERS 12         /* "fill": 12 blended textured full-window quads */
#define WG_BENCH_TEXTURE 64
static void wg_bench_texture(unsigned char* rgba) {   /* 64x64 checker with a soft gradient, alpha 255 */
    for (int y = 0; y < WG_BENCH_TEXTURE; y++) for (int x = 0; x < WG_BENCH_TEXTURE; x++) {
        unsigned char* p = rgba + (y * WG_BENCH_TEXTURE + x) * 4; int on = ((x >> 3) ^ (y >> 3)) & 1;
        p[0] = (unsigned char)(on ? 255 : 60 + x * 2); p[1] = (unsigned char)(on ? 220 : 60 + y * 2); p[2] = (unsigned char)(on ? 180 : 200); p[3] = 255;
    }
}
/* A unit cube: 24 vertices (position, normal, uv), 36 indices. */
static const float wg_cube_faces[6][3] = {{0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}};
struct wg_vertex { float x, y, z, nx, ny, nz, u, v; };
static void wg_cube(struct wg_vertex* v, unsigned short* index) {
    for (int f = 0; f < 6; f++) {
        const float* n = wg_cube_faces[f]; float a[3] = {n[1], n[2], n[0]}, b[3] = {n[1] * a[2] - n[2] * a[1], n[2] * a[0] - n[0] * a[2], n[0] * a[1] - n[1] * a[0]};
        for (int k = 0; k < 4; k++) {
            float s = (k == 1 || k == 2) ? 0.5f : -0.5f, t = (k >= 2) ? 0.5f : -0.5f; struct wg_vertex* o = &v[f * 4 + k];
            o->x = n[0] * 0.5f + a[0] * s + b[0] * t; o->y = n[1] * 0.5f + a[1] * s + b[1] * t; o->z = n[2] * 0.5f + a[2] * s + b[2] * t;
            o->nx = n[0]; o->ny = n[1]; o->nz = n[2]; o->u = s + 0.5f; o->v = t + 0.5f;
        }
        unsigned short base = (unsigned short)(f * 4); unsigned short* i = index + f * 6;
        i[0] = base; i[1] = (unsigned short)(base + 1); i[2] = (unsigned short)(base + 2); i[3] = base; i[4] = (unsigned short)(base + 2); i[5] = (unsigned short)(base + 3);
    }
}
/* Object i of the "tri" scene at time t: position in a 20 x 15 grid (x,y in -1..1), z, rotation angle, alpha. */
static void wg_bench_object(int i, double t, float* x, float* y, float* z, float* angle, float* alpha) {
    int col = i % 20, row = i / 20;
    *x = -0.95f + col * 0.1f; *y = -0.93f + row * 0.133f; *z = 0.3f + (float)((i * 37) % 100) * 0.004f;
    *angle = (float)(t * (0.6 + (i % 7) * 0.15) + i); *alpha = (i & 1) ? 0.6f : 1.0f;
}
/* World matrix of object i at time t: scale 0.07, rotation about (0.6,0.8,0), translation. The 16 floats are a
 * column-major column-vector matrix (glLoadMatrixf) = a row-major row-vector matrix (D3DMATRIX): the same memory.
 * The scene's view volume is x,y in -1..1 and z in 0..1 (0 nearest) with the viewer looking along +z. */
#include <math.h>
static void wg_bench_world(int i, double t, float m[16], float* alpha) {
    float x, y, z, angle; wg_bench_object(i, t, &x, &y, &z, &angle, alpha);
    float c = (float)cos(angle), s = (float)sin(angle), k = 1 - c, ax = 0.6f, ay = 0.8f, az = 0.0f, scale = 0.07f;
    float r[9] = {c + ax * ax * k, ax * ay * k - az * s, ax * az * k + ay * s,
                  ay * ax * k + az * s, c + ay * ay * k, ay * az * k - ax * s,
                  az * ax * k - ay * s, az * ay * k + ax * s, c + az * az * k};   /* r[row*3+col], column vectors */
    for (int col = 0; col < 3; col++) { for (int row = 0; row < 3; row++) m[col * 4 + row] = r[row * 3 + col] * scale; m[col * 4 + 3] = 0; }
    m[12] = x; m[13] = y; m[14] = z; m[15] = 1;
}
/* Projection for OpenGL clip space from that view volume: z 0..1 -> -1..1 (column-major). Direct3D uses identity. */
static const float wg_bench_gl_projection[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 2, 0, 0, 0, -1, 1};
/* The light of the benchmark scenes: direction TOWARDS the light (unit), in world space. */
#define WG_BENCH_LIGHT_X 0.37139f
#define WG_BENCH_LIGHT_Y 0.55709f
#define WG_BENCH_LIGHT_Z (-0.74278f)
/* Next mip level (box filter) of a square RGBA image of the given size; returns the new size. */
static int wg_mip_next(const unsigned char* source, int size, unsigned char* target) {
    int half = size / 2;
    for (int y = 0; y < half; y++) for (int x = 0; x < half; x++) for (int c = 0; c < 4; c++)
        target[(y * half + x) * 4 + c] = (unsigned char)((source[((2 * y) * size + 2 * x) * 4 + c] + source[((2 * y) * size + 2 * x + 1) * 4 + c] +
                                                         source[((2 * y + 1) * size + 2 * x) * 4 + c] + source[((2 * y + 1) * size + 2 * x + 1) * 4 + c] + 2) / 4);
    return half;
}
/* Tint of fill layer k (blended at alpha 0.3). */
static void wg_bench_layer(int k, double t, float* r, float* g, float* b, float* shift) {
    *r = 0.5f + 0.5f * (float)sin(k * 1.3 + t); *g = 0.5f + 0.5f * (float)sin(k * 2.1 + t * 0.7); *b = 0.5f + 0.5f * (float)cos(k * 0.7 + t * 1.3);
    *shift = (float)(k * 0.13 + t * 0.05);
}
struct wg_bench_result { int frames; double seconds; };
static void wg_bench_report(const char* scene, int width, int height, int vsync, struct wg_bench_result r, const char* extra) {
    wg_say("BENCH scene=%s size=%dx%d vsync=%d frames=%d seconds=%.3f fps=%.2f%s%s", scene, width, height, vsync, r.frames, r.seconds,
           r.seconds > 0 ? r.frames / r.seconds : 0.0, extra ? " " : "", extra ? extra : "");
}
/* The frame counter shown in the top-left corner while benchmarking: 16 cells of 8x8 pixels, bit i of the frame
 * number white or black, between a white and a black guard cell (the host reads it from screendumps). */
#define WG_COUNTER_CELL 8
#define WG_COUNTER_BITS 16
#pragma GCC diagnostic pop
#endif
