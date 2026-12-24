/* /bin/capturetest: Aurora's screen capture protocols end to end (tests/test_aurora_capture.py).
 *   capturetest suite        window + toplevel list + output and window sessions, damage, wait-for-damage frames,
 *                            cursor painting and cursor sessions, hostile requests (each on its own connection),
 *                            stop on window close, throughput; prints "[64] CAPTEST ..." and a RESULT line.
 *   capturetest probe        prints whether the capture globals are visible to this process (exit 0 visible, 1 not).
 * Pixels are XRGB8888; the test window is COLOR_A with a COLOR_B marker block at (10,10)-(50,50). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"

#define COLOR_A 0x2080C0u
#define COLOR_B 0xF0C020u
#define COLOR_C 0x30B050u
#define WIN_W 400
#define WIN_H 300

static int failures, passes;
static void check(const char* name, bool ok, const char* detail) {
    if (ok) passes++; else failures++;
    printf("[64] CAPTEST %s %s%s%s\n", ok ? "PASS" : "FAIL", name, ok || !detail ? "" : " : ", ok || !detail ? "" : detail); fflush(stdout);
}
static uint64_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

struct conn {
    struct wl_display* d; struct wl_registry* reg; struct wl_compositor* comp; struct wl_shm* shm; struct xdg_wm_base* wm;
    struct wl_output* output; struct ext_foreign_toplevel_list_v1* list; struct ext_output_image_capture_source_manager_v1* osrc;
    struct ext_foreign_toplevel_image_capture_source_manager_v1* tsrc; struct ext_image_copy_capture_manager_v1* copy;
    struct wl_seat* seat; struct wl_pointer* pointer;
};
static void ping(void* d, struct xdg_wm_base* b, uint32_t s) { (void)d; xdg_wm_base_pong(b, s); }
static const struct xdg_wm_base_listener wm_listener = {ping};
static void global(void* data, struct wl_registry* r, uint32_t id, const char* name, uint32_t version) {
    struct conn* c = data;
    if (!strcmp(name, "wl_compositor")) c->comp = wl_registry_bind(r, id, &wl_compositor_interface, 4);
    else if (!strcmp(name, "wl_shm")) c->shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (!strcmp(name, "xdg_wm_base")) { c->wm = wl_registry_bind(r, id, &xdg_wm_base_interface, 1); xdg_wm_base_add_listener(c->wm, &wm_listener, NULL); }
    else if (!strcmp(name, "wl_output") && !c->output) c->output = wl_registry_bind(r, id, &wl_output_interface, version < 3 ? version : 3);
    else if (!strcmp(name, "wl_seat") && !c->seat) c->seat = wl_registry_bind(r, id, &wl_seat_interface, 1);
    else if (!strcmp(name, "ext_foreign_toplevel_list_v1")) c->list = wl_registry_bind(r, id, &ext_foreign_toplevel_list_v1_interface, 1);
    else if (!strcmp(name, "ext_output_image_capture_source_manager_v1")) c->osrc = wl_registry_bind(r, id, &ext_output_image_capture_source_manager_v1_interface, 1);
    else if (!strcmp(name, "ext_foreign_toplevel_image_capture_source_manager_v1")) c->tsrc = wl_registry_bind(r, id, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
    else if (!strcmp(name, "ext_image_copy_capture_manager_v1")) c->copy = wl_registry_bind(r, id, &ext_image_copy_capture_manager_v1_interface, 1);
}
static void global_remove(void* d, struct wl_registry* r, uint32_t id) { (void)d; (void)r; (void)id; }
static const struct wl_registry_listener reg_listener = {global, global_remove};
static bool connect_to(struct conn* c) {
    memset(c, 0, sizeof(*c)); c->d = wl_display_connect(NULL); if (!c->d) return false;
    c->reg = wl_display_get_registry(c->d); wl_registry_add_listener(c->reg, &reg_listener, c);
    return wl_display_roundtrip(c->d) >= 0 && c->comp && c->shm && c->wm;
}

/* ---- shm buffers ---- */
struct buf { struct wl_buffer* b; uint32_t* px; size_t size; int w, h, stride; bool busy; };
static void buf_release(void* d, struct wl_buffer* b) { (void)b; ((struct buf*)d)->busy = false; }
static const struct wl_buffer_listener buf_listener = {buf_release};
static bool buf_make(struct conn* c, struct buf* b, int w, int h, uint32_t format) {
    b->w = w; b->h = h; b->stride = w * 4; b->size = (size_t)b->stride * h;
    int fd = memfd_create("captest", MFD_CLOEXEC); if (fd < 0 || ftruncate(fd, (off_t)b->size)) return false;
    b->px = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (b->px == MAP_FAILED) { close(fd); return false; }
    struct wl_shm_pool* pool = wl_shm_create_pool(c->shm, fd, (int32_t)b->size); close(fd);
    b->b = wl_shm_pool_create_buffer(pool, 0, w, h, b->stride, format); wl_shm_pool_destroy(pool);
    wl_buffer_add_listener(b->b, &buf_listener, b); return b->b != NULL;
}
static void buf_free(struct buf* b) { if (b->b) wl_buffer_destroy(b->b); if (b->px && b->px != MAP_FAILED) munmap(b->px, b->size); memset(b, 0, sizeof(*b)); }

