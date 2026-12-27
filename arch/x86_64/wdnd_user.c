/* wdndtest: a Wayland clipboard and drag-and-drop test client (tests/test_aurora_wine_clipboard.py, desk3).
 *   wdndtest drag URI     a window; a button press in it starts a drag offering text/uri-list (URI) and text/plain
 *   wdndtest copy TEXT    a window; when it gets the keyboard it copies TEXT (wl_data_device.set_selection)
 *   wdndtest paste        a window; every clipboard it is offered while it has the keyboard is printed
 * Lines "[64] WDNDTEST ..." report each step; the window is a plain colour (drag: blue, copy: green, paste: orange). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

#define SAY(...) do { printf("[64] WDNDTEST " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static struct wl_display* display; static struct wl_compositor* compositor; static struct wl_shm* shm; static struct xdg_wm_base* shell;
static struct wl_seat* seat; static struct wl_data_device_manager* manager; static struct wl_data_device* device;
static struct wl_surface* surface; static struct xdg_surface* xdg; static struct xdg_toplevel* top; static struct wl_pointer* pointer; static struct wl_keyboard* keyboard;
static const char* mode; static const char* payload; static bool configured, running = true; static uint32_t color;
static struct wl_data_offer* offer; static char offer_types[16][80]; static int offer_count; static uint32_t key_serial;

static void ping(void* d, struct xdg_wm_base* b, uint32_t s) { (void)d; xdg_wm_base_pong(b, s); }
static const struct xdg_wm_base_listener shell_listener = {ping};
static void draw(void) {
    int w = 320, h = 200, stride = w * 4, size = stride * h; int fd = memfd_create("wdnd", MFD_CLOEXEC); if (fd < 0 || ftruncate(fd, size)) return;
    uint32_t* px = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (px == MAP_FAILED) { close(fd); return; }
    for (int i = 0; i < w * h; i++) px[i] = color;
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, size); struct wl_buffer* b = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool); close(fd); munmap(px, (size_t)size);
    wl_surface_attach(surface, b, 0, 0); wl_surface_damage_buffer(surface, 0, 0, w, h); wl_surface_commit(surface);
}
static void configure(void* d, struct xdg_surface* s, uint32_t serial) { (void)d; xdg_surface_ack_configure(s, serial); if (!configured) { configured = true; draw(); } }
static const struct xdg_surface_listener xdg_listener = {configure};
static void top_configure(void* d, struct xdg_toplevel* t, int32_t w, int32_t h, struct wl_array* s) { (void)d; (void)t; (void)w; (void)h; (void)s; }
static void top_close(void* d, struct xdg_toplevel* t) { (void)d; (void)t; running = false; }
static const struct xdg_toplevel_listener top_listener = {.configure = top_configure, .close = top_close};

/* ---------------------------------------------------------------- sources */
static void src_target(void* d, struct wl_data_source* s, const char* t) { (void)d; (void)s; SAY("TARGET %s", t ? t : "(none)"); }
static void src_send(void* d, struct wl_data_source* s, const char* type, int fd) {
    (void)d; (void)s; size_t n = strlen(payload); ssize_t w = write(fd, payload, n); close(fd); SAY("SEND type=%s bytes=%zd", type, w);
}
static void src_cancelled(void* d, struct wl_data_source* s) { (void)d; SAY("CANCELLED"); wl_data_source_destroy(s); }
static void src_dropped(void* d, struct wl_data_source* s) { (void)d; (void)s; SAY("DROP PERFORMED"); }
static void src_finished(void* d, struct wl_data_source* s) { (void)d; SAY("FINISHED"); wl_data_source_destroy(s); }
static void src_action(void* d, struct wl_data_source* s, uint32_t a) { (void)d; (void)s; SAY("ACTION %u", a); }
static const struct wl_data_source_listener source_listener = {src_target, src_send, src_cancelled, src_dropped, src_finished, src_action};
static struct wl_data_source* make_source(bool uri) {
    struct wl_data_source* s = wl_data_device_manager_create_data_source(manager); wl_data_source_add_listener(s, &source_listener, NULL);
    if (uri) wl_data_source_offer(s, "text/uri-list");
    wl_data_source_offer(s, "text/plain;charset=utf-8"); wl_data_source_offer(s, "text/plain");
    return s;
}

