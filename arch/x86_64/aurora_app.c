/* Aurora applications: every built-in application is this one program (aurora-app NAME). This file is the window host:
 * the Wayland connection, the window frame (shadow, rounded corners, window buttons, resizing from every edge), input,
 * clipboard and the paint loop. The applications draw with aurora_ui.h and talk to the window through kernel/window.h
 * and aurora_host.h.
 *
 * A window is drawn into a private canvas of its own size and then put into an ARGB buffer that is MARGIN pixels larger
 * on every side for the shadow (xdg_surface.set_window_geometry tells the desktop where the window itself is). Only the
 * rows that changed since the last frame are copied and reported as damage. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "aurora_graphics.h"
#include "aurora_conf.h"
#include "aurora_host.h"
#include "aurora_ui.h"
#include "aurora_apps.h"
#include "aurora_dialogs.h"
#include "aurora_authdialog.h"
#include "aurora_a11y_client.h"
#include "aurora_clipboard_app.h"
#include "aurora_notifications.h"
#include "aurora_settings.h"
#include "aurora_launch.h"
#include "aurora_screenshot.h"
#include "aurora_sharepicker.h"
int aurora_network_apply(void);                /* aurora_network.c: aurora-app network --apply */
int aurora_wifi_cli(int argc, char** argv);   /* aurora_wifi.c: aurora-app network --wifi ... */
#include "../../kernel/window.h"
#include "../../kernel/macui.h"
#include "../../kernel/appui.h"

#define MARGIN 40      /* room for the shadow; exact at every display scale in steps of 2.5 % */
#define RADIUS 12
#define TITLE_H 36     /* title bar of a window whose application draws no header itself */
#define GRIP 6         /* resizing zone inside the edge, GRIP_OUT outside */
#define GRIP_OUT 8

volatile uint32_t system_ticks;
static window_t window;
static struct wl_display* display; static struct wl_compositor* compositor; static struct wl_shm* shm; static struct wl_seat* seat;
static struct wl_keyboard* keyboard; static struct wl_pointer* pointer; static struct xdg_wm_base* shell;
static struct wl_surface* surface; static struct xdg_surface* xdg; static struct xdg_toplevel* top; static struct wl_buffer* buffer;
static struct wl_data_device_manager* data_manager; static struct wl_data_device* data_device;
static struct xkb_context* key_context; static struct xkb_keymap* key_map; static struct xkb_state* key_state;
static uint32_t* pixels; static size_t buffer_size;            /* the shared ARGB buffer */
static uint32_t *canvas, *shown;                               /* what the application draws; what the buffer holds */
static int width, height, min_width, min_height;               /* logical window size */
static int canvas_w, canvas_h, buffer_w, buffer_h, buffer_scale_used = 120, margin_used = -1;
static int mouse_x = -1000, mouse_y = -1000; static bool mouse_inside, mouse_down;
/* HiDPI: the scale (1/120) to render at: wp_fractional_scale_v1's preferred scale (drawn at the physical size, shown
 * through a wp_viewport at the logical size), else the largest wl_output scale the surface is on (buffer scale). */
static struct wp_fractional_scale_manager_v1* fractional_manager; static struct wp_fractional_scale_v1* fractional;
static struct wp_viewporter* viewporter; static struct wp_viewport* viewport;
static struct { struct wl_output* output; int scale; bool entered; } outputs[8]; static int output_count, preferred_scale;
static struct zwp_idle_inhibit_manager_v1* idle_manager; static struct zwp_idle_inhibitor_v1* idle_inhibitor;
static bool busy, configured, closed, redraw = true, maximized, fullscreen, chrome = true, tiled, focused = true, animate, frame_pending, frame_stale = true;
static const char* app;
static uint32_t repeating_key, press_serial, enter_serial; static int repeat_rate, repeat_delay; static uint64_t repeat_at;
static int click_count, click_x, click_y; static uint64_t click_time;
static void (*drag_hook)(int x, int y, int phase); static bool dragging;
static const struct app_hooks* hooks; static uint64_t next_tick;
static bool unified; static int header_height; static int watched = -1;

static int render_scale(void) {
    if (preferred_scale >= 120 && preferred_scale <= 480 && viewport) return preferred_scale;
    int k = 1; for (int i = 0; i < output_count; i++) if (outputs[i].entered && outputs[i].scale > k) k = outputs[i].scale;
    if (preferred_scale > 120 && !viewport) k = (preferred_scale + 119) / 120;
    return k > 4 ? 480 : k * 120;
}
static int margin(void) { return maximized || tiled ? 0 : MARGIN; }
static int content_y(void) { return unified ? 0 : TITLE_H; }

/* ---- what kernel/framebuffer.h promises to the drawing code ---- */
void fb_flip(void) { redraw = true; }
void fb_flip_full(void) { redraw = true; }
void fb_flip_legacy(void) { redraw = true; }
void fb_flip_region(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; redraw = true; }
void fb_mark_dirty(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; redraw = true; }
void fb_mark_dirty_all(void) { redraw = true; }
void aurora_child_disconnect(void) { if (display) close(wl_display_get_fd(display)); }