/* ---- the test window ---- */
struct win { struct wl_surface* s; struct xdg_surface* xs; struct xdg_toplevel* top; struct buf buf[2]; bool configured; int cur; };
static void xs_configure(void* d, struct xdg_surface* s, uint32_t serial) { ((struct win*)d)->configured = true; xdg_surface_ack_configure(s, serial); }
static const struct xdg_surface_listener xs_listener = {xs_configure};
static void top_configure(void* d, struct xdg_toplevel* t, int32_t w, int32_t h, struct wl_array* s) { (void)d; (void)t; (void)w; (void)h; (void)s; }
static void top_close(void* d, struct xdg_toplevel* t) { (void)d; (void)t; }
static const struct xdg_toplevel_listener top_listener = {.configure = top_configure, .close = top_close};
static void win_paint(struct conn* c, struct win* w, uint32_t color) {
    struct buf* b = &w->buf[w->cur]; if (b->busy) { w->cur ^= 1; b = &w->buf[w->cur]; }
    for (int y = 0; y < WIN_H; y++) for (int x = 0; x < WIN_W; x++)
        b->px[y * WIN_W + x] = (x >= 10 && x < 50 && y >= 10 && y < 50) ? COLOR_B : color;
    wl_surface_attach(w->s, b->b, 0, 0); wl_surface_damage_buffer(w->s, 0, 0, WIN_W, WIN_H); wl_surface_commit(w->s); b->busy = true;
    (void)c;
}
static bool win_open(struct conn* c, struct win* w, const char* title, uint32_t color) {
    memset(w, 0, sizeof(*w));
    if (!buf_make(c, &w->buf[0], WIN_W, WIN_H, WL_SHM_FORMAT_XRGB8888) || !buf_make(c, &w->buf[1], WIN_W, WIN_H, WL_SHM_FORMAT_XRGB8888)) return false;
    w->s = wl_compositor_create_surface(c->comp); w->xs = xdg_wm_base_get_xdg_surface(c->wm, w->s); xdg_surface_add_listener(w->xs, &xs_listener, w);
    w->top = xdg_surface_get_toplevel(w->xs); xdg_toplevel_add_listener(w->top, &top_listener, w);
    xdg_toplevel_set_title(w->top, title); xdg_toplevel_set_app_id(w->top, "captest"); wl_surface_commit(w->s);
    for (int i = 0; i < 50 && !w->configured; i++) if (wl_display_roundtrip(c->d) < 0) return false;
    if (!w->configured) return false;
    win_paint(c, w, color); return wl_display_roundtrip(c->d) >= 0;
}
static void win_close(struct win* w) { xdg_toplevel_destroy(w->top); xdg_surface_destroy(w->xs); wl_surface_destroy(w->s); buf_free(&w->buf[0]); buf_free(&w->buf[1]); }

