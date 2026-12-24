/* A window host without a display, for tests of the built-in applications.
 *
 * It stands in for arch/x86_64/aurora_app.c: the application under test (#include its .c file after this one) draws
 * into memory with the real toolkit, and the test presses its controls by id (h_press), types (h_type, h_key) and lets
 * time pass (h_settle), in the order in which aurora_app.c delivers these events. */
#ifndef AURORA_APP_HOST_H
#define AURORA_APP_HOST_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
#include <assert.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "../arch/x86_64/aurora_graphics.h"
#include "../arch/x86_64/aurora_host.h"
#include "../arch/x86_64/aurora_ui.h"
#include "../kernel/gui.h"
#include "../kernel/window.h"

static struct {
    window_t window; const struct app_hooks* hooks; uint32_t* pixels; int w, h, px, py, clicks, watched; unsigned mods;
    bool redraw, animate, closed; char* clipboard; size_t clipboard_size; int frames;
} host = {.watched = -1, .px = -1, .py = -1, .clicks = 1};

/* ---- kernel/framebuffer.h ---- */
void fb_flip(void) { host.redraw = true; }
void fb_flip_full(void) { host.redraw = true; }
void fb_flip_legacy(void) { host.redraw = true; }
void fb_flip_region(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; host.redraw = true; }
void fb_mark_dirty(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; host.redraw = true; }
void fb_mark_dirty_all(void) { host.redraw = true; }
void aurora_child_disconnect(void) {}

/* ---- aurora_host.h ---- */
uint64_t app_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
void app_hooks(const struct app_hooks* h) { host.hooks = h; }
void app_unified(int header) { (void)header; }
void app_size(int w, int h, int min_w, int min_h) { (void)min_w; (void)min_h; host.w = w; host.h = h; }
void app_resize(int w, int h) { host.w = w; host.h = h; host.redraw = true; }
void app_title(const char* title) { snprintf(host.window.title, sizeof(host.window.title), "%s", title); }
void app_redraw(void) { host.redraw = true; }
void app_animate(void) { host.animate = true; }
int app_clicks(void) { return host.clicks; }
unsigned app_mods(void) { return host.mods; }
bool app_focused(void) { return true; }
bool app_maximized(void) { return false; }
void app_quit(void) { host.closed = true; }
void app_watch(int fd) { host.watched = fd; }
void app_pointer(int* x, int* y) { *x = host.px; *y = host.py; }
void app_copy(const char* text, size_t size) { free(host.clipboard); host.clipboard = malloc(size + 1); assert(host.clipboard); memcpy(host.clipboard, text, size); host.clipboard[size] = 0; host.clipboard_size = size; }
void app_paste(void (*done)(const char* text, size_t size)) { if (host.clipboard) done(host.clipboard, host.clipboard_size); }

/* ---- kernel/window.h ---- */
int window_create(const char* title, int x, int y, int w, int h, win_draw_fn draw, win_key_fn key) {
    (void)x; (void)y; assert(!host.window.active); host.window = (window_t){.active = true, .w = w, .h = h, .draw = draw, .on_key = key};
    app_title(title); host.w = w * 8; host.h = h * 16; return 0;
}
void window_set_on_click(int id, win_click_fn click) { assert(!id); host.window.on_click = click; }
void window_destroy(int id) { assert(!id); if (!host.hooks || !host.hooks->close || host.hooks->close()) host.closed = true; }
bool window_content_px(int id, int* x, int* y, int* w, int* h) { assert(!id); if (x) *x = 0; if (y) *y = 0; if (w) *w = host.w; if (h) *h = host.h; return true; }