/* ---- aurora_host.h ---- */
uint64_t app_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
void app_hooks(const struct app_hooks* h) { hooks = h; if (h && h->drag) drag_hook = h->drag; }
void app_unified(int header) { unified = true; header_height = header; }
void app_size(int w, int h, int min_w, int min_h) { width = window.pw = w; height = window.ph = h; min_width = min_w; min_height = min_h; }
void app_resize(int w, int h) { if (maximized || tiled) return; width = w < min_width ? min_width : w; height = h < min_height ? min_height : h; redraw = true; }
void app_title(const char* title) { if (!strcmp(window.title, title)) return; snprintf(window.title, sizeof(window.title), "%s", title); if (top) xdg_toplevel_set_title(top, window.title); redraw = true; }
void app_redraw(void) { redraw = true; }
void app_animate(void) { animate = true; }
int app_clicks(void) { return click_count; }
bool app_focused(void) { return focused; }
static uint64_t calm_since;   /* 0: without the keyboard */
bool app_calm(bool pressed) {
    uint64_t now = app_ms(); bool calm = calm_since && now - calm_since >= 700;
    if (pressed && calm_since && !calm) calm_since = now;
    return calm;
}
bool app_maximized(void) { return maximized; }
bool app_fullscreen(void) { return fullscreen; }
void app_set_fullscreen(bool on) { if (!top) return; if (on) xdg_toplevel_set_fullscreen(top, NULL); else xdg_toplevel_unset_fullscreen(top); }
void app_keep_awake(bool on) {
    if (on && !idle_inhibitor && idle_manager && surface) { idle_inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(idle_manager, surface); wl_surface_commit(surface); }
    else if (!on && idle_inhibitor) { zwp_idle_inhibitor_v1_destroy(idle_inhibitor); idle_inhibitor = NULL; }
}
void app_quit(void) { closed = true; }
void app_watch(int fd) { watched = fd; }
void app_pointer(int* x, int* y) { *x = mouse_x; *y = mouse_y - content_y(); }
unsigned app_mods(void) {
    if (!key_state) return 0;
    return (xkb_state_mod_name_is_active(key_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0 ? APP_SHIFT : 0) | (xkb_state_mod_name_is_active(key_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0 ? APP_CTRL : 0) |
        (xkb_state_mod_name_is_active(key_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0 ? APP_ALT : 0) | (xkb_state_mod_name_is_active(key_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0 ? APP_SUPER : 0);
}

/* ---- kernel/window.h ---- */
int window_create(const char* title, int x, int y, int w, int h, win_draw_fn draw, win_key_fn key) {
    (void)x; (void)y; if (window.active) return -1;
    window = (window_t){.active = true, .id = 0, .w = w, .h = h, .pw = w * 8, .ph = h * 16, .flags = WIN_VISIBLE | WIN_FOCUSED | WIN_MOVABLE | WIN_CLOSABLE | WIN_RESIZABLE, .draw = draw, .on_key = key};
    snprintf(window.title, sizeof(window.title), "%s", title); width = window.pw; height = window.ph; return 0;
}
window_t* window_get(int id) { return id == 0 && window.active ? &window : NULL; }
int window_get_focused(void) { return focused && window.active ? 0 : -1; }
int window_count(void) { return window.active ? 1 : 0; }
void window_set_on_click(int id, win_click_fn click) { if (window_get(id)) window.on_click = click; }
bool window_content_px(int id, int* x, int* y, int* w, int* h) {
    if (!window_get(id)) return false;
    if (x) *x = 0; if (y) *y = content_y(); if (w) *w = width; if (h) *h = height - content_y(); return true;
}
void window_send_key(char key) { if (window.on_key) window.on_key(0, key); redraw = true; }
void window_send_click(int id, int x, int y) { if (window_get(id) && window.on_click) window.on_click(id, x, y); redraw = true; }
void window_destroy(int id) { if (window_get(id) && (!hooks || !hooks->close || hooks->close())) closed = true; redraw = true; }
void window_minimize(int id) { if (window_get(id) && top) xdg_toplevel_set_minimized(top); }
void window_maximize(int id) { if (window_get(id) && top) xdg_toplevel_set_maximized(top); }
void window_restore(int id) { if (window_get(id) && top) xdg_toplevel_unset_maximized(top); }

/* ---- buffers and the window frame ---- */
static void release_buffer(void* data, struct wl_buffer* b) { (void)data; if (b == buffer) busy = false; }
static const struct wl_buffer_listener buffer_listener = {release_buffer};
static void free_buffers(void) {
    if (buffer) wl_buffer_destroy(buffer);
    if (pixels) munmap(pixels, buffer_size);
    free(canvas); free(shown); buffer = NULL; pixels = canvas = shown = NULL; buffer_size = 0; busy = false;
}
static bool make_buffer(void) {
    int scale = render_scale(), m = margin(), cw = (int)(((int64_t)width * scale + 119) / 120), ch = (int)(((int64_t)height * scale + 119) / 120), pm = (m * scale + 60) / 120, bw = cw + 2 * pm, bh = ch + 2 * pm;
    if (buffer && canvas_w == cw && canvas_h == ch && buffer_scale_used == scale && margin_used == m) return true;
    free_buffers(); if (width < 120 || height < 80 || (uint64_t)bw * bh > INT32_MAX / 4) return false;
    buffer_size = (size_t)bw * bh * 4; int fd = memfd_create("aurora-app", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)buffer_size)) { if (fd >= 0) close(fd); return false; }
    pixels = mmap(NULL, buffer_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (pixels == MAP_FAILED) { pixels = NULL; close(fd); return false; }
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, (int32_t)buffer_size); close(fd); if (!pool) { free_buffers(); return false; }
    buffer = wl_shm_pool_create_buffer(pool, 0, bw, bh, bw * 4, m ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888); wl_shm_pool_destroy(pool);
    canvas = malloc((size_t)cw * ch * 4); shown = malloc((size_t)cw * ch * 4); if (!buffer || !canvas || !shown) { free_buffers(); return false; }
    wl_buffer_add_listener(buffer, &buffer_listener, NULL); canvas_w = cw; canvas_h = ch; buffer_w = bw; buffer_h = bh; margin_used = m; frame_stale = true;
    if (viewport) wp_viewport_set_destination(viewport, width + 2 * m, height + 2 * m); else wl_surface_set_buffer_scale(surface, scale / 120);
    xdg_surface_set_window_geometry(xdg, m, m, width, height);
    struct wl_region* region = wl_compositor_create_region(compositor);   /* nothing below these pixels shows: the desktop need not draw it */
    if (m) { wl_region_add(region, m + RADIUS + 1, m, width - 2 * RADIUS - 2, height); wl_region_add(region, m, m + RADIUS + 1, width, height - 2 * RADIUS - 2); } else wl_region_add(region, 0, 0, width, height);
    wl_surface_set_opaque_region(surface, region); wl_region_destroy(region);
    region = wl_compositor_create_region(compositor); int out = m ? GRIP_OUT : 0; wl_region_add(region, m - out, m - out, width + 2 * out, height + 2 * out);
    wl_surface_set_input_region(surface, region); wl_region_destroy(region);
    aurora_canvas_scaled(canvas, cw, ch, scale); gui_init();
    if (scale != buffer_scale_used || scale != 120) { printf("[64] AURORA APP SCALE app=%s scale=%d buffer=%dx%d size=%dx%d\n", app, scale, bw, bh, width + 2 * m, height + 2 * m); fflush(stdout); }
    buffer_scale_used = scale; return true;
}
/* Shadow strength (0..255) at a buffer pixel: a wide soft one below the window and a tight dark edge around it. */
static float outside(float x, float y, float w, float h, float r) {   /* distance from a rounded rectangle at 0,0 */
    float dx = fabsf(x - w / 2) - (w / 2 - r), dy = fabsf(y - h / 2) - (h / 2 - r), ax = dx > 0 ? dx : 0, ay = dy > 0 ? dy : 0, in = dx > dy ? dx : dy;
    return (ax > 0 && ay > 0 ? sqrtf(ax * ax + ay * ay) : ax + ay) + (in < 0 ? in : 0) - r;
}
static int shadow_at(int x, int y) {
    float unit = 120.0f / buffer_scale_used, m = (float)margin_used, px = (x + 0.5f) * unit - m, py = (y + 0.5f) * unit - m, w = (float)width, h = (float)height;
    float soft = 1 - (outside(px, py - 9, w, h, RADIUS + 6) + 6) / 36, tight = 1 - outside(px, py - 1, w, h, RADIUS) / 5, edge = 1.2f - outside(px, py, w, h, RADIUS);
    soft = soft < 0 ? 0 : soft > 1 ? 1 : soft; tight = tight < 0 ? 0 : tight > 1 ? 1 : tight; edge = edge < 0 ? 0 : edge > 1 ? 1 : edge;
    float a = (focused ? 0.40f : 0.24f) * soft * soft + 0.16f * tight * tight; a = a + (1 - a) * 0.42f * edge; return (int)(a * 255);
}
static void draw_margin(void) {
    int pm = (buffer_w - canvas_w) / 2; if (!pm) return;
    for (int y = 0; y < buffer_h; y++) { uint32_t* row = pixels + (size_t)y * buffer_w; bool inside = y >= pm && y < pm + canvas_h;
        for (int x = 0; x < buffer_w; x++) { if (inside && x == pm) { x = pm + canvas_w - 1; continue; } row[x] = (uint32_t)shadow_at(x, y) << 24; } }
}
static void put_rows(int from, int to) {   /* canvas rows into the buffer, the corners rounded over the shadow */
    int pm = (buffer_w - canvas_w) / 2, radius = margin_used ? (RADIUS * buffer_scale_used + 60) / 120 : 0; float r = (float)radius;
    for (int y = from; y < to; y++) {
        const uint32_t* in = canvas + (size_t)y * canvas_w; uint32_t* out = pixels + (size_t)(y + pm) * buffer_w + pm; for (int x = 0; x < canvas_w; x++) out[x] = in[x] | 0xFF000000;
        int j = y < radius ? y : y >= canvas_h - radius ? canvas_h - 1 - y : -1; if (j < 0) continue;
        for (int i = 0; i < radius; i++) {
            float dx = r - i - 0.5f, dy = r - j - 0.5f, cover = r - sqrtf(dx * dx + dy * dy) + 0.5f; if (cover >= 1) break; if (cover < 0) cover = 0;
            for (int side = 0; side < 2; side++) {
                int x = side ? canvas_w - 1 - i : i; uint32_t c = in[x]; float under = shadow_at(x + pm, y + pm) * (1 - cover);
                out[x] = (uint32_t)(255 * cover + under) << 24 | (uint32_t)(((c >> 16) & 255) * cover) << 16 | (uint32_t)(((c >> 8) & 255) * cover) << 8 | (uint32_t)((c & 255) * cover);
            }
        }
    }
}
static int light_y(void) { return unified ? (header_height < 60 ? header_height / 2 : 26) : TITLE_H / 2; }
static int light_at(int x, int y) { if (!chrome || fullscreen) return -1; int dy = y - light_y(); if (dy < -9 || dy > 9) return -1; for (int i = 0; i < 3; i++) { int dx = x - (20 + i * 20); if (dx >= -9 && dx <= 9) return i; } return -1; }
static bool lights_hover(int x, int y) { return light_at(x, y) >= 0; }
static void draw_lights(void) {
    if (!chrome || fullscreen) return;
    static const uint32_t colors[3] = {0xFF5F57, 0xFEBC2E, 0x28C840}, marks[3] = {0x7A1510, 0x8A5A05, 0x0B5A16}; int cy = light_y(); bool hover = mouse_inside && lights_hover(mouse_x, mouse_y);
    for (int i = 0; i < 3; i++) {
        int cx = 20 + i * 20; ui_circle(cx, cy, 6, focused || hover ? colors[i] : 0x4C4E56, 255); if (!hover) continue;
        if (i == 0) { ui_line(cx - 2, cy - 2, cx + 2, cy + 2, 1, marks[0], 255); ui_line(cx + 2, cy - 2, cx - 2, cy + 2, 1, marks[0], 255); }
        else { ui_line(cx - 3, cy, cx + 3, cy, 1, marks[i], 255); if (i == 2) ui_line(cx, cy - 3, cx, cy + 3, 1, marks[2], 255); }
    }
}
static void frame_done(void* data, struct wl_callback* callback, uint32_t time) { (void)data; (void)time; wl_callback_destroy(callback); frame_pending = false; redraw = true; }
static const struct wl_callback_listener frame_listener = {frame_done};
static void paint(void) {
    if (!configured || closed || busy || frame_pending || !redraw) return;
    if (!make_buffer()) { perror("Draw Aurora window"); closed = true; return; }
    window.w = width / 8; window.h = height / 16; window.pw = width; window.ph = height; redraw = animate = false;
    ui_frame_begin(width, height); ui_blend_rect(0, 0, width, height, UI_BG, 255);
    aurora_a11y_paint_begin(); if (window.draw) window.draw(0, 0, content_y() / 16, window.w, window.h - content_y() / 16);
    if (!unified) { ui_blend_rect(0, 0, width, TITLE_H, UI_BG, 255); ui_txt_fit_c(width / 2, TITLE_H / 2, width - 170, window.title, 13, 1, focused ? UI_TEXT : UI_FAINT); }
    draw_lights(); ui_frame_overlays(); aurora_a11y_paint_end(app, window.title, focused);   /* the screen reader's view (aurora_a11y_client.h) */
    if (margin_used) ui_rrect_stroke(0, 0, width, height, RADIUS, 0xFFFFFF, focused ? 38 : 26);
    int first = 0, last = canvas_h - 1; size_t row = (size_t)canvas_w * 4;
    if (!frame_stale) {   /* the rows that changed */
        while (first <= last && !memcmp(canvas + (size_t)first * canvas_w, shown + (size_t)first * canvas_w, row)) first++;
        while (last > first && !memcmp(canvas + (size_t)last * canvas_w, shown + (size_t)last * canvas_w, row)) last--;
    } else draw_margin();
    bool changed = first <= last;
    if (changed) {
        int pm = (buffer_w - canvas_w) / 2; put_rows(first, last + 1); memcpy(shown + (size_t)first * canvas_w, canvas + (size_t)first * canvas_w, (size_t)(last - first + 1) * row);
        wl_surface_attach(surface, buffer, 0, 0);
        if (frame_stale) wl_surface_damage_buffer(surface, 0, 0, buffer_w, buffer_h); else wl_surface_damage_buffer(surface, pm, pm + first, canvas_w, last - first + 1);
        busy = true; frame_stale = false;
    }
    if (animate) { struct wl_callback* callback = wl_surface_frame(surface); wl_callback_add_listener(callback, &frame_listener, NULL); frame_pending = true; }
    if (changed || animate) wl_surface_commit(surface);
}

/* ---- window events ---- */
static void configure_surface(void* d, struct xdg_surface* s, uint32_t serial) { (void)d; xdg_surface_ack_configure(s, serial); configured = true; redraw = true; }
static const struct xdg_surface_listener xdg_listener = {configure_surface};
static void configure_top(void* d, struct xdg_toplevel* t, int32_t w, int32_t h, struct wl_array* states) {
    (void)d; (void)t; maximized = tiled = fullscreen = false; uint32_t* state;
    wl_array_for_each(state, states) { if (*state == XDG_TOPLEVEL_STATE_MAXIMIZED || *state == XDG_TOPLEVEL_STATE_FULLSCREEN) maximized = true; if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN) fullscreen = true; if (*state >= XDG_TOPLEVEL_STATE_TILED_LEFT && *state <= XDG_TOPLEVEL_STATE_TILED_BOTTOM) tiled = true; }
    if (w > 0) width = w; if (h > 0) height = h; redraw = true;
}
static void close_top(void* d, struct xdg_toplevel* t) { (void)d; (void)t; window_destroy(0); }
static void top_bounds(void* d, struct xdg_toplevel* t, int32_t w, int32_t h) { (void)d; (void)t; (void)w; (void)h; }
static void top_capabilities(void* d, struct xdg_toplevel* t, struct wl_array* c) { (void)d; (void)t; (void)c; }
static const struct xdg_toplevel_listener top_listener = {.configure = configure_top, .close = close_top, .configure_bounds = top_bounds, .wm_capabilities = top_capabilities};
static void ping(void* d, struct xdg_wm_base* base, uint32_t serial) { (void)d; xdg_wm_base_pong(base, serial); }
static const struct xdg_wm_base_listener shell_listener = {ping};

/* ---- clipboard ---- */
static char* copied; static size_t copied_size; static struct wl_data_offer *selection, *incoming; static int offer_kind, incoming_kind;   /* 0 no text, 1 text, 2 UTF-8 text */
static int paste_fd = -1; static char* pasted; static size_t pasted_size, pasted_room; static void (*paste_done)(const char*, size_t);
static const char* const TEXT_TYPES[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING", "TEXT"};
static void source_target(void* d, struct wl_data_source* s, const char* type) { (void)d; (void)s; (void)type; }
static void source_send(void* d, struct wl_data_source* s, const char* type, int32_t fd) {
    (void)d; (void)s; (void)type; size_t done = 0; fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    while (done < copied_size) { ssize_t n = write(fd, copied + done, copied_size - done); if (n > 0) { done += (size_t)n; continue; } if (n < 0 && errno == EINTR) continue;
        struct pollfd p = {fd, POLLOUT, 0}; if (n < 0 && errno == EAGAIN && poll(&p, 1, 1000) > 0) continue; break; }
    close(fd);
}
static void source_cancelled(void* d, struct wl_data_source* s) { (void)d; wl_data_source_destroy(s); }
static void source_ignore(void* d, struct wl_data_source* s) { (void)d; (void)s; }
static void source_action(void* d, struct wl_data_source* s, uint32_t a) { (void)d; (void)s; (void)a; }
static const struct wl_data_source_listener source_listener = {source_target, source_send, source_cancelled, source_ignore, source_ignore, source_action};
void app_copy(const char* text, size_t size) {
    if (!data_device || !size) return;
    char* keep = malloc(size); if (!keep) return;
    memcpy(keep, text, size); free(copied); copied = keep; copied_size = size;
    struct wl_data_source* source = wl_data_device_manager_create_data_source(data_manager); wl_data_source_add_listener(source, &source_listener, NULL);
    for (unsigned i = 0; i < sizeof(TEXT_TYPES) / sizeof(*TEXT_TYPES); i++) wl_data_source_offer(source, TEXT_TYPES[i]);
    wl_data_device_set_selection(data_device, source, press_serial);
}
static void offer_type(void* d, struct wl_data_offer* o, const char* type) { (void)d; if (o != incoming) return; if (!strcmp(type, TEXT_TYPES[0])) incoming_kind = 2; else if (!incoming_kind && !strcmp(type, "text/plain")) incoming_kind = 1; }
static void offer_number(void* d, struct wl_data_offer* o, uint32_t a) { (void)d; (void)o; (void)a; }
static const struct wl_data_offer_listener offer_listener = {offer_type, offer_number, offer_number};
static void device_offer(void* d, struct wl_data_device* v, struct wl_data_offer* o) { (void)d; (void)v; incoming = o; incoming_kind = 0; wl_data_offer_add_listener(o, &offer_listener, NULL); }
static void device_enter(void* d, struct wl_data_device* v, uint32_t serial, struct wl_surface* s, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer* o) { (void)d; (void)v; (void)s; (void)x; (void)y; if (o) wl_data_offer_accept(o, serial, NULL); }
static void device_leave(void* d, struct wl_data_device* v) { (void)d; (void)v; }
static void device_motion(void* d, struct wl_data_device* v, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)v; (void)t; (void)x; (void)y; }
static void device_drop(void* d, struct wl_data_device* v) { (void)d; (void)v; }
static void device_selection(void* d, struct wl_data_device* v, struct wl_data_offer* o) { (void)d; (void)v; if (selection && selection != o) wl_data_offer_destroy(selection); selection = o; offer_kind = o ? incoming_kind : 0; if (o == incoming) incoming = NULL; }
static const struct wl_data_device_listener device_listener = {device_offer, device_enter, device_leave, device_motion, device_drop, device_selection};
void app_paste(void (*done)(const char*, size_t)) {
    int fds[2]; if (!selection || !offer_kind || paste_fd >= 0 || pipe2(fds, O_CLOEXEC)) return;
    wl_data_offer_receive(selection, offer_kind == 2 ? TEXT_TYPES[0] : "text/plain", fds[1]); close(fds[1]); fcntl(fds[0], F_SETFL, O_NONBLOCK); paste_fd = fds[0]; paste_done = done; pasted_size = 0;
}
static void paste_read(void) {
    for (;;) {
        if (pasted_size + 4096 > pasted_room) { size_t room = pasted_room ? pasted_room * 2 : 65536; char* p = room <= 64u << 20 ? realloc(pasted, room) : NULL; if (!p) break; pasted = p; pasted_room = room; }
        ssize_t n = read(paste_fd, pasted + pasted_size, pasted_room - pasted_size - 1); if (n > 0) { pasted_size += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue; if (n < 0 && errno == EAGAIN) return;
        break;
    }
    close(paste_fd); paste_fd = -1; if (pasted_size && paste_done) { pasted[pasted_size] = 0; paste_done(pasted, pasted_size); } redraw = true;
}

/* ---- keyboard ---- */
static void keymap(void* d, struct wl_keyboard* k, uint32_t format, int fd, uint32_t size) {
    (void)d; (void)k; if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !size) { close(fd); return; }
    char* data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0); int error = errno; close(fd); if (data == MAP_FAILED) { printf("[64] AURORA KEYMAP not readable size=%u: %s\n", size, strerror(error)); fflush(stdout); return; }
    struct xkb_keymap* map = data[size - 1] == 0 ? xkb_keymap_new_from_string(key_context, data, XKB_KEYMAP_FORMAT_TEXT_V1, 0) : NULL;
    if (!map) { size_t zeros = 0; for (uint32_t i = 0; i < size; i++) zeros += !data[i]; printf("[64] AURORA KEYMAP rejected size=%u zeros=%zu last=%d start=%.20s\n", size, zeros, data[size - 1], data); fflush(stdout); }
    munmap(data, size); if (!map) return;
    struct xkb_state* state = xkb_state_new(map); if (!state) { xkb_keymap_unref(map); return; }
    if (key_state) xkb_state_unref(key_state); if (key_map) xkb_keymap_unref(key_map); key_map = map; key_state = state;
}
static void key_enter(void* d, struct wl_keyboard* k, uint32_t serial, struct wl_surface* s, struct wl_array* keys) { (void)d; (void)k; (void)serial; (void)s; (void)keys; if (!focused) frame_stale = true; focused = true; calm_since = app_ms(); ui_theme_load(); redraw = true; }
static void key_leave(void* d, struct wl_keyboard* k, uint32_t serial, struct wl_surface* s) { (void)d; (void)k; (void)serial; (void)s; focused = false; calm_since = 0; frame_stale = true; repeat_at = 0; redraw = true; }
static void deliver_key(uint32_t code) {
    if (closed || !key_state) return;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(key_state, code + 8); char key = 0, utf8[16] = ""; unsigned mods = app_mods(); redraw = true;
    int typed = xkb_state_key_get_utf8(key_state, code + 8, utf8, sizeof(utf8)); if (typed < 0 || typed >= (int)sizeof(utf8)) utf8[0] = 0;
    if (ui_overlay_key(sym, mods, utf8)) return;
    if (hooks && hooks->key && hooks->key(sym, mods, utf8)) return;
    if (mods == APP_CTRL && (sym == XKB_KEY_w || sym == XKB_KEY_W)) { window_destroy(0); return; }   /* every built-in window, unless it uses the key itself (Terminal) */
    if (sym == XKB_KEY_Up) key = (char)0x80; else if (sym == XKB_KEY_Down) key = (char)0x81; else if (sym == XKB_KEY_Left) key = (char)0x82; else if (sym == XKB_KEY_Right) key = (char)0x83;
    else if (sym == XKB_KEY_Home) key = (char)0x84; else if (sym == XKB_KEY_End) key = (char)0x85; else if (sym == XKB_KEY_Escape) key = 27; else if (sym == XKB_KEY_Delete) key = 127;
    else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) key = '\n'; else if (sym == XKB_KEY_BackSpace) key = '\b';
    else if (sym == XKB_KEY_Page_Up || sym == XKB_KEY_Page_Down) { if (hooks && hooks->wheel) hooks->wheel(width / 2, height / 2, 0, sym == XKB_KEY_Page_Up ? -height * 3 / 4 : height * 3 / 4); return; }
    else { uint32_t ch = xkb_state_key_get_utf32(key_state, code + 8); if (ch && ch < 128) key = (char)ch; }
    if (key) window_send_key(key);
}
static void key_event(void* d, struct wl_keyboard* k, uint32_t serial, uint32_t time, uint32_t code, uint32_t state) {
    (void)d; (void)k; (void)time; if (!state) { if (code == repeating_key) repeat_at = 0; return; }
    press_serial = serial; deliver_key(code);
    if (key_map && repeat_rate > 0 && xkb_keymap_key_repeats(key_map, code + 8)) { repeating_key = code; repeat_at = app_ms() + (uint64_t)repeat_delay; }
}
static void modifiers(void* d, struct wl_keyboard* k, uint32_t serial, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) { (void)d; (void)k; (void)serial; if (key_state) xkb_state_update_mask(key_state, depressed, latched, locked, 0, 0, group); }
static void repeat(void* d, struct wl_keyboard* k, int32_t rate, int32_t delay) { (void)d; (void)k; repeat_rate = rate > 0 ? (rate > 1000 ? 1000 : rate) : 0; repeat_delay = delay > 0 ? delay : 0; if (!repeat_rate) repeat_at = 0; }
static const struct wl_keyboard_listener keyboard_listener = {keymap, key_enter, key_leave, key_event, modifiers, repeat};