/* ---------------------------------------------------------------- offers (paste) */
static void off_offer(void* d, struct wl_data_offer* o, const char* t) { (void)d; if (o == offer && offer_count < 16 && strlen(t) < 80) strcpy(offer_types[offer_count++], t); }
static void off_actions(void* d, struct wl_data_offer* o, uint32_t a) { (void)d; (void)o; (void)a; }
static void off_action(void* d, struct wl_data_offer* o, uint32_t a) { (void)d; (void)o; (void)a; }
static const struct wl_data_offer_listener offer_listener = {off_offer, off_actions, off_action};
static void dev_data_offer(void* d, struct wl_data_device* dev, struct wl_data_offer* o) { (void)d; (void)dev; offer = o; offer_count = 0; wl_data_offer_add_listener(o, &offer_listener, NULL); }
static void dev_enter(void* d, struct wl_data_device* dev, uint32_t s, struct wl_surface* sf, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer* o) { (void)d; (void)dev; (void)s; (void)sf; (void)x; (void)y; (void)o; }
static void dev_leave(void* d, struct wl_data_device* dev) { (void)d; (void)dev; }
static void dev_motion(void* d, struct wl_data_device* dev, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)dev; (void)t; (void)x; (void)y; }
static void dev_drop(void* d, struct wl_data_device* dev) { (void)d; (void)dev; }
static void dev_selection(void* d, struct wl_data_device* dev, struct wl_data_offer* o) {
    (void)d; (void)dev; if (!o || strcmp(mode, "paste")) return;
    const char* type = NULL; for (int i = 0; i < offer_count && !type; i++) if (!strcmp(offer_types[i], "text/plain;charset=utf-8") || !strcmp(offer_types[i], "UTF8_STRING") || !strcmp(offer_types[i], "text/plain")) type = offer_types[i];
    if (!type) { SAY("PASTE no text (%d types)", offer_count); return; }
    int p[2]; if (pipe2(p, O_CLOEXEC)) return;
    wl_data_offer_receive(o, type, p[1]); close(p[1]); wl_display_flush(display);
    char text[4096]; size_t used = 0; struct pollfd f = {p[0], POLLIN, 0};
    while (used + 1 < sizeof(text) && poll(&f, 1, 3000) > 0) { ssize_t n = read(p[0], text + used, sizeof(text) - 1 - used); if (n <= 0) break; used += (size_t)n; }
    close(p[0]); text[used] = 0; for (size_t i = 0; i < used; i++) if (text[i] == '\n' || text[i] == '\r') text[i] = ' ';
    SAY("PASTE type=%s text=%s", type, text);
}
static const struct wl_data_device_listener device_listener = {dev_data_offer, dev_enter, dev_leave, dev_motion, dev_drop, dev_selection};