/* ---- toplevel list ---- */
struct handle { struct ext_foreign_toplevel_handle_v1* h; char title[128], app_id[96], id[64]; bool done, closed; };
static struct handle handles[64]; static int handle_count;
static void h_closed(void* d, struct ext_foreign_toplevel_handle_v1* h) { (void)h; ((struct handle*)d)->closed = true; }
static void h_done(void* d, struct ext_foreign_toplevel_handle_v1* h) { (void)h; ((struct handle*)d)->done = true; }
static void h_title(void* d, struct ext_foreign_toplevel_handle_v1* h, const char* t) { (void)h; snprintf(((struct handle*)d)->title, 128, "%s", t); }
static void h_app(void* d, struct ext_foreign_toplevel_handle_v1* h, const char* t) { (void)h; snprintf(((struct handle*)d)->app_id, 96, "%s", t); }
static void h_id(void* d, struct ext_foreign_toplevel_handle_v1* h, const char* t) { (void)h; snprintf(((struct handle*)d)->id, 64, "%s", t); }
static const struct ext_foreign_toplevel_handle_v1_listener h_listener = {h_closed, h_done, h_title, h_app, h_id};
static void l_toplevel(void* d, struct ext_foreign_toplevel_list_v1* l, struct ext_foreign_toplevel_handle_v1* h) {
    (void)d; (void)l; if (handle_count >= 64) { ext_foreign_toplevel_handle_v1_destroy(h); return; }
    struct handle* x = &handles[handle_count++]; memset(x, 0, sizeof(*x)); x->h = h; ext_foreign_toplevel_handle_v1_add_listener(h, &h_listener, x);
}
static void l_finished(void* d, struct ext_foreign_toplevel_list_v1* l) { (void)d; (void)l; }
static const struct ext_foreign_toplevel_list_v1_listener l_listener = {l_toplevel, l_finished};
static struct handle* find_handle(const char* title) { for (int i = 0; i < handle_count; i++) if (handles[i].done && !handles[i].closed && !strcmp(handles[i].title, title)) return &handles[i]; return NULL; }

/* ---- capture sessions ---- */
struct session { struct ext_image_copy_capture_session_v1* s; int w, h; bool shm_xrgb, done, stopped; };
static void s_size(void* d, struct ext_image_copy_capture_session_v1* s, uint32_t w, uint32_t h) { (void)s; ((struct session*)d)->w = (int)w; ((struct session*)d)->h = (int)h; }
static void s_shm(void* d, struct ext_image_copy_capture_session_v1* s, uint32_t f) { (void)s; if (f == WL_SHM_FORMAT_XRGB8888) ((struct session*)d)->shm_xrgb = true; }
static void s_dev(void* d, struct ext_image_copy_capture_session_v1* s, struct wl_array* a) { (void)d; (void)s; (void)a; }
static void s_dmabuf(void* d, struct ext_image_copy_capture_session_v1* s, uint32_t f, struct wl_array* m) { (void)d; (void)s; (void)f; (void)m; }
static void s_done(void* d, struct ext_image_copy_capture_session_v1* s) { (void)s; ((struct session*)d)->done = true; }
static void s_stopped(void* d, struct ext_image_copy_capture_session_v1* s) { (void)s; ((struct session*)d)->stopped = true; }
static const struct ext_image_copy_capture_session_v1_listener s_listener = {s_size, s_shm, s_dev, s_dmabuf, s_done, s_stopped};
struct frame { struct ext_image_copy_capture_frame_v1* f; bool ready, failed; uint32_t reason; int damage_n; int32_t dmg[32][4]; uint64_t sec; };
static void f_transform(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t t) { (void)d; (void)f; (void)t; }
static void f_damage(void* d, struct ext_image_copy_capture_frame_v1* f, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)f; struct frame* fr = d; if (fr->damage_n < 32) { fr->dmg[fr->damage_n][0] = x; fr->dmg[fr->damage_n][1] = y; fr->dmg[fr->damage_n][2] = w; fr->dmg[fr->damage_n][3] = h; } fr->damage_n++;
}
static void f_time(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t hi, uint32_t lo, uint32_t ns) { (void)f; (void)ns; ((struct frame*)d)->sec = (uint64_t)hi << 32 | lo; }
static void f_ready(void* d, struct ext_image_copy_capture_frame_v1* f) { (void)f; ((struct frame*)d)->ready = true; }
static void f_failed(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t r) { (void)f; ((struct frame*)d)->failed = true; ((struct frame*)d)->reason = r; }
static const struct ext_image_copy_capture_frame_v1_listener f_listener = {f_transform, f_damage, f_time, f_ready, f_failed};