/* ---- pointer ---- */
static int resize_edge(int x, int y) {   /* xdg_toplevel resize edges at a window position */
    if (maximized || x < -GRIP_OUT || y < -GRIP_OUT || x >= width + GRIP_OUT || y >= height + GRIP_OUT) return 0;
    int near = 16; bool left = x < GRIP, right = x >= width - GRIP, up = y < GRIP - 1, down = y >= height - GRIP; if (!left && !right && !up && !down) return 0;
    if (up || down) { if (x < near) left = true; if (x >= width - near) right = true; } if (left || right) { if (y < near) up = true; if (y >= height - near) down = true; }
    return (up ? 1 : down ? 2 : 0) | (left ? 4 : right ? 8 : 0);
}
static struct { struct wl_surface* surface; struct wl_buffer* buffer; int hot_x, hot_y; } shapes[UI_CURSOR_COUNT]; static int shape_now;
static void set_shape(int shape) {   /* the desktop shows its own arrow until the client sets an image after wl_pointer.enter */
    if (shape == shape_now || !pointer) return;
    if (!shapes[shape].surface) {
        int scale = render_scale(), w = 32, h = 32, pw = (w * scale + 119) / 120, ph = (h * scale + 119) / 120; size_t size = (size_t)pw * ph * 4; int fd = memfd_create("aurora-cursor", MFD_CLOEXEC); if (fd < 0) return;
        uint32_t* image = ftruncate(fd, (off_t)size) ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (image == MAP_FAILED) { close(fd); return; }
        ui_cursor_image(shape, image, pw, ph, scale, &shapes[shape].hot_x, &shapes[shape].hot_y); aurora_canvas_scaled(canvas, canvas_w, canvas_h, buffer_scale_used); munmap(image, size);
        struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, (int32_t)size); close(fd); shapes[shape].buffer = wl_shm_pool_create_buffer(pool, 0, pw, ph, pw * 4, WL_SHM_FORMAT_ARGB8888); wl_shm_pool_destroy(pool);
        shapes[shape].surface = wl_compositor_create_surface(compositor);
        if (viewporter && scale != 120) wp_viewport_set_destination(wp_viewporter_get_viewport(viewporter, shapes[shape].surface), w, h);
        wl_surface_attach(shapes[shape].surface, shapes[shape].buffer, 0, 0); wl_surface_damage_buffer(shapes[shape].surface, 0, 0, pw, ph); wl_surface_commit(shapes[shape].surface);
    }
    wl_pointer_set_cursor(pointer, enter_serial, shapes[shape].surface, shapes[shape].hot_x, shapes[shape].hot_y); shape_now = shape;
}
void app_chrome(bool visible) {
    if (visible == chrome) return;
    chrome = visible; redraw = true; if (!pointer || !mouse_inside) return;
    if (!visible && fullscreen) { wl_pointer_set_cursor(pointer, enter_serial, NULL, 0, 0); shape_now = -1; } else if (shape_now < 0) set_shape(ui_pointer_shape());
}
static void moved(wl_fixed_t fx, wl_fixed_t fy) {
    int m = margin_used > 0 ? margin_used : 0, x = wl_fixed_to_int(fx) - m, y = wl_fixed_to_int(fy) - m; bool lights = mouse_inside && lights_hover(mouse_x, mouse_y);
    mouse_x = x; mouse_y = y; mouse_inside = true; if (lights != lights_hover(x, y)) redraw = true;
    int edge = mouse_down || ui_overlay_open() ? 0 : resize_edge(x, y); if (ui_pointer(edge ? -1000 : x, edge ? -1000 : y, mouse_down)) redraw = true;
    set_shape(edge == 4 || edge == 8 ? UI_CURSOR_EW : edge == 1 || edge == 2 ? UI_CURSOR_NS : edge == 5 || edge == 10 ? UI_CURSOR_NWSE : edge ? UI_CURSOR_NESW : mouse_down ? shape_now : ui_pointer_shape());
    if (dragging && drag_hook) { drag_hook(x, y - content_y(), 1); redraw = true; }
}
static void pointer_enter(void* d, struct wl_pointer* p, uint32_t serial, struct wl_surface* s, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)s; enter_serial = serial; shape_now = UI_CURSOR_ARROW; moved(x, y); }
static void pointer_leave(void* d, struct wl_pointer* p, uint32_t serial, struct wl_surface* s) { (void)d; (void)p; (void)serial; (void)s; mouse_inside = false; mouse_x = mouse_y = -1000; mouse_down = false; ui_pointer(-1000, -1000, false); redraw = true; }
static void motion(void* d, struct wl_pointer* p, uint32_t time, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)time; moved(x, y); }
static void button(void* d, struct wl_pointer* p, uint32_t serial, uint32_t time, uint32_t code, uint32_t state) {
    (void)d; (void)p; (void)time; if (closed) return;
    if (code == 272 && !state) { mouse_down = false; if (ui_pointer(mouse_x, mouse_y, false)) redraw = true; if (dragging) { dragging = false; if (drag_hook) drag_hook(mouse_x, mouse_y - content_y(), 2); redraw = true; } set_shape(ui_pointer_shape()); return; }
    if (!state) return;
    press_serial = serial; redraw = true;
    if (code == 273) { if (ui_overlay_press(-1000, -1000)) return; if (hooks && hooks->context && mouse_y >= content_y() && !resize_edge(mouse_x, mouse_y)) hooks->context(mouse_x, mouse_y - content_y()); return; }
    if (code != 272) return;
    uint64_t now = app_ms(); click_count = now - click_time < 400 && abs(mouse_x - click_x) < 5 && abs(mouse_y - click_y) < 5 ? click_count + 1 : 1; click_time = now; click_x = mouse_x; click_y = mouse_y;
    if (!ui_overlay_open()) {
        int edge = resize_edge(mouse_x, mouse_y), light = light_at(mouse_x, mouse_y);
        if (light < 0 && edge) { xdg_toplevel_resize(top, seat, serial, (uint32_t)edge); return; }
        if (light == 0) { window_destroy(0); return; } if (light == 1) { window_minimize(0); return; } if (light == 2) { if (maximized) window_restore(0); else window_maximize(0); return; }
    }
    mouse_down = true; ui_pointer(mouse_x, mouse_y, true); if (ui_overlay_press(mouse_x, mouse_y)) return;
    if (mouse_y < (unified ? header_height : TITLE_H) && !ui_at(mouse_x, mouse_y)) {   /* the free part of the header */
        mouse_down = false; ui_pointer(mouse_x, mouse_y, false); if (click_count == 2) { click_count = 0; if (maximized) window_restore(0); else window_maximize(0); } else xdg_toplevel_move(top, seat, serial); return;
    }
    if (drag_hook) { dragging = true; if (!hooks) drag_hook(mouse_x, mouse_y - content_y(), 0); }
    window_send_click(0, mouse_x, mouse_y - content_y());
    if (drag_hook && hooks && !closed && dragging) drag_hook(mouse_x, mouse_y - content_y(), 0);
}
static void axis(void* d, struct wl_pointer* p, uint32_t time, uint32_t which, wl_fixed_t value) {
    (void)d; (void)p; (void)time; redraw = true; if (ui_overlay_open()) return;
    int amount = (int)(wl_fixed_to_double(value) * 7);   /* a wheel notch is 10 units: 70 pixels */
    if (hooks && hooks->wheel) hooks->wheel(mouse_x, mouse_y - content_y(), which ? amount : 0, which ? 0 : amount);
}
static void pointer_frame(void* d, struct wl_pointer* p) { (void)d; (void)p; }
/* A wheel event of a version 5+ seat also carries these three; libwayland aborts the client on a missing one. */
static void axis_source(void* d, struct wl_pointer* p, uint32_t source) { (void)d; (void)p; (void)source; }
static void axis_stop(void* d, struct wl_pointer* p, uint32_t time, uint32_t which) { (void)d; (void)p; (void)time; (void)which; }
static void axis_discrete(void* d, struct wl_pointer* p, uint32_t which, int32_t steps) { (void)d; (void)p; (void)which; (void)steps; }
static const struct wl_pointer_listener pointer_listener = {.enter = pointer_enter, .leave = pointer_leave, .motion = motion, .button = button, .axis = axis, .frame = pointer_frame,
    .axis_source = axis_source, .axis_stop = axis_stop, .axis_discrete = axis_discrete};
