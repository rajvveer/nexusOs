/* Touch test client (tests/test_aurora_touch.py, desk3b): a 400x300 window (app_id nexus.touchtest) that logs what the
 * seat delivers:
 *   touch-test touch SECONDS     binds wl_touch: "[64] TOUCHTEST down id=I x=X y=Y", motion, up, frame, cancel
 *   touch-test pointer SECONDS   no wl_touch (Aurora emulates a pointer): "[64] TOUCHTEST button ...", motion, axis
 * A touch in the top left 16x16 corner ends the touch client (the test moves on). Coordinates are surface-local. The seat's capabilities are logged ("[64] TOUCHTEST caps=N"). */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "[64] TOUCHTEST FAIL line=%d errno=%d\n", __LINE__, errno); exit(1); } } while (0)
static struct wl_compositor* compositor; static struct wl_shm* shm; static struct xdg_wm_base* shell; static struct wl_seat* seat;
static bool want_touch; static struct wl_touch* touch; static struct wl_pointer* pointer; static uint32_t caps;
static void say(const char* format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char* format, ...) { va_list a; va_start(a, format); printf("[64] TOUCHTEST "); vprintf(format, a); printf("\n"); fflush(stdout); va_end(a); }
static void global(void* d, struct wl_registry* r, uint32_t name, const char* iface, uint32_t version) {
    (void)d;
    if (!strcmp(iface, "wl_compositor")) compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, "wl_shm")) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, "xdg_wm_base")) shell = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
    else if (!strcmp(iface, "wl_seat")) seat = wl_registry_bind(r, name, &wl_seat_interface, version < 7 ? version : 7);
}
static void global_remove(void* d, struct wl_registry* r, uint32_t name) { (void)d; (void)r; (void)name; }
static const struct wl_registry_listener registry_listener = {global, global_remove};
static void ping(void* d, struct xdg_wm_base* s, uint32_t serial) { (void)d; xdg_wm_base_pong(s, serial); }
static const struct xdg_wm_base_listener shell_listener = {ping};
static void xdg_configure(void* d, struct xdg_surface* x, uint32_t serial) { (void)d; xdg_surface_ack_configure(x, serial); }
static const struct xdg_surface_listener xdg_listener = {xdg_configure};
static void top_configure(void* d, struct xdg_toplevel* t, int32_t w, int32_t h, struct wl_array* s) { (void)d; (void)t; (void)w; (void)h; (void)s; }
static void top_close(void* d, struct xdg_toplevel* t) { (void)d; (void)t; exit(0); }
static const struct xdg_toplevel_listener top_listener = {.configure = top_configure, .close = top_close};
/* touch */
static void t_down(void* d, struct wl_touch* t, uint32_t serial, uint32_t time, struct wl_surface* s, int32_t id, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)t; (void)serial; (void)time; (void)s; say("down id=%d x=%d y=%d", id, wl_fixed_to_int(x), wl_fixed_to_int(y));
    if (wl_fixed_to_int(x) < 16 && wl_fixed_to_int(y) < 16) { say("quit (a tap in the top left corner)"); exit(0); } }