/* ---- what a test does ---- */
static void h_frame(void) {
    static int w, h; if (w != host.w || h != host.h) { w = host.w; h = host.h; free(host.pixels); host.pixels = calloc((size_t)w * h, 4); assert(host.pixels); aurora_canvas_scaled(host.pixels, w, h, 120); gui_init(); }
    host.window.pw = w; host.window.ph = h; host.redraw = host.animate = false; host.frames++; ui_frame_begin(w, h); host.window.draw(0, 0, 0, w / 8, h / 16); ui_frame_overlays();
}
static void h_step(void) { if (host.hooks && host.hooks->tick && host.hooks->tick()) host.redraw = true; ui_overlay_tick(app_ms()); h_frame(); }
/* Ticks and frames until the condition holds (10 s at most): work in child processes, scrolling, searches. */
#define h_settle(condition) do { uint64_t until_ = app_ms() + 10000; for (h_step(); !(condition); h_step()) { assert(app_ms() < until_); struct pollfd p_ = {host.watched, POLLIN, 0}; poll(&p_, host.watched >= 0, 10); } } while (0)
static bool h_find(int id, int* fx, int* fy) {   /* the middle of a control's visible part */
    int x0 = host.w, y0 = host.h, x1 = -1, y1 = -1;
    for (int y = 1; y < host.h; y += 2) for (int x = 1; x < host.w; x += 2) if (ui_at(x, y) == id) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
    if (x1 < 0) return false; *fx = (x0 + x1) / 2; *fy = (y0 + y1) / 2; return true;
}
static void h_press_at(int x, int y) {
    host.px = x; host.py = y; ui_pointer(x, y, true);
    if (!ui_overlay_press(x, y)) { host.window.on_click(0, x, y); if (host.hooks && host.hooks->drag && !host.closed) { host.hooks->drag(x, y, 0); host.hooks->drag(x, y, 2); } }
    ui_pointer(x, y, false); if (!host.closed) h_frame();
}
static void h_drag_to(int x, int y, int to_x, int to_y) {
    host.px = x; host.py = y; ui_pointer(x, y, true); host.window.on_click(0, x, y); host.hooks->drag(x, y, 0);
    for (int i = 1; i <= 4; i++) { host.px = x + (to_x - x) * i / 4; host.py = y + (to_y - y) * i / 4; ui_pointer(host.px, host.py, true); host.hooks->drag(host.px, host.py, 1); h_frame(); }
    host.hooks->drag(to_x, to_y, 2); ui_pointer(to_x, to_y, false); h_frame();
}
static void h_press_line(int line, int id) {
    int x, y; h_frame(); if (!h_find(id, &x, &y)) {
        fprintf(stderr, "line %d: control %d:%d is not on the screen; there are", line, UI_KIND(id), UI_INDEX(id)); int last = 0;
        for (y = 2; y < host.h; y += 8) for (x = 2; x < host.w; x += 8) { int at = ui_at(x, y); if (at && at != last) fprintf(stderr, " %d:%d", UI_KIND(at), UI_INDEX(at)); if (at) last = at; }
        fputc('\n', stderr); abort();
    }
    h_press_at(x, y);
}
#define h_press(id) h_press_line(__LINE__, id)
static void h_press_twice_line(int line, int id) { host.clicks = 1; h_press_line(line, id); host.clicks = 2; int x = host.px, y = host.py; h_press_at(x, y); host.clicks = 1; }
#define h_press_twice(id) h_press_twice_line(__LINE__, id)
static void h_key(uint32_t sym, unsigned mods) { host.mods = mods; if (!ui_overlay_key(sym, mods, "") && host.hooks->key) host.hooks->key(sym, mods, ""); host.mods = 0; if (!host.closed) h_frame(); }
static void h_type(const char* text) {   /* ASCII, or one UTF-8 character */
    for (const char* p = text; *p;) {
        char one[8] = {0}; int n = (*p & 0x80) == 0 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : 4; memcpy(one, p, (size_t)n); p += n;
        uint32_t sym = n > 1 ? 0x1000000 : *one == '\n' ? XKB_KEY_Return : (uint32_t)*one; if (*one == '\n') one[0] = 0;
        if (!ui_overlay_key(sym, 0, one)) host.hooks->key(sym, 0, one);
    }
    if (!host.closed) h_frame();
}
static void host_close(void) { if (host.hooks && host.hooks->cleanup) host.hooks->cleanup(); free(host.pixels); free(host.clipboard); memset(&host, 0, sizeof(host)); host.watched = -1; host.clicks = 1; }
/* ---- aurora_launch.h: programs are not started, only written down ("folder|argument|argument...") ---- */
#ifdef HOST_RECORDS_STARTS
#include "../arch/x86_64/aurora_launch.h"
static char h_started[8192]; static int h_starts;
bool app_start(const char* folder, char* const argv[]) {
    int n = snprintf(h_started, sizeof(h_started), "%s", folder ? folder : ""); for (int i = 0; argv[i]; i++) n += snprintf(h_started + n, sizeof(h_started) - (size_t)n, "|%s", argv[i]); h_starts++; return true;
}
bool app_start_aurora(const char* name, const char* argument) { char* argv[] = {"aurora", (char*)name, (char*)argument, NULL}; return app_start(NULL, argv); }
bool app_start_browser(const char* path) { char* argv[] = {"browser", (char*)path, NULL}; return app_start(NULL, argv); }
int app_open_file(const char* path) { char* argv[] = {"open", (char*)path, NULL}; return app_start(NULL, argv) ? 0 : 1; }
bool app_open_chosen(const char* path) { (void)path; return false; }       /* no Default Apps choice */
bool app_open_document(const char* path) { char* argv[] = {"document", (char*)path, NULL}; return app_start(NULL, argv); }
const struct builtin_app* builtin_app(const char* name) { (void)name; return NULL; }
#endif
#endif