static void capabilities(void* d, struct wl_seat* s, uint32_t caps) {
    (void)d; if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) { pointer = wl_seat_get_pointer(s); wl_pointer_add_listener(pointer, &pointer_listener, NULL); }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) { keyboard = wl_seat_get_keyboard(s); wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL); }
}
static void seat_name(void* d, struct wl_seat* s, const char* name) { (void)d; (void)s; (void)name; }
static const struct wl_seat_listener seat_listener = {capabilities, seat_name};

/* ---- displays and globals ---- */
static void output_geometry(void* d, struct wl_output* o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub, const char* make, const char* model, int32_t t) { (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)make; (void)model; (void)t; }
static void output_mode(void* d, struct wl_output* o, uint32_t f, int32_t w, int32_t h, int32_t r) { (void)d; (void)o; (void)f; (void)w; (void)h; (void)r; }
static void output_done(void* d, struct wl_output* o) { (void)d; (void)o; redraw = true; }
static void output_scale(void* d, struct wl_output* o, int32_t s) { (void)d; for (int i = 0; i < output_count; i++) if (outputs[i].output == o) outputs[i].scale = s > 0 && s <= 4 ? s : 1; }
static const struct wl_output_listener output_listener = {.geometry = output_geometry, .mode = output_mode, .done = output_done, .scale = output_scale};
static void surface_enter(void* d, struct wl_surface* s, struct wl_output* o) { (void)d; (void)s; for (int i = 0; i < output_count; i++) if (outputs[i].output == o) outputs[i].entered = true; redraw = true; }
static void surface_leave(void* d, struct wl_surface* s, struct wl_output* o) { (void)d; (void)s; for (int i = 0; i < output_count; i++) if (outputs[i].output == o) outputs[i].entered = false; redraw = true; }
static const struct wl_surface_listener surface_listener = {.enter = surface_enter, .leave = surface_leave};
static void preferred(void* d, struct wp_fractional_scale_v1* f, uint32_t scale) { (void)d; (void)f; if (scale >= 120 && scale <= 480 && (int)scale != preferred_scale) { preferred_scale = (int)scale; redraw = true; } }
static const struct wp_fractional_scale_v1_listener fractional_listener = {preferred};
static void global(void* d, struct wl_registry* registry, uint32_t id, const char* name, uint32_t version) {
    (void)d;
    if (!strcmp(name, "wl_compositor")) compositor = wl_registry_bind(registry, id, &wl_compositor_interface, version < 4 ? version : 4);
    else if (!strcmp(name, "wl_shm")) shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    else if (!strcmp(name, "xdg_wm_base")) { shell = wl_registry_bind(registry, id, &xdg_wm_base_interface, version < 2 ? version : 2); xdg_wm_base_add_listener(shell, &shell_listener, NULL); }   /* 2: tiled states */
    else if (!strcmp(name, "wl_seat") && !seat) { seat = wl_registry_bind(registry, id, &wl_seat_interface, version < 5 ? version : 5); wl_seat_add_listener(seat, &seat_listener, NULL); }
    else if (!strcmp(name, "wl_data_device_manager")) data_manager = wl_registry_bind(registry, id, &wl_data_device_manager_interface, version < 3 ? version : 3);
    else if (!strcmp(name, "wp_fractional_scale_manager_v1")) fractional_manager = wl_registry_bind(registry, id, &wp_fractional_scale_manager_v1_interface, 1);
    else if (!strcmp(name, "zwp_idle_inhibit_manager_v1")) idle_manager = wl_registry_bind(registry, id, &zwp_idle_inhibit_manager_v1_interface, 1);
    else if (!strcmp(name, "wp_viewporter")) viewporter = wl_registry_bind(registry, id, &wp_viewporter_interface, 1);
    else if (!strcmp(name, "wl_output") && version >= 2 && output_count < 8) { outputs[output_count].output = wl_registry_bind(registry, id, &wl_output_interface, 2); outputs[output_count].scale = 1; wl_output_add_listener(outputs[output_count].output, &output_listener, NULL); output_count++; }
}
static void global_remove(void* d, struct wl_registry* r, uint32_t id) { (void)d; (void)r; (void)id; }
static const struct wl_registry_listener registry_listener = {global, global_remove};
#include "aurora_isolate.h"
#include "aurora_cloud.h"

