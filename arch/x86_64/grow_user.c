/* growtest: a toplevel that grows after its first map (tests/test_aurora_window_refit.py, desk3b; app3b's firefox-esr case:
 * a CSD buffer wider than the work area committed after the first configure). Maps 480x320, then after 1.5 s commits
 * W x H (argv: W H, default 2100x700) and, if Aurora configures a smaller size, follows it. Runs for 8 s.
 * Prints "GROWTEST mapped", "GROWTEST grown WxH", "GROWTEST configure WxH". */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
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

static struct wl_compositor* comp; static struct wl_shm* shm; static struct xdg_wm_base* wm;
static int conf_w, conf_h; static bool configured; static uint32_t serial_pending; static bool ack_pending;
static uint64_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static void ping(void* d, struct xdg_wm_base* b, uint32_t s) { (void)d; xdg_wm_base_pong(b, s); }
static const struct xdg_wm_base_listener wm_l = {ping};
static void global(void* d, struct wl_registry* r, uint32_t id, const char* name, uint32_t v) {
    (void)d; (void)v;
    if (!strcmp(name, "wl_compositor")) comp = wl_registry_bind(r, id, &wl_compositor_interface, 4);
    else if (!strcmp(name, "wl_shm")) shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (!strcmp(name, "xdg_wm_base")) { wm = wl_registry_bind(r, id, &xdg_wm_base_interface, 1); xdg_wm_base_add_listener(wm, &wm_l, NULL); }
}
static void global_remove(void* d, struct wl_registry* r, uint32_t id) { (void)d; (void)r; (void)id; }
static const struct wl_registry_listener reg_l = {global, global_remove};
static void xs_configure(void* d, struct xdg_surface* s, uint32_t serial) { (void)d; (void)s; serial_pending = serial; ack_pending = true; configured = true; }
static const struct xdg_surface_listener xs_l = {xs_configure};
static void top_configure(void* d, struct xdg_toplevel* t, int32_t w, int32_t h, struct wl_array* states) { (void)d; (void)t; (void)states; conf_w = w; conf_h = h; }
static void top_close(void* d, struct xdg_toplevel* t) { (void)d; (void)t; exit(0); }
static const struct xdg_toplevel_listener top_l = {.configure = top_configure, .close = top_close};
static struct wl_buffer* buffer(int w, int h) {
    size_t size = (size_t)w * h * 4; int fd = memfd_create("growtest", MFD_CLOEXEC); if (fd < 0 || ftruncate(fd, (off_t)size)) return NULL;
    uint32_t* px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (px == MAP_FAILED) { close(fd); return NULL; }
    for (size_t i = 0; i < (size_t)w * h; i++) px[i] = 0xFF3366CC;
    munmap(px, size);
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, (int32_t)size); close(fd);
    struct wl_buffer* b = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888); wl_shm_pool_destroy(pool); return b;
}
int main(int argc, char** argv) {
    int grow_w = argc > 2 ? atoi(argv[1]) : 2100, grow_h = argc > 2 ? atoi(argv[2]) : 700;
    struct wl_display* wd = wl_display_connect(NULL); if (!wd) return 1;
    struct wl_registry* r = wl_display_get_registry(wd); wl_registry_add_listener(r, &reg_l, NULL); wl_display_roundtrip(wd);
    if (!comp || !shm || !wm) return 1;
    struct wl_surface* s = wl_compositor_create_surface(comp); struct xdg_surface* xs = xdg_wm_base_get_xdg_surface(wm, s); xdg_surface_add_listener(xs, &xs_l, NULL);
    struct xdg_toplevel* top = xdg_surface_get_toplevel(xs); xdg_toplevel_add_listener(top, &top_l, NULL);
    xdg_toplevel_set_title(top, "Grow Test"); xdg_toplevel_set_app_id(top, "nexus.growtest"); wl_surface_commit(s);
    int w = 480, h = 320; bool mapped = false, grown = false; uint64_t start = ms(), map_time = 0;
    while (ms() - start < 8000) {
        wl_display_flush(wd); struct pollfd p = {wl_display_get_fd(wd), POLLIN, 0};
        if (poll(&p, 1, 50) > 0 && wl_display_dispatch(wd) < 0) return 1;
        wl_display_dispatch_pending(wd);
        if (!ack_pending) { if (mapped && !grown && ms() - map_time >= 1500) { grown = true; w = grow_w; h = grow_h;
                struct wl_buffer* b = buffer(w, h); wl_surface_attach(s, b, 0, 0); wl_surface_damage_buffer(s, 0, 0, w, h); wl_surface_commit(s);
                printf("GROWTEST grown %dx%d\n", w, h); fflush(stdout); }
            continue; }
        ack_pending = false; xdg_surface_ack_configure(xs, serial_pending);
        if (mapped && conf_w > 0 && conf_h > 0 && (conf_w != w || conf_h != h)) { w = conf_w; h = conf_h; printf("GROWTEST configure %dx%d\n", w, h); fflush(stdout); }
        struct wl_buffer* b = buffer(w, h); wl_surface_attach(s, b, 0, 0); wl_surface_damage_buffer(s, 0, 0, w, h); wl_surface_commit(s);
        if (!mapped) { mapped = true; map_time = ms(); printf("GROWTEST mapped\n"); fflush(stdout); }
    }
    return 0;
}