static bool dispatch_until(struct conn* c, bool* flag, bool* flag2, int timeout_ms) {
    uint64_t end = ms() + (uint64_t)timeout_ms;
    while (!*flag && !(flag2 && *flag2)) {
        if (wl_display_flush(c->d) < 0 && errno != EAGAIN) return false;
        if (wl_display_dispatch_pending(c->d) < 0) return false;
        if (*flag || (flag2 && *flag2)) break;
        int left = (int)(end - ms()); if (left <= 0) return false;
        struct pollfd p = {wl_display_get_fd(c->d), POLLIN, 0};
        if (poll(&p, 1, left < 100 ? left : 100) > 0 && wl_display_dispatch(c->d) < 0) return false;
    }
    return true;
}
static bool session_open(struct conn* c, struct session* s, struct ext_image_capture_source_v1* src, uint32_t options) {
    memset(s, 0, sizeof(*s)); s->s = ext_image_copy_capture_manager_v1_create_session(c->copy, src, options);
    ext_image_copy_capture_session_v1_add_listener(s->s, &s_listener, s);
    return dispatch_until(c, &s->done, &s->stopped, 5000) && s->done && s->w > 0 && s->h > 0 && s->shm_xrgb;
}
/* One frame into buffer b; returns true when ready (fr filled). damage: client-side damage hint (NULL: none). */
static bool capture(struct conn* c, struct session* s, struct buf* b, struct frame* fr, int timeout_ms, void (*between)(void*), void* arg) {
    memset(fr, 0, sizeof(*fr)); fr->f = ext_image_copy_capture_session_v1_create_frame(s->s);
    ext_image_copy_capture_frame_v1_add_listener(fr->f, &f_listener, fr);
    ext_image_copy_capture_frame_v1_attach_buffer(fr->f, b->b); ext_image_copy_capture_frame_v1_damage_buffer(fr->f, 0, 0, b->w, b->h);
    ext_image_copy_capture_frame_v1_capture(fr->f);
    if (between) { wl_display_roundtrip(c->d); between(arg); }
    bool ok = dispatch_until(c, &fr->ready, &fr->failed, timeout_ms) && fr->ready;
    ext_image_copy_capture_frame_v1_destroy(fr->f); fr->f = NULL; return ok;
}
static long count_color(const struct buf* b, uint32_t color) { long n = 0; for (int y = 0; y < b->h; y++) for (int x = 0; x < b->w; x++) if ((b->px[(size_t)y * (b->stride / 4) + x] & 0xFFFFFF) == color) n++; return n; }