static bool is(const char* name) { return !strcmp(app, name); }
static int open_application(int argc, char** argv) {
    const char* argument = argc == 3 ? argv[2] : NULL;
    if (is("calculator")) return calculator_app_open(); if (is("calendar")) return calendar_app_open(); if (is("paint")) return paint_app_open(argument); if (is("minesweeper")) return mines_app_open(); if (is("notes")) return notes_app_open(argument); if (is("monitor")) return monitor_app_open(); if (is("terminal") || is("shell") || is("runfile")) return terminal_app_open(app, argument); if (is("files")) return files_app_open(argument);
    if (is("ghost")) return ghost_app_open(argument);
    if (is("fork") && argc == 2) return fork_app_open();
    if (is("network")) return aurora_network_open();
    if (is("filechooser") || is("prompt")) { aurora_dialog_open(app); return 0; }   /* the desktop portal's dialogs (aurora_dialogs.h) */
    if (is("notifications")) { aurora_notifications_open(); return 0; }   /* the Notification Centre */
    if (is("clipboard")) { aurora_clipboard_open(); return 0; }           /* the clipboard history (Super+V) */
    if (is("authenticate")) { aurora_authdialog_main(argc, argv); return 0; }   /* the authentication agent (aurora_authdialog.h) */
    if (is("settings")) return aurora_settings_open(argument);
    if (is("screenshare")) return aurora_sharepicker_open();              /* the screen-sharing question (aurora_sharepicker.h) */
    if (is("screenshot")) return aurora_screenshot_open(argc, argv);      /* Shift+Super+5: the panel */
    if (is("player")) return player_app_open(argc - 2, argv + 2); if (is("preview")) return preview_app_open(argument); if (is("diskutil")) return diskutil_app_open();
    if (is("software")) return software_app_open(argument); if (is("package")) return package_app_open(argument);
    if (is("photos")) return photos_app_open(argument); if (is("home")) return home_app_open(); if (is("about")) return about_app_open(); if (is("help")) return help_app_open();
    return -1;
}
static bool ticks(uint64_t now, bool woken) {
    bool changed = false;
    if (hooks) { if (hooks->tick && (woken || now >= next_tick)) { changed = hooks->tick(); next_tick = now + (uint64_t)(hooks->tick_ms > 0 ? hooks->tick_ms : 50); }   /* the tick may change tick_ms */ }
    if (aurora_a11y_tick()) changed = true;
    if (ui_overlay_tick(now)) changed = true;
    return changed;
}
int main(int argc, char** argv) {
    if (argc >= 2 && !strcmp(argv[1], "cloud")) return cloud_main(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "isolate")) return isolate_run(argv + 2);
    if (argc >= 3 && !strcmp(argv[1], "ctl")) {   /* aurora-app ctl COMMAND [ARGS]: one control-socket line (aurora_control.h), e.g. lock, prepare-sleep */
        char request[512] = "", reply[8192]; for (int i = 2; i < argc; i++) { if (strlen(request) + strlen(argv[i]) + 2 >= sizeof(request)) return 2; strcat(request, argv[i]); strcat(request, i + 1 < argc ? " " : "\n"); }
        bool ok = settings_request(request, reply, sizeof(reply)); fputs(reply, ok ? stdout : stderr); if (reply[0] && reply[strlen(reply) - 1] != '\n') fputc('\n', ok ? stdout : stderr);
        printf("[64] AURORA CTL %s -> %s\n", argv[2], ok ? "OK" : "ERROR"); return ok ? 0 : 1;
    }
    if (argc >= 3 && !strcmp(argv[1], "network") && !strcmp(argv[2], "--wifi")) return aurora_wifi_cli(argc - 3, argv + 3);   /* Wi-Fi without the window */
    if (argc >= 3 && !strcmp(argv[1], "screenshot") && argv[2][0] == '-') { int status = aurora_screenshot_main(argc, argv); if (status != AURORA_SCREENSHOT_ASK) return status; }   /* taking a picture: its own connection; the user is asked in a window below */
    if (argc >= 2 && !strcmp(argv[1], "diskutil-helper")) return diskutil_helper(argc - 1, argv + 1);                   /* Disk Utility's half that changes disks */
    if (argc == 4 && !strcmp(argv[1], "player") && !strcmp(argv[2], "--probe")) return player_probe(argv[3]);
    if (argc < 2 || (argc > 3 && strcmp(argv[1], "authenticate") && strcmp(argv[1], "player") && strcmp(argv[1], "screenshot"))) { fprintf(stderr, "Usage: aurora-app calculator|calendar|paint|minesweeper|notes|files|terminal|shell|monitor|photos|home|fork|ghost|player|preview|screenshot|diskutil|help|about|settings|network|software|package|open [PATH]\n"); return 2; }
    app = argv[1]; system_ticks = (uint32_t)(app_ms() * 1193182 / 65536000);
    if (is("open") && argc == 3) return app_open_file(argv[2]);   /* no window of its own */
    if (is("network") && argc == 3 && !strcmp(argv[2], "--apply")) return aurora_network_apply();   /* boot step, no window */
    { FILE* a11y = aurora_conf_read("/home/nexus/.aurora/a11y.conf"); char line[64]; if (a11y) { while (fgets(line, sizeof(line), a11y)) if (!strcmp(line, "larger_text=1\n")) ui_set_text_scale(125); fclose(a11y); } }   /* Larger text (aurora_a11y.h) */
    ui_theme_load();
    if (open_application(argc, argv) < 0) { fprintf(stderr, "Unknown application: %s\n", app); return 2; }
    if (!min_width) { min_width = width; min_height = height; }
    display = wl_display_connect(NULL); if (!display) { perror("Connect Aurora desktop"); return 3; }
    key_context = xkb_context_new(0); if (!key_context) return 3;
    struct wl_registry* registry = wl_display_get_registry(display); wl_registry_add_listener(registry, &registry_listener, NULL);
    if (wl_display_roundtrip(display) < 0 || !compositor || !shm || !shell) { fprintf(stderr, "Desktop interfaces unavailable\n"); return 3; }
    if (data_manager && seat) { data_device = wl_data_device_manager_get_data_device(data_manager, seat); wl_data_device_add_listener(data_device, &device_listener, NULL); }
    surface = wl_compositor_create_surface(compositor); wl_surface_add_listener(surface, &surface_listener, NULL);
    if (fractional_manager && viewporter && !getenv("AURORA_APP_NO_FRACTIONAL")) { fractional = wp_fractional_scale_manager_v1_get_fractional_scale(fractional_manager, surface); wp_fractional_scale_v1_add_listener(fractional, &fractional_listener, NULL); viewport = wp_viewporter_get_viewport(viewporter, surface); }
    xdg = xdg_wm_base_get_xdg_surface(shell, surface); xdg_surface_add_listener(xdg, &xdg_listener, NULL);
    top = xdg_surface_get_toplevel(xdg); xdg_toplevel_add_listener(top, &top_listener, NULL); xdg_toplevel_set_title(top, window.title);
    char app_id[80]; snprintf(app_id, sizeof(app_id), "nexus.%s", app); xdg_toplevel_set_app_id(top, app_id); xdg_toplevel_set_min_size(top, min_width, min_height); wl_surface_commit(surface);
    printf("[64] AURORA APP OPEN app=%s pid=%ld\n", app, (long)getpid()); fflush(stdout);
    int status = 0; bool woken = true;
    while (!closed) {
        if (wl_display_dispatch_pending(display) < 0) { status = 3; break; }
        uint64_t now = app_ms(); system_ticks = (uint32_t)(now * 1193182 / 65536000);
        if (repeat_at && now >= repeat_at) { deliver_key(repeating_key); repeat_at = now + 1000 / (unsigned)repeat_rate; }
        if (ticks(now, woken)) redraw = true;
        paint(); if (closed) break;
        if (wl_display_flush(display) < 0 && errno != EAGAIN) { status = 3; break; }
        /* Input, a watched descriptor, key repeat and the toolkit's timers wake the loop; otherwise the application's tick. */
        int delay = hooks ? (hooks->tick ? (now >= next_tick ? 0 : (int)(next_tick - now)) : 500) : 50, wait = ui_overlay_wait(now); if (delay > 1000) delay = 1000;
        if (wait >= 0 && wait < delay) delay = wait;
        if (repeat_at) { uint64_t at = app_ms(); if (at >= repeat_at) delay = 0; else if (repeat_at - at < (uint64_t)delay) delay = (int)(repeat_at - at); }
        struct pollfd fds[3] = {{wl_display_get_fd(display), POLLIN, 0}, {watched, POLLIN, 0}, {paste_fd, POLLIN, 0}}; int ready = poll(fds, 3, delay);
        if (ready < 0 && errno != EINTR) { status = 3; break; }
        woken = ready > 0 && fds[1].revents; if (ready > 0 && fds[2].revents) paste_read();
        if (ready > 0 && fds[0].revents && wl_display_dispatch(display) < 0) { status = 3; break; }
    }
    if (hooks && hooks->cleanup) hooks->cleanup();
    aurora_canvas(NULL, 0, 0); if (viewport) wp_viewport_destroy(viewport); if (fractional) wp_fractional_scale_v1_destroy(fractional);
    xdg_toplevel_destroy(top); xdg_surface_destroy(xdg); wl_surface_destroy(surface); wl_display_flush(display); free_buffers(); wl_display_disconnect(display);
    if (key_state) xkb_state_unref(key_state); if (key_map) xkb_keymap_unref(key_map); xkb_context_unref(key_context);
    if (is("authenticate") && !status) { puts("[64] AURORA AUTH CANCELLED (window closed)"); status = 1; }   /* closing the dialog is no authorization */
    printf("[64] AURORA APP CLOSED app=%s status=%d\n", app, status); return status;
}