static void t_up(void* d, struct wl_touch* t, uint32_t serial, uint32_t time, int32_t id) { (void)d; (void)t; (void)serial; (void)time; say("up id=%d", id); }
static void t_motion(void* d, struct wl_touch* t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)t; (void)time; say("motion id=%d x=%d y=%d", id, wl_fixed_to_int(x), wl_fixed_to_int(y)); }
static void t_frame(void* d, struct wl_touch* t) { (void)d; (void)t; say("frame"); }
static void t_cancel(void* d, struct wl_touch* t) { (void)d; (void)t; say("cancel"); }
static void t_shape(void* d, struct wl_touch* t, int32_t id, wl_fixed_t a, wl_fixed_t b) { (void)d; (void)t; (void)id; (void)a; (void)b; }
static void t_orientation(void* d, struct wl_touch* t, int32_t id, wl_fixed_t o) { (void)d; (void)t; (void)id; (void)o; }
static const struct wl_touch_listener touch_listener = {t_down, t_up, t_motion, t_frame, t_cancel, t_shape, t_orientation};
/* pointer */
static void p_enter(void* d, struct wl_pointer* p, uint32_t serial, struct wl_surface* s, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)serial; (void)s; say("enter x=%d y=%d", wl_fixed_to_int(x), wl_fixed_to_int(y)); }
static void p_leave(void* d, struct wl_pointer* p, uint32_t serial, struct wl_surface* s) { (void)d; (void)p; (void)serial; (void)s; say("leave"); }
static void p_motion(void* d, struct wl_pointer* p, uint32_t time, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)time; say("pmotion x=%d y=%d", wl_fixed_to_int(x), wl_fixed_to_int(y)); }
static void p_button(void* d, struct wl_pointer* p, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) { (void)d; (void)p; (void)serial; (void)time; say("button %u %s", button, state ? "pressed" : "released"); }
static void p_axis(void* d, struct wl_pointer* p, uint32_t time, uint32_t axis, wl_fixed_t value) { (void)d; (void)p; (void)time; say("axis %s %.1f", axis ? "horizontal" : "vertical", wl_fixed_to_double(value)); }
static void p_frame(void* d, struct wl_pointer* p) { (void)d; (void)p; }
static void p_source(void* d, struct wl_pointer* p, uint32_t source) { (void)d; (void)p; say("axis-source %u", source); }
static void p_stop(void* d, struct wl_pointer* p, uint32_t time, uint32_t axis) { (void)d; (void)p; (void)time; say("axis-stop %u", axis); }
static void p_discrete(void* d, struct wl_pointer* p, uint32_t axis, int32_t v) { (void)d; (void)p; (void)axis; (void)v; }
static void p_v120(void* d, struct wl_pointer* p, uint32_t axis, int32_t v) { (void)d; (void)p; (void)axis; (void)v; }
static void p_dir(void* d, struct wl_pointer* p, uint32_t axis, uint32_t dir) { (void)d; (void)p; (void)axis; (void)dir; }
static const struct wl_pointer_listener pointer_listener = {p_enter, p_leave, p_motion, p_button, p_axis, p_frame, p_source, p_stop, p_discrete, p_v120, p_dir};
static void seat_caps(void* d, struct wl_seat* s, uint32_t c) {
    (void)d; caps = c; say("caps=%u", c);
    if (want_touch && (c & WL_SEAT_CAPABILITY_TOUCH) && !touch) { touch = wl_seat_get_touch(s); wl_touch_add_listener(touch, &touch_listener, NULL); }
    if ((c & WL_SEAT_CAPABILITY_POINTER) && !pointer) { pointer = wl_seat_get_pointer(s); wl_pointer_add_listener(pointer, &pointer_listener, NULL); }
}
static void seat_name(void* d, struct wl_seat* s, const char* n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_listener = {seat_caps, seat_name};
static struct wl_buffer* buffer(int w, int h) {
    int fd = memfd_create("touch-test", MFD_CLOEXEC); CHECK(fd >= 0 && !ftruncate(fd, w * h * 4));
    uint32_t* pixels = mmap(NULL, (size_t)w * h * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); CHECK(pixels != MAP_FAILED);
    for (int i = 0; i < w * h; i++) pixels[i] = 0xFF30A050;
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, w * h * 4); struct wl_buffer* b = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool); close(fd); return b;
}
int main(int argc, char** argv) {
    want_touch = argc > 1 && !strcmp(argv[1], "touch"); int seconds = argc > 2 ? atoi(argv[2]) : 120;
    struct wl_display* display = wl_display_connect(NULL); CHECK(display);
    struct wl_registry* registry = wl_display_get_registry(display); wl_registry_add_listener(registry, &registry_listener, NULL);
    CHECK(wl_display_roundtrip(display) >= 0); CHECK(compositor && shm && shell && seat);
    xdg_wm_base_add_listener(shell, &shell_listener, NULL); wl_seat_add_listener(seat, &seat_listener, NULL);
    struct wl_surface* surface = wl_compositor_create_surface(compositor);
    struct xdg_surface* xdg = xdg_wm_base_get_xdg_surface(shell, surface); xdg_surface_add_listener(xdg, &xdg_listener, NULL);
    struct xdg_toplevel* top = xdg_surface_get_toplevel(xdg); xdg_toplevel_add_listener(top, &top_listener, NULL);
    xdg_toplevel_set_app_id(top, want_touch ? "nexus.touchtest" : "nexus.pointertest"); xdg_toplevel_set_title(top, want_touch ? "Touch Test" : "Pointer Test");
    wl_surface_commit(surface); CHECK(wl_display_roundtrip(display) >= 0);
    wl_surface_attach(surface, buffer(400, 300), 0, 0); wl_surface_damage(surface, 0, 0, 400, 300); wl_surface_commit(surface);
    CHECK(wl_display_roundtrip(display) >= 0);
    say("ready mode=%s touch=%d", want_touch ? "touch" : "pointer", touch != NULL);
    struct timespec end; clock_gettime(CLOCK_MONOTONIC, &end); end.tv_sec += seconds;
    for (;;) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now); if (now.tv_sec >= end.tv_sec) break;
        if (wl_display_dispatch(display) < 0) break;
    }
    return 0;
}