/* ---- hostile requests: each in a child with its own connection; the expected protocol error ends it ---- */
static int hostile_child(int which) {
    struct conn c; if (!connect_to(&c) || !c.copy || !c.osrc || !c.output) return 10;
    struct ext_image_capture_source_v1* src = ext_output_image_capture_source_manager_v1_create_source(c.osrc, c.output);
    struct session s;
    if (which == 4) { ext_image_copy_capture_manager_v1_create_session(c.copy, src, 0x80); wl_display_roundtrip(c.d); }   /* invalid option */
    else {
        if (!session_open(&c, &s, src, 0)) return 11;
        struct buf b; if (!buf_make(&c, &b, s.w, s.h, WL_SHM_FORMAT_XRGB8888)) return 12;
        struct ext_image_copy_capture_frame_v1* f = ext_image_copy_capture_session_v1_create_frame(s.s);
        if (which == 1) ext_image_copy_capture_frame_v1_capture(f);                                     /* no buffer */
        else if (which == 2) ext_image_copy_capture_session_v1_create_frame(s.s);                       /* duplicate frame */
        else if (which == 3) ext_image_copy_capture_frame_v1_damage_buffer(f, -5, 0, 10, 10);          /* invalid damage */
        else if (which == 5) { ext_image_copy_capture_frame_v1_attach_buffer(f, b.b); ext_image_copy_capture_frame_v1_capture(f); ext_image_copy_capture_frame_v1_capture(f); }   /* capture twice */
        wl_display_roundtrip(c.d); wl_display_roundtrip(c.d);
    }
    int err = wl_display_get_error(c.d); uint32_t code = 0; const struct wl_interface* iface = NULL;
    if (err == EPROTO) code = wl_display_get_protocol_error(c.d, &iface, NULL);
    printf("[64] CAPTEST hostile %d: error=%d code=%u interface=%s\n", which, err, code, iface ? iface->name : "-"); fflush(stdout);
    static const uint32_t want[] = {0, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_NO_BUFFER, EXT_IMAGE_COPY_CAPTURE_SESSION_V1_ERROR_DUPLICATE_FRAME,
        EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_INVALID_BUFFER_DAMAGE, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_ERROR_INVALID_OPTION, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED};
    return err == EPROTO && code == want[which] ? 0 : 1;
}
static int run_child(int which) {
    pid_t pid = fork(); if (pid == 0) _exit(hostile_child(which));
    int status = 0; if (pid < 0 || waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 100 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}
static int run_exec(const char* path, bool preload) {   /* probe mode in another executable / with LD_PRELOAD */
    pid_t pid = fork();
    if (pid == 0) {
        if (preload) setenv("LD_PRELOAD", "/lib/x86_64-linux-gnu/libc.so.6", 1);
        execl(path, path, "probe", (char*)NULL); _exit(127);
    }
    int status = 0; if (pid < 0 || waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 100;
}

struct recolor { struct conn* c; struct win* w; uint32_t color; };
static void do_recolor(void* arg) { struct recolor* r = arg; usleep(300000); win_paint(r->c, r->w, r->color); wl_display_flush(r->c->d); }

static int suite(void) {
    struct conn c;
    if (!connect_to(&c)) { check("connect", false, "no compositor"); return 1; }
    check("capture globals visible to the trusted test program", c.list && c.osrc && c.tsrc && c.copy && c.output, NULL);
    if (!c.list || !c.osrc || !c.tsrc || !c.copy || !c.output) goto end;
    check("another executable does not see them", run_exec("/bin/capturetest-denied", false) == 1, NULL);
    check("the trusted executable with LD_PRELOAD does not see them", run_exec("/bin/capturetest", true) == 1, NULL);
    ext_foreign_toplevel_list_v1_add_listener(c.list, &l_listener, NULL);
    struct win w; if (!win_open(&c, &w, "captest-window", COLOR_A)) { check("test window", false, NULL); goto end; }
    struct handle* h = NULL; uint64_t until = ms() + 5000;
    while (!(h = find_handle("captest-window")) && ms() < until) { wl_display_roundtrip(c.d); usleep(50000); }
    check("the toplevel list announces the window with title, app id and identifier", h && !strcmp(h->app_id, "captest") && !strncmp(h->id, "aurora-window-", 14), h ? h->id : "not listed");
    if (!h) goto end;
    usleep(500000); wl_display_roundtrip(c.d);   /* let Aurora place and paint the window */

    /* output session */
    struct ext_image_capture_source_v1* osrc = ext_output_image_capture_source_manager_v1_create_source(c.osrc, c.output);
    struct session os; bool oopen = session_open(&c, &os, osrc, 0);
    char text[160]; snprintf(text, sizeof(text), "%dx%d", os.w, os.h);
    check("output session: buffer size and XRGB8888 offered", oopen, text);
    printf("[64] CAPTEST output %dx%d\n", os.w, os.h);
    struct buf ob = {0}; struct frame fr;
    if (oopen && buf_make(&c, &ob, os.w, os.h, WL_SHM_FORMAT_XRGB8888)) {
        bool got = capture(&c, &os, &ob, &fr, 5000, NULL, NULL); long n = count_color(&ob, COLOR_A);
        snprintf(text, sizeof(text), "ready=%d pixels of the window colour=%ld damage=%d", got, n, fr.damage_n);
        check("first output frame is immediate, full damage, shows the window", got && n >= WIN_W * WIN_H / 2 && fr.damage_n >= 1 && fr.sec > 0, text);
        /* the next frame waits for damage: recolour the window after the capture request */
        struct recolor rc = {&c, &w, COLOR_C};
        uint64_t t0 = ms(); got = capture(&c, &os, &ob, &fr, 5000, do_recolor, &rc); long nc = count_color(&ob, COLOR_C);
        bool hit = false; for (int i = 0; i < fr.damage_n && i < 32; i++) if (fr.dmg[i][2] > 0 && fr.dmg[i][3] > 0) hit = true;
        snprintf(text, sizeof(text), "ready=%d after %llu ms, new colour pixels=%ld, damage rects=%d", got, (unsigned long long)(ms() - t0), nc, fr.damage_n);
        check("an output frame waits for damage and shows the change with damage rects", got && nc >= WIN_W * WIN_H / 2 && hit && ms() - t0 >= 250, text);
        /* a buffer of the wrong size fails with buffer_constraints, the session goes on */
        struct buf small; buf_make(&c, &small, 64, 64, WL_SHM_FORMAT_XRGB8888);
        got = capture(&c, &os, &small, &fr, 3000, NULL, NULL);
        check("wrong buffer size: failed(buffer_constraints)", !got && fr.failed && fr.reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS, NULL);
        buf_free(&small);
        /* ARGB8888 is accepted too (alpha opaque) */
        struct buf ab; if (buf_make(&c, &ab, os.w, os.h, WL_SHM_FORMAT_ARGB8888)) {
            win_paint(&c, &w, COLOR_A); wl_display_roundtrip(c.d);
            got = capture(&c, &os, &ab, &fr, 5000, NULL, NULL);
            long opaque = 0; for (size_t i = 0; i < (size_t)ab.w * ab.h; i++) if ((ab.px[i] >> 24) == 0xFF) opaque++;
            check("ARGB8888 buffers get opaque pixels", got && opaque == (long)ab.w * ab.h, NULL); buf_free(&ab);
        }
        /* throughput: the window changes before every frame */
        int frames = 0; uint64_t start = ms();
        while (ms() - start < 2000) { win_paint(&c, &w, frames & 1 ? COLOR_A : COLOR_C); wl_display_flush(c.d); if (!capture(&c, &os, &ob, &fr, 2000, NULL, NULL)) break; frames++; }
        double fps = frames * 1000.0 / (double)(ms() - start);
        printf("[64] CAPTEST output throughput %.1f frames/s at %dx%d\n", fps, os.w, os.h);
        check("output capture keeps up (>= 10 frames/s with changes every frame)", fps >= 10.0, NULL);
        /* cursor painting: the frame with cursors differs from the one without near the pointer */
        struct ext_image_capture_source_v1* csrc = ext_output_image_capture_source_manager_v1_create_source(c.osrc, c.output);
        struct session cs; struct buf cb; struct frame cf;
        if (session_open(&c, &cs, csrc, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS) && buf_make(&c, &cb, cs.w, cs.h, WL_SHM_FORMAT_XRGB8888)) {
            bool g1 = capture(&c, &cs, &cb, &cf, 5000, NULL, NULL), g2 = capture(&c, &os, &ob, &fr, 1500, NULL, NULL);
            if (!g2) { win_paint(&c, &w, COLOR_A); wl_display_flush(c.d); g2 = capture(&c, &os, &ob, &fr, 3000, NULL, NULL); g1 = capture(&c, &cs, &cb, &cf, 3000, NULL, NULL); }
            long diff = 0; for (size_t i = 0; i < (size_t)cb.w * cb.h; i++) if ((cb.px[i] & 0xFFFFFF) != (ob.px[i] & 0xFFFFFF)) diff++;
            snprintf(text, sizeof(text), "frames %d/%d, differing pixels %ld", g1, g2, diff);
            check("paint_cursors draws the pointer into the frame (a few hundred pixels differ)", g1 && g2 && diff > 20 && diff < 20000, text);
            buf_free(&cb); ext_image_copy_capture_session_v1_destroy(cs.s);
        } else check("paint_cursors session", false, NULL);
        ext_image_capture_source_v1_destroy(csrc);
    }
    /* window session */
    struct ext_image_capture_source_v1* tsrc = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(c.tsrc, h->h);
    struct session ts; bool topen = session_open(&c, &ts, tsrc, 0);
    snprintf(text, sizeof(text), "%dx%d", ts.w, ts.h);
    check("window session: the window's size", topen && ts.w == WIN_W && ts.h == WIN_H, text);
    struct buf tb = {0};
    if (topen && buf_make(&c, &tb, ts.w, ts.h, WL_SHM_FORMAT_XRGB8888)) {
        win_paint(&c, &w, COLOR_A); wl_display_roundtrip(c.d);
        bool got = capture(&c, &ts, &tb, &fr, 5000, NULL, NULL);
        long a = count_color(&tb, COLOR_A), b = count_color(&tb, COLOR_B);
        snprintf(text, sizeof(text), "ready=%d A=%ld B=%ld marker(20,20)=%06x", got, a, b, got ? tb.px[20 * WIN_W + 20] & 0xFFFFFF : 0);
        check("window frame is the window's own pixels (marker at 10..50)", got && b == 1600 && a == WIN_W * WIN_H - 1600 && (tb.px[20 * WIN_W + 20] & 0xFFFFFF) == COLOR_B, text);
        struct recolor rc = {&c, &w, COLOR_C};
        got = capture(&c, &ts, &tb, &fr, 5000, do_recolor, &rc); long nc = count_color(&tb, COLOR_C);
        check("a window frame waits for the window's next commit", got && nc == WIN_W * WIN_H - 1600, NULL);
        /* covered or minimized: still captured */
        xdg_toplevel_set_minimized(w.top); wl_display_roundtrip(c.d); usleep(300000);
        rc.color = COLOR_A; got = capture(&c, &ts, &tb, &fr, 5000, do_recolor, &rc); long na = count_color(&tb, COLOR_A);
        check("a minimized window is still captured", got && na == WIN_W * WIN_H - 1600, NULL);
        /* pending frame + session destroyed: no crash, frame failed */
        struct frame pf; memset(&pf, 0, sizeof(pf)); pf.f = ext_image_copy_capture_session_v1_create_frame(ts.s); ext_image_copy_capture_frame_v1_add_listener(pf.f, &f_listener, &pf);
        ext_image_copy_capture_frame_v1_attach_buffer(pf.f, tb.b); ext_image_copy_capture_frame_v1_capture(pf.f);
        ext_image_copy_capture_session_v1_destroy(ts.s); dispatch_until(&c, &pf.failed, &pf.ready, 3000);
        check("destroying a session with a waiting frame fails the frame", pf.failed || pf.ready, NULL);
        ext_image_copy_capture_frame_v1_destroy(pf.f);
    }
    /* stop on window close */
    struct win w2; if (win_open(&c, &w2, "captest-second", COLOR_B)) {
        struct handle* h2 = NULL; until = ms() + 5000;
        while (!(h2 = find_handle("captest-second")) && ms() < until) { wl_display_roundtrip(c.d); usleep(50000); }
        if (h2) {
            struct ext_image_capture_source_v1* s2 = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(c.tsrc, h2->h);
            struct session ss; bool open2 = session_open(&c, &ss, s2, 0);
            win_close(&w2); wl_display_roundtrip(c.d);
            dispatch_until(&c, &ss.stopped, NULL, 5000);
            check("closing a window stops its sessions and closes its handle", open2 && ss.stopped && h2->closed, NULL);
            ext_image_copy_capture_session_v1_destroy(ss.s); ext_image_capture_source_v1_destroy(s2);
        } else check("second window listed", false, NULL);
    }
    /* hostile requests */
    static const char* names[] = {"", "capture without a buffer -> no_buffer", "two frames -> duplicate_frame", "negative damage -> invalid_buffer_damage",
                                  "unknown option -> invalid_option", "capture twice -> already_captured"};
    for (int i = 1; i <= 5; i++) check(names[i], run_child(i) == 0, NULL);
    /* the compositor is still fine: one more frame */
    { bool got = false; if (ob.b) { win_paint(&c, &w, COLOR_C); wl_display_flush(c.d); got = capture(&c, &os, &ob, &fr, 5000, NULL, NULL); }
      check("Aurora still captures after the hostile clients", got, NULL); }
    /* a long session shows the indicator (Aurora prints SCREEN SHARING on/off) */
    printf("[64] CAPTEST holding a session for the indicator\n"); fflush(stdout);
    { uint64_t t = ms(); while (ms() - t < 2500) { wl_display_roundtrip(c.d); usleep(100000); } }
    if (oopen) ext_image_copy_capture_session_v1_destroy(os.s);
    wl_display_roundtrip(c.d);
    printf("[64] CAPTEST session released\n"); fflush(stdout);
    { uint64_t t = ms(); while (ms() - t < 1000) { wl_display_roundtrip(c.d); usleep(100000); } }
    win_close(&w);
end:
    printf("[64] CAPTEST RESULT %s passed=%d failed=%d\n", failures ? "FAIL" : "PASS", passes, failures); fflush(stdout);
    wl_display_disconnect(c.d);
    return failures ? 1 : 0;
}
int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc >= 2 && !strcmp(argv[1], "probe")) {
        struct conn c; if (!connect_to(&c)) return 2;
        bool visible = c.copy || c.list || c.osrc || c.tsrc;
        printf("[64] CAPTEST probe %s visible=%d\n", argv[0], visible); fflush(stdout);
        wl_display_disconnect(c.d); return visible ? 0 : 1;
    }
    int status = suite();
    if (argc >= 3 && !strcmp(argv[2], "--stay")) for (;;) pause();
    return status;
}