/* ---------------------------------------------------------------- input */
static void p_enter(void* d, struct wl_pointer* p, uint32_t s, struct wl_surface* sf, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)s; (void)sf; (void)x; (void)y; }
static void p_leave(void* d, struct wl_pointer* p, uint32_t s, struct wl_surface* sf) { (void)d; (void)p; (void)s; (void)sf; }
static void p_motion(void* d, struct wl_pointer* p, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)t; (void)x; (void)y; }
static void p_button(void* d, struct wl_pointer* p, uint32_t serial, uint32_t t, uint32_t b, uint32_t state) {
    (void)d; (void)p; (void)t; if (strcmp(mode, "drag") || b != 272 || !state) return;
    struct wl_data_source* s = make_source(true);
    if (wl_data_device_manager_get_version(manager) >= 3) wl_data_source_set_actions(s, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    wl_data_device_start_drag(device, s, surface, NULL, serial); SAY("DRAG START serial=%u", serial);
}
static void p_axis(void* d, struct wl_pointer* p, uint32_t t, uint32_t a, wl_fixed_t v) { (void)d; (void)p; (void)t; (void)a; (void)v; }
static void p_frame(void* d, struct wl_pointer* p) { (void)d; (void)p; }
static void p_axis_source(void* d, struct wl_pointer* p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_axis_stop(void* d, struct wl_pointer* p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_axis_discrete(void* d, struct wl_pointer* p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static const struct wl_pointer_listener pointer_listener = {.enter = p_enter, .leave = p_leave, .motion = p_motion, .button = p_button, .axis = p_axis,
    .frame = p_frame, .axis_source = p_axis_source, .axis_stop = p_axis_stop, .axis_discrete = p_axis_discrete};   /* (seat v5: every event needs a handler) */
static void k_keymap(void* d, struct wl_keyboard* k, uint32_t f, int fd, uint32_t s) { (void)d; (void)k; (void)f; (void)s; close(fd); }
static void k_enter(void* d, struct wl_keyboard* k, uint32_t serial, struct wl_surface* s, struct wl_array* keys) {
    (void)d; (void)k; (void)s; (void)keys; key_serial = serial; SAY("FOCUS");
    if (!strcmp(mode, "copy")) { wl_data_device_set_selection(device, make_source(false), serial); SAY("COPIED %s", payload); }
}
static void k_leave(void* d, struct wl_keyboard* k, uint32_t serial, struct wl_surface* s) { (void)d; (void)k; (void)serial; (void)s; }
static void k_key(void* d, struct wl_keyboard* k, uint32_t serial, uint32_t t, uint32_t key, uint32_t state) { (void)d; (void)k; (void)t; (void)key; (void)state; key_serial = serial; }
static void k_mods(void* d, struct wl_keyboard* k, uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t g) { (void)d; (void)k; (void)s; (void)a; (void)b; (void)c; (void)g; }
static void k_repeat(void* d, struct wl_keyboard* k, int32_t r, int32_t de) { (void)d; (void)k; (void)r; (void)de; }
static const struct wl_keyboard_listener keyboard_listener = {k_keymap, k_enter, k_leave, k_key, k_mods, k_repeat};
static void caps(void* d, struct wl_seat* s, uint32_t c) {
    (void)d;
    if ((c & WL_SEAT_CAPABILITY_POINTER) && !pointer) { pointer = wl_seat_get_pointer(s); wl_pointer_add_listener(pointer, &pointer_listener, NULL); }
    if ((c & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) { keyboard = wl_seat_get_keyboard(s); wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL); }
}
static void seat_name(void* d, struct wl_seat* s, const char* n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_listener = {caps, seat_name};
static void global(void* d, struct wl_registry* r, uint32_t id, const char* name, uint32_t v) {
    (void)d;
    if (!strcmp(name, "wl_compositor")) compositor = wl_registry_bind(r, id, &wl_compositor_interface, 4);
    else if (!strcmp(name, "wl_shm")) shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (!strcmp(name, "xdg_wm_base")) { shell = wl_registry_bind(r, id, &xdg_wm_base_interface, 1); xdg_wm_base_add_listener(shell, &shell_listener, NULL); }
    else if (!strcmp(name, "wl_seat") && !seat) { seat = wl_registry_bind(r, id, &wl_seat_interface, v < 5 ? v : 5); wl_seat_add_listener(seat, &seat_listener, NULL); }
    else if (!strcmp(name, "wl_data_device_manager")) manager = wl_registry_bind(r, id, &wl_data_device_manager_interface, v < 3 ? v : 3);
}
static void global_remove(void* d, struct wl_registry* r, uint32_t id) { (void)d; (void)r; (void)id; }
static const struct wl_registry_listener registry_listener = {global, global_remove};
int main(int argc, char** argv) {
    if (argc < 2 || (strcmp(argv[1], "drag") && strcmp(argv[1], "copy") && strcmp(argv[1], "paste")) || (strcmp(argv[1], "paste") && argc < 3)) { fprintf(stderr, "usage: wdndtest drag URI | copy TEXT | paste\n"); return 2; }
    mode = argv[1]; payload = argc > 2 ? argv[2] : ""; color = !strcmp(mode, "drag") ? 0x1E5AE6 : !strcmp(mode, "copy") ? 0x23B14D : 0xF08A24;
    display = wl_display_connect(NULL); if (!display) { perror("wayland"); return 1; }
    struct wl_registry* r = wl_display_get_registry(display); wl_registry_add_listener(r, &registry_listener, NULL); wl_display_roundtrip(display);
    if (!compositor || !shm || !shell || !seat || !manager) { SAY("FAIL globals"); return 1; }
    device = wl_data_device_manager_get_data_device(manager, seat); wl_data_device_add_listener(device, &device_listener, NULL);
    surface = wl_compositor_create_surface(compositor); xdg = xdg_wm_base_get_xdg_surface(shell, surface); xdg_surface_add_listener(xdg, &xdg_listener, NULL);
    top = xdg_surface_get_toplevel(xdg); xdg_toplevel_add_listener(top, &top_listener, NULL);
    char title[64]; snprintf(title, sizeof(title), "wdndtest %s", mode); xdg_toplevel_set_title(top, title); xdg_toplevel_set_app_id(top, "nexus.wdndtest"); wl_surface_commit(surface);
    SAY("READY mode=%s", mode);
    while (running && wl_display_dispatch(display) != -1) {}
    return 0;
}
