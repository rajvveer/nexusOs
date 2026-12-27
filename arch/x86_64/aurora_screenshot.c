/* Screenshot: see aurora_screenshot.h. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "aurora_screenshot.h"
#include <xkbcommon/xkbcommon.h>
#include "aurora_host.h"
#include "aurora_ui.h"
#include "../../kernel/window.h"

/* zlib (libz.so.1 is on every NexusOS disk; no development headers in the SDK) */
int compress2(unsigned char* dest, unsigned long* dest_len, const unsigned char* source, unsigned long source_len, int level);
unsigned long compressBound(unsigned long source_len);
unsigned long crc32(unsigned long crc, const unsigned char* buf, unsigned len);

void aurora_child_disconnect(void);   /* aurora_app.c: in a forked child, drop the window's connection */

static void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char* fmt, ...) { va_list a; va_start(a, fmt); printf("[64] AURORA SCREENSHOT "); vprintf(fmt, a); printf("\n"); va_end(a); fflush(stdout); }
#define FROM "AURORA_SCREENSHOT_FROM"   /* the window whose button started this tool: "panel" or "question" */
static uint64_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

struct image { int w, h; uint32_t* px; };   /* 0x00RRGGBB */

/* ---------------------------------------------------------------- PNG / APNG */
static bool put_chunk(FILE* f, const char* type, const uint8_t* data, uint32_t n) {
    uint8_t head[8] = {n >> 24, n >> 16, n >> 8, n, (uint8_t)type[0], (uint8_t)type[1], (uint8_t)type[2], (uint8_t)type[3]};
    unsigned long c = crc32(0, head + 4, 4); if (n) c = crc32(c, data, n);
    uint8_t tail[4] = {c >> 24, c >> 16, c >> 8, c};
    return fwrite(head, 1, 8, f) == 8 && (!n || fwrite(data, 1, n, f) == n) && fwrite(tail, 1, 4, f) == 4;
}
static void be32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
/* zlib stream of the image's filtered rows (filter 0, RGB); *size bytes, malloc'd */
static uint8_t* deflate_image(const struct image* im, unsigned long* size) {
    size_t raw_size = (size_t)im->h * ((size_t)im->w * 3 + 1); uint8_t* raw = malloc(raw_size); if (!raw) return NULL;
    for (int y = 0; y < im->h; y++) { uint8_t* r = raw + (size_t)y * ((size_t)im->w * 3 + 1); *r++ = 0;
        for (int x = 0; x < im->w; x++) { uint32_t p = im->px[(size_t)y * im->w + x]; *r++ = p >> 16; *r++ = p >> 8; *r++ = p; } }
    unsigned long bound = compressBound(raw_size); uint8_t* z = malloc(bound);
    if (!z || compress2(z, &bound, raw, raw_size, 6) != 0) { free(raw); free(z); return NULL; }
    free(raw); *size = bound; return z;
}
static bool write_ihdr(FILE* f, const struct image* im) {
    uint8_t ihdr[13]; be32(ihdr, (uint32_t)im->w); be32(ihdr + 4, (uint32_t)im->h); ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    return fwrite("\x89PNG\r\n\x1a\n", 1, 8, f) == 8 && put_chunk(f, "IHDR", ihdr, 13);
}
static bool png_file(const char* path, const struct image* im) {
    unsigned long n; uint8_t* z = deflate_image(im, &n); if (!z) return false;
    char tmp[PATH_MAX + 8]; snprintf(tmp, sizeof(tmp), "%s.part", path);
    FILE* f = fopen(tmp, "we"); bool ok = f && write_ihdr(f, im) && put_chunk(f, "IDAT", z, (uint32_t)n) && put_chunk(f, "IEND", NULL, 0);
    if (f && fclose(f)) ok = false;
    free(z); if (ok && rename(tmp, path)) ok = false; if (!ok) unlink(tmp); return ok;
}
static uint8_t* png_memory(const struct image* im, size_t* size) {
    char* buf = NULL; size_t len = 0; FILE* f = open_memstream(&buf, &len); if (!f) return NULL;
    unsigned long n; uint8_t* z = deflate_image(im, &n);
    bool ok = z && write_ihdr(f, im) && put_chunk(f, "IDAT", z, (uint32_t)n) && put_chunk(f, "IEND", NULL, 0);
    free(z); if (fclose(f) || !ok) { free(buf); return NULL; }
    *size = len; return (uint8_t*)buf;
}

/* ---------------------------------------------------------------- Wayland */
static struct wl_display* wd; static struct wl_compositor* comp; static struct wl_shm* shm; static struct xdg_wm_base* wm;
static struct wl_seat* seat; static struct wl_pointer* pointer; static struct wl_keyboard* keyboard; static struct wp_viewporter* viewporter;
static struct wl_output* output; static struct ext_output_image_capture_source_manager_v1* osrc;   /* output: the primary display */
static struct ext_foreign_toplevel_image_capture_source_manager_v1* tsrc; static struct ext_image_copy_capture_manager_v1* copier;
static struct ext_foreign_toplevel_list_v1* tl; static struct wl_data_device_manager* ddm; static struct wl_data_device* ddev;
struct handle { struct ext_foreign_toplevel_handle_v1* h; char id[64]; bool closed; };
static struct handle handles[128]; static int handle_count;
static void ping(void* d, struct xdg_wm_base* b, uint32_t s) { (void)d; xdg_wm_base_pong(b, s); }
static const struct xdg_wm_base_listener wm_l = {ping};
static void h_closed(void* d, struct ext_foreign_toplevel_handle_v1* h) { (void)h; ((struct handle*)d)->closed = true; }
static void h_done(void* d, struct ext_foreign_toplevel_handle_v1* h) { (void)d; (void)h; }
static void h_str(void* d, struct ext_foreign_toplevel_handle_v1* h, const char* s) { (void)d; (void)h; (void)s; }
static void h_id(void* d, struct ext_foreign_toplevel_handle_v1* h, const char* s) { (void)h; snprintf(((struct handle*)d)->id, 64, "%s", s); }
static const struct ext_foreign_toplevel_handle_v1_listener h_l = {h_closed, h_done, h_str, h_str, h_id};
static void l_toplevel(void* d, struct ext_foreign_toplevel_list_v1* l, struct ext_foreign_toplevel_handle_v1* h) {
    (void)d; (void)l; if (handle_count >= 128) { ext_foreign_toplevel_handle_v1_destroy(h); return; }
    handles[handle_count].h = h; ext_foreign_toplevel_handle_v1_add_listener(h, &h_l, &handles[handle_count]); handle_count++;
}
static void l_finished(void* d, struct ext_foreign_toplevel_list_v1* l) { (void)d; (void)l; }
static const struct ext_foreign_toplevel_list_v1_listener l_l = {l_toplevel, l_finished};
/* Every display (desk3b): its wl_output with the desktop position (geometry) and pixel size (current mode); Aurora's
 * "displays" control command adds the primary flag and mirrors. The panel's screen shot covers each display, the
 * selection overlay is shown on all of them, window rectangles are desktop coordinates (any display, any offset). */
#define OUTPUTS 8
struct out { struct wl_output* o; char name[32]; int x, y, mode_w, mode_h; bool primary, mirror; };
static struct out outs[OUTPUTS]; static int out_count, primary_out;
static void o_geometry(void* d, struct wl_output* o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp, const char* make, const char* model, int32_t t) {
    (void)o; (void)pw; (void)ph; (void)sp; (void)make; (void)model; (void)t; ((struct out*)d)->x = x; ((struct out*)d)->y = y;
}
static void o_mode(void* d, struct wl_output* o, uint32_t flags, int32_t w, int32_t h, int32_t r) { (void)o; (void)r; if (flags & WL_OUTPUT_MODE_CURRENT) { ((struct out*)d)->mode_w = w; ((struct out*)d)->mode_h = h; } }
static void o_done(void* d, struct wl_output* o) { (void)d; (void)o; }
static void o_scale(void* d, struct wl_output* o, int32_t f) { (void)d; (void)o; (void)f; }
static void o_name(void* d, struct wl_output* o, const char* name) { (void)o; snprintf(((struct out*)d)->name, sizeof(((struct out*)d)->name), "%s", name); }
static void o_description(void* d, struct wl_output* o, const char* text) { (void)d; (void)o; (void)text; }
static const struct wl_output_listener o_l = {o_geometry, o_mode, o_done, o_scale, o_name, o_description};
static void global(void* d, struct wl_registry* r, uint32_t id, const char* name, uint32_t version) {
    (void)d;
    if (!strcmp(name, "wl_compositor")) comp = wl_registry_bind(r, id, &wl_compositor_interface, 4);
    else if (!strcmp(name, "wl_shm")) shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (!strcmp(name, "xdg_wm_base")) { wm = wl_registry_bind(r, id, &xdg_wm_base_interface, 1); xdg_wm_base_add_listener(wm, &wm_l, NULL); }
    else if (!strcmp(name, "wl_seat") && !seat)   /* 4: later versions send wheel events p_l has no handler for (libwayland aborts) */
        seat = wl_registry_bind(r, id, &wl_seat_interface, version < 4 ? version : 4);
    else if (!strcmp(name, "wl_output") && out_count < OUTPUTS) {
        struct out* o = &outs[out_count++]; o->o = wl_registry_bind(r, id, &wl_output_interface, version < 4 ? version : 4);
        wl_output_add_listener(o->o, &o_l, o); snprintf(o->name, sizeof(o->name), "output-%d", out_count);
    }
    else if (!strcmp(name, "wp_viewporter")) viewporter = wl_registry_bind(r, id, &wp_viewporter_interface, 1);
    else if (!strcmp(name, "wl_data_device_manager")) ddm = wl_registry_bind(r, id, &wl_data_device_manager_interface, version < 3 ? version : 3);
    else if (!strcmp(name, "ext_output_image_capture_source_manager_v1")) osrc = wl_registry_bind(r, id, &ext_output_image_capture_source_manager_v1_interface, 1);
    else if (!strcmp(name, "ext_foreign_toplevel_image_capture_source_manager_v1")) tsrc = wl_registry_bind(r, id, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
    else if (!strcmp(name, "ext_image_copy_capture_manager_v1")) copier = wl_registry_bind(r, id, &ext_image_copy_capture_manager_v1_interface, 1);
    else if (!strcmp(name, "ext_foreign_toplevel_list_v1")) { tl = wl_registry_bind(r, id, &ext_foreign_toplevel_list_v1_interface, 1); ext_foreign_toplevel_list_v1_add_listener(tl, &l_l, NULL); }
}
static void global_remove(void* d, struct wl_registry* r, uint32_t id) { (void)d; (void)r; (void)id; }
static const struct wl_registry_listener reg_l = {global, global_remove};

/* ---- one frame of a capture source ---- */
struct shot { int w, h; bool done, stopped, ready, failed; struct ext_image_copy_capture_session_v1* s; };
static void s_size(void* d, struct ext_image_copy_capture_session_v1* s, uint32_t w, uint32_t h) { (void)s; ((struct shot*)d)->w = (int)w; ((struct shot*)d)->h = (int)h; }
static void s_shm(void* d, struct ext_image_copy_capture_session_v1* s, uint32_t f) { (void)d; (void)s; (void)f; }
static void s_dev(void* d, struct ext_image_copy_capture_session_v1* s, struct wl_array* a) { (void)d; (void)s; (void)a; }
static void s_dma(void* d, struct ext_image_copy_capture_session_v1* s, uint32_t f, struct wl_array* m) { (void)d; (void)s; (void)f; (void)m; }
static void s_done(void* d, struct ext_image_copy_capture_session_v1* s) { (void)s; ((struct shot*)d)->done = true; }
static void s_stopped(void* d, struct ext_image_copy_capture_session_v1* s) { (void)s; ((struct shot*)d)->stopped = true; }
static const struct ext_image_copy_capture_session_v1_listener s_l = {s_size, s_shm, s_dev, s_dma, s_done, s_stopped};
static void f_transform(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t t) { (void)d; (void)f; (void)t; }
static void f_damage(void* d, struct ext_image_copy_capture_frame_v1* f, int32_t x, int32_t y, int32_t w, int32_t h) { (void)d; (void)f; (void)x; (void)y; (void)w; (void)h; }
static void f_time(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t a, uint32_t b, uint32_t c) { (void)d; (void)f; (void)a; (void)b; (void)c; }
static void f_ready(void* d, struct ext_image_copy_capture_frame_v1* f) { (void)f; ((struct shot*)d)->ready = true; }
static void f_failed(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t r) { (void)f; (void)r; ((struct shot*)d)->failed = true; }
static const struct ext_image_copy_capture_frame_v1_listener f_l = {f_transform, f_damage, f_time, f_ready, f_failed};
static bool pump_until(bool* a, bool* b, int timeout) {
    uint64_t end = ms() + (uint64_t)timeout;
    while (!*a && !(b && *b)) {
        if (wl_display_flush(wd) < 0 && errno != EAGAIN) return false;
        if (wl_display_dispatch_pending(wd) < 0) return false;
        if (*a || (b && *b)) break;
        int left = (int)(end - ms()); if (left <= 0) return false;
        struct pollfd p = {wl_display_get_fd(wd), POLLIN, 0};
        if (poll(&p, 1, left < 100 ? left : 100) > 0 && wl_display_dispatch(wd) < 0) return false;
    }
    return true;
}
struct shm_buffer { struct wl_buffer* b; uint32_t* px; size_t size; };
static bool shm_make(struct shm_buffer* sb, int w, int h) {
    sb->size = (size_t)w * h * 4; int fd = memfd_create("aurora-screenshot", MFD_CLOEXEC); if (fd < 0) return false;
    if (ftruncate(fd, (off_t)sb->size)) { close(fd); return false; }
    sb->px = mmap(NULL, sb->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (sb->px == MAP_FAILED) { close(fd); return false; }
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, (int32_t)sb->size); close(fd);
    sb->b = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888); wl_shm_pool_destroy(pool); return sb->b != NULL;
}
static void shm_free(struct shm_buffer* sb) { if (sb->b) wl_buffer_destroy(sb->b); if (sb->px && sb->px != MAP_FAILED) munmap(sb->px, sb->size); memset(sb, 0, sizeof(*sb)); }
/* Capture a source once into im (malloc'd pixels); the session is destroyed. */
static bool grab(struct ext_image_capture_source_v1* src, bool cursors, struct image* im) {
    struct shot st = {0}; st.s = ext_image_copy_capture_manager_v1_create_session(copier, src, cursors ? EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS : 0);
    ext_image_copy_capture_session_v1_add_listener(st.s, &s_l, &st);
    bool ok = pump_until(&st.done, &st.stopped, 5000) && st.done && st.w > 0 && st.h > 0;
    struct shm_buffer sb = {0};
    if (ok && (ok = shm_make(&sb, st.w, st.h))) {
        struct ext_image_copy_capture_frame_v1* f = ext_image_copy_capture_session_v1_create_frame(st.s); ext_image_copy_capture_frame_v1_add_listener(f, &f_l, &st);
        ext_image_copy_capture_frame_v1_attach_buffer(f, sb.b); ext_image_copy_capture_frame_v1_damage_buffer(f, 0, 0, st.w, st.h); ext_image_copy_capture_frame_v1_capture(f);
        ok = pump_until(&st.ready, &st.failed, 5000) && st.ready; ext_image_copy_capture_frame_v1_destroy(f);
        if (ok) { im->w = st.w; im->h = st.h; im->px = malloc(sb.size); if (!im->px) ok = false; else memcpy(im->px, sb.px, sb.size); }
    }
    shm_free(&sb); ext_image_copy_capture_session_v1_destroy(st.s); wl_display_flush(wd); return ok;
}
static bool grab_output(struct wl_output* which, struct image* im) {
    struct ext_image_capture_source_v1* src = ext_output_image_capture_source_manager_v1_create_source(osrc, which);
    bool ok = grab(src, false, im); ext_image_capture_source_v1_destroy(src); return ok;
}
static bool grab_window(const char* id, struct image* im) {
    wl_display_roundtrip(wd);
    for (int i = 0; i < handle_count; i++) if (!handles[i].closed && !strcmp(handles[i].id, id)) {
        struct ext_image_capture_source_v1* src = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(tsrc, handles[i].h);
        bool ok = grab(src, false, im); ext_image_capture_source_v1_destroy(src); return ok;
    }
    return false;
}

/* Aurora stops the capture of a tool that the user did not ask for a picture (aurora_screencopy.h) */
static bool permitted(void) {
    struct ext_image_capture_source_v1* src = ext_output_image_capture_source_manager_v1_create_source(osrc, output);
    struct shot st = {0}; st.s = ext_image_copy_capture_manager_v1_create_session(copier, src, 0); ext_image_copy_capture_session_v1_add_listener(st.s, &s_l, &st);
    pump_until(&st.done, &st.stopped, 5000); ext_image_copy_capture_session_v1_destroy(st.s); ext_image_capture_source_v1_destroy(src); wl_display_flush(wd);
    return !st.stopped;
}

/* ---- Aurora's control socket: the windows and their rectangles (capture-windows) ---- */
struct win { char id[64]; int x, y, w, h; };
static char control_buf[32768];
static char* control_request(const char* request) {   /* the reply in control_buf ("" when Aurora cannot be asked) */
    const char* run = getenv("XDG_RUNTIME_DIR"); control_buf[0] = 0; if (!run) return control_buf;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return control_buf;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s/aurora-control", run);
    size_t used = 0, length = strlen(request);
    if (!connect(s, (struct sockaddr*)&a, sizeof(a)) && write(s, request, length) == (ssize_t)length) {
        ssize_t r; while (used < sizeof(control_buf) - 1 && (r = read(s, control_buf + used, sizeof(control_buf) - 1 - used)) > 0) {
            used += (size_t)r; control_buf[used] = 0; if (strstr(control_buf, "\nOK") || !strncmp(control_buf, "OK", 2) || strstr(control_buf, "ERROR")) break; }
    }
    close(s); control_buf[used] = 0; return control_buf;
}
/* Aurora's "displays": the primary flag and mirrors by name (positions and sizes come with the wl_outputs). Without it the
 * display at 0,0 (else the first) is taken as the primary one. */
static void displays_load(void) {
    char* buf = control_request("displays\n");
    for (char* save = NULL, *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char name[32]; int enabled, primary, x, y;
        if (sscanf(line, "output %31s enabled=%d primary=%d x=%d y=%d", name, &enabled, &primary, &x, &y) != 5) continue;
        const char* mirror = strstr(line, " mirror=");
        for (int i = 0; i < out_count; i++) if (!strcmp(outs[i].name, name)) { outs[i].primary = primary != 0; outs[i].mirror = mirror && mirror[8] != '-'; }
    }
    primary_out = -1;
    for (int i = 0; i < out_count && primary_out < 0; i++) if (outs[i].primary && !outs[i].mirror) primary_out = i;
    for (int i = 0; i < out_count && primary_out < 0; i++) if (!outs[i].mirror && !outs[i].x && !outs[i].y) primary_out = i;
    if (primary_out < 0) primary_out = 0;
    if (out_count) output = outs[primary_out].o;
}
static int list_windows(struct win* out, int capacity) {
    int n = 0; char* buf = control_request("capture-windows\n");
    for (char* save = NULL, *line = strtok_r(buf, "\n", &save); line && n < capacity; line = strtok_r(NULL, "\n", &save)) {
        int minimized = 1, ws = 0; struct win w;
        if (sscanf(line, "window id=%63s x=%d y=%d w=%d h=%d minimized=%d workspace=%d", w.id, &w.x, &w.y, &w.w, &w.h, &minimized, &ws) == 7 && !minimized && w.w > 0 && w.h > 0) out[n++] = w;
    }
    return n;
}

/* ---------------------------------------------------------------- the selection overlay (frozen screens) */
/* One fullscreen overlay per display (mirrors excepted), each showing that display's frozen picture; a region is dragged
 * on one of them (in its pixels), window mode hit-tests Aurora's window rectangles in desktop coordinates (the pointer's
 * overlay-local position + its display's desktop position), so displays left of / above the primary one work. */
struct ov { struct out* out; struct image im; struct wl_surface* surface; struct xdg_surface* xdg; struct xdg_toplevel* top; struct wp_viewport* view;
            struct shm_buffer buf; bool configured; int lw, lh; };
static struct ov ovs[OUTPUTS]; static int ov_count, ov_cur = -1, ov_drag = -1;
static bool ov_done, ov_cancel, ov_window_mode, ov_dragging;
static int px_, py_, sx_, sy_; static uint32_t last_serial; static struct win ov_wins[64]; static int ov_win_count, ov_hover = -1;
static void ov_xdg_configure(void* d, struct xdg_surface* s, uint32_t serial) { xdg_surface_ack_configure(s, serial); ((struct ov*)d)->configured = true; }
static const struct xdg_surface_listener ov_xdg_l = {ov_xdg_configure};
static void ov_top_configure(void* d, struct xdg_toplevel* t, int32_t w, int32_t h, struct wl_array* s) { (void)t; (void)s; struct ov* v = d; if (w > 0) v->lw = w; if (h > 0) v->lh = h; }
static void ov_top_close(void* d, struct xdg_toplevel* t) { (void)d; (void)t; ov_cancel = ov_done = true; }
static const struct xdg_toplevel_listener ov_top_l = {.configure = ov_top_configure, .close = ov_top_close};
static int to_px(int v, int logical, int physical) { return logical > 0 ? (int)((int64_t)v * physical / logical) : v; }
static void ov_paint(int i) {
    struct ov* v = &ovs[i]; const struct image* im = &v->im; int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (!v->configured) return;
    if (ov_window_mode && ov_hover >= 0) {   /* the window's desktop rectangle, in this display's pixels (maybe partly or not at all) */
        struct win* w = &ov_wins[ov_hover]; int lx = w->x - v->out->x, ly = w->y - v->out->y;
        x0 = to_px(lx, v->lw, im->w); y0 = to_px(ly, v->lh, im->h); x1 = to_px(lx + w->w, v->lw, im->w); y1 = to_px(ly + w->h, v->lh, im->h);
    } else if (ov_dragging && i == ov_drag) {
        x0 = to_px(px_ < sx_ ? px_ : sx_, v->lw, im->w); y0 = to_px(py_ < sy_ ? py_ : sy_, v->lh, im->h);
        x1 = to_px(px_ > sx_ ? px_ : sx_, v->lw, im->w); y1 = to_px(py_ > sy_ ? py_ : sy_, v->lh, im->h);
    }
    for (int y = 0; y < im->h; y++) for (int x = 0; x < im->w; x++) {
        uint32_t p = im->px[(size_t)y * im->w + x]; bool inside = x >= x0 && x < x1 && y >= y0 && y < y1;
        bool edge = inside && (x < x0 + 2 || x >= x1 - 2 || y < y0 + 2 || y >= y1 - 2);
        if (edge) p = ov_window_mode ? 0x0A84FF : 0xFFFFFF;
        else if (!inside) p = ((p >> 16 & 255) * 5 / 8) << 16 | ((p >> 8 & 255) * 5 / 8) << 8 | ((p & 255) * 5 / 8);
        v->buf.px[(size_t)y * im->w + x] = p;
    }
    wl_surface_attach(v->surface, v->buf.b, 0, 0); wl_surface_damage_buffer(v->surface, 0, 0, im->w, im->h); wl_surface_commit(v->surface);
}
static void ov_paint_all(void) { for (int i = 0; i < ov_count; i++) ov_paint(i); }
static int window_at(int x, int y) { for (int i = 0; i < ov_win_count; i++) if (x >= ov_wins[i].x && y >= ov_wins[i].y && x < ov_wins[i].x + ov_wins[i].w && y < ov_wins[i].y + ov_wins[i].h) return i; return -1; }
static void hover_update(void) {   /* window mode: the window under the pointer, in desktop coordinates */
    if (ov_cur < 0) return;
    int h = window_at(ovs[ov_cur].out->x + px_, ovs[ov_cur].out->y + py_); if (h != ov_hover) { ov_hover = h; ov_paint_all(); }
}
static void p_enter(void* d, struct wl_pointer* p, uint32_t serial, struct wl_surface* s, wl_fixed_t x, wl_fixed_t y) {
    (void)d; last_serial = serial; wl_pointer_set_cursor(p, serial, NULL, 0, 0);
    int at = -1; for (int i = 0; i < ov_count; i++) if (ovs[i].surface == s) at = i;
    if (at < 0 || (ov_dragging && at != ov_drag)) return;   /* a drag stays on the display where it began */
    ov_cur = at; px_ = wl_fixed_to_int(x); py_ = wl_fixed_to_int(y);
    if (ov_window_mode) hover_update();
}
static void p_leave(void* d, struct wl_pointer* p, uint32_t serial, struct wl_surface* s) { (void)d; (void)p; (void)serial; (void)s; }
static void p_motion(void* d, struct wl_pointer* p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)t; if (ov_cur < 0 || (ov_dragging && ov_cur != ov_drag)) return;
    px_ = wl_fixed_to_int(x); py_ = wl_fixed_to_int(y);
    if (ov_window_mode) hover_update();
    else if (ov_dragging) ov_paint(ov_drag);
}
static void p_button(void* d, struct wl_pointer* p, uint32_t serial, uint32_t t, uint32_t button, uint32_t state) {
    (void)d; (void)p; (void)t; last_serial = serial; if (button != 0x110 || ov_cur < 0) return;
    if (ov_window_mode) { if (!state && ov_hover >= 0) ov_done = true; return; }
    if (state) { ov_dragging = true; ov_drag = ov_cur; sx_ = px_; sy_ = py_; }
    else if (ov_dragging) { ov_done = abs(px_ - sx_) >= 4 && abs(py_ - sy_) >= 4; if (!ov_done) ov_dragging = false; ov_paint(ov_drag); }
}
static void p_axis(void* d, struct wl_pointer* p, uint32_t t, uint32_t a, wl_fixed_t v) { (void)d; (void)p; (void)t; (void)a; (void)v; }
static void p_frame(void* d, struct wl_pointer* p) { (void)d; (void)p; }
static const struct wl_pointer_listener p_l = {.enter = p_enter, .leave = p_leave, .motion = p_motion, .button = p_button, .axis = p_axis, .frame = p_frame};
static void k_map(void* d, struct wl_keyboard* k, uint32_t f, int32_t fd, uint32_t s) { (void)d; (void)k; (void)f; (void)s; close(fd); }
static bool key_focus;
static void k_enter(void* d, struct wl_keyboard* k, uint32_t serial, struct wl_surface* s, struct wl_array* keys) { (void)d; (void)k; (void)s; (void)keys; last_serial = serial; key_focus = true; }
static void k_leave(void* d, struct wl_keyboard* k, uint32_t serial, struct wl_surface* s) { (void)d; (void)k; (void)serial; (void)s; key_focus = false; }
static void k_key(void* d, struct wl_keyboard* k, uint32_t serial, uint32_t t, uint32_t key, uint32_t state) {
    (void)d; (void)k; (void)t; last_serial = serial; if (!state) return;
    if (key == 1) { ov_cancel = ov_done = true; }                                       /* Esc */
    else if (key == 57) { ov_window_mode = !ov_window_mode; ov_dragging = false; ov_hover = -1; if (ov_window_mode) hover_update(); ov_paint_all(); }   /* Space */
    else if (key == 28 && ov_window_mode && ov_hover >= 0) ov_done = true;               /* Enter */
}
static void k_mods(void* d, struct wl_keyboard* k, uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t g) { (void)d; (void)k; (void)s; (void)a; (void)b; (void)c; (void)g; }
static void k_repeat(void* d, struct wl_keyboard* k, int32_t r, int32_t dl) { (void)d; (void)k; (void)r; (void)dl; }
static const struct wl_keyboard_listener k_l = {k_map, k_enter, k_leave, k_key, k_mods, k_repeat};
static void input_setup(void) {
    if (!seat) return;
    if (!pointer) { pointer = wl_seat_get_pointer(seat); wl_pointer_add_listener(pointer, &p_l, NULL); }
    if (!keyboard) { keyboard = wl_seat_get_keyboard(seat); wl_keyboard_add_listener(keyboard, &k_l, NULL); }
}
/* The frozen displays fullscreen: a region (*which = the overlay, pixels of ovs[*which].im) or a window id; false: cancelled. */
static bool overlay(bool window_mode, int* which, int* rx, int* ry, int* rw, int* rh, char* window, size_t wsize) {
    ov_window_mode = window_mode; ov_win_count = list_windows(ov_wins, 64); ov_count = 0;
    for (int i = 0; i < out_count; i++) {   /* every picture first: no overlay may show up in another display's shot */
        if (outs[i].mirror) continue;
        struct ov* v = &ovs[ov_count]; memset(v, 0, sizeof(*v)); v->out = &outs[i];
        if (!grab_output(outs[i].o, &v->im)) { say("FAILED capture display=%s", outs[i].name); continue; }
        ov_count++;
    }
    if (!ov_count) return false;
    input_setup();
    for (int i = 0; i < ov_count; i++) {
        struct ov* v = &ovs[i];
        if (!shm_make(&v->buf, v->im.w, v->im.h)) return false;
        v->surface = wl_compositor_create_surface(comp); v->xdg = xdg_wm_base_get_xdg_surface(wm, v->surface); xdg_surface_add_listener(v->xdg, &ov_xdg_l, v);
        v->top = xdg_surface_get_toplevel(v->xdg); xdg_toplevel_add_listener(v->top, &ov_top_l, v);
        xdg_toplevel_set_title(v->top, "Screenshot"); xdg_toplevel_set_app_id(v->top, "nexus.screenshot.overlay"); xdg_toplevel_set_fullscreen(v->top, v->out->o);
        if (viewporter) v->view = wp_viewporter_get_viewport(viewporter, v->surface);
        wl_surface_commit(v->surface);
    }
    for (int i = 0; i < ov_count; i++) if (!pump_until(&ovs[i].configured, &ov_cancel, 5000)) return false;
    for (int i = 0; i < ov_count; i++) {
        struct ov* v = &ovs[i]; if (v->lw <= 0) v->lw = v->im.w; if (v->lh <= 0) v->lh = v->im.h;
        if (v->view) wp_viewport_set_destination(v->view, v->lw, v->lh);
        ov_paint(i);
        if (ov_count > 1 || v->out->x || v->out->y) say("OVERLAY DISPLAY %s x=%d y=%d %dx%d", v->out->name, v->out->x, v->out->y, v->im.w, v->im.h);
    }
    say("OVERLAY mode=%s windows=%d displays=%d", window_mode ? "window" : "region", ov_win_count, ov_count);
    pump_until(&ov_done, NULL, 300000);
    bool ok = ov_done && !ov_cancel; *which = -1;
    if (ok && ov_window_mode && ov_hover >= 0) { snprintf(window, wsize, "%s", ov_wins[ov_hover].id); *rw = 0; }
    else if (ok && ov_drag >= 0) {
        struct ov* v = &ovs[ov_drag]; const struct image* im = &v->im; *which = ov_drag;
        int x0 = px_ < sx_ ? px_ : sx_, y0 = py_ < sy_ ? py_ : sy_, x1 = px_ > sx_ ? px_ : sx_, y1 = py_ > sy_ ? py_ : sy_;
        *rx = to_px(x0, v->lw, im->w); *ry = to_px(y0, v->lh, im->h); *rw = to_px(x1, v->lw, im->w) - *rx; *rh = to_px(y1, v->lh, im->h) - *ry;
        if (*rx < 0) { *rw += *rx; *rx = 0; } if (*ry < 0) { *rh += *ry; *ry = 0; }
        if (*rx + *rw > im->w) *rw = im->w - *rx; if (*ry + *rh > im->h) *rh = im->h - *ry;
        window[0] = 0; ok = *rw > 0 && *rh > 0;
    } else ok = false;
    for (int i = 0; i < ov_count; i++) {
        struct ov* v = &ovs[i];
        if (v->view) wp_viewport_destroy(v->view);
        if (v->top) xdg_toplevel_destroy(v->top);
        if (v->xdg) xdg_surface_destroy(v->xdg);
        if (v->surface) wl_surface_destroy(v->surface);
        shm_free(&v->buf); v->view = NULL; v->top = NULL; v->xdg = NULL; v->surface = NULL;
    }
    wl_display_roundtrip(wd); return ok;
}

/* ---------------------------------------------------------------- saving and the clipboard */
static bool default_path(char* out, size_t size, const char* kind, const char* extension) {
    const char* home = getenv("HOME"); if (!home || home[0] != '/') return false;
    char dir[PATH_MAX]; snprintf(dir, sizeof(dir), "%s/Pictures", home); mkdir(dir, 0755);
    time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm); char stamp[64]; strftime(stamp, sizeof(stamp), "%Y-%m-%d at %H.%M.%S", &tm);
    return (size_t)snprintf(out, size, "%s/%s %s.%s", dir, kind, stamp, extension) < size;
}
static uint8_t* clip_data; static size_t clip_size; static bool clip_cancelled, clip_configured;
static void clip_xdg_configure(void* d, struct xdg_surface* s, uint32_t serial) { (void)d; xdg_surface_ack_configure(s, serial); clip_configured = true; }
static const struct xdg_surface_listener clip_xdg_l = {clip_xdg_configure};
static void clip_top_configure(void* d, struct xdg_toplevel* t, int32_t w, int32_t h, struct wl_array* s) { (void)d; (void)t; (void)w; (void)h; (void)s; }
static void clip_top_close(void* d, struct xdg_toplevel* t) { (void)d; (void)t; }
static const struct xdg_toplevel_listener clip_top_l = {.configure = clip_top_configure, .close = clip_top_close};
static void src_target(void* d, struct wl_data_source* s, const char* m) { (void)d; (void)s; (void)m; }
static void src_send(void* d, struct wl_data_source* s, const char* mime, int32_t fd) {
    (void)d; (void)s; (void)mime; size_t done = 0; signal(SIGPIPE, SIG_IGN);
    while (done < clip_size) { ssize_t n = write(fd, clip_data + done, clip_size - done); if (n < 0 && errno == EINTR) continue; if (n <= 0) break; done += (size_t)n; }
    close(fd); say("CLIPBOARD served bytes=%zu", done);
}
static void src_cancelled(void* d, struct wl_data_source* s) { (void)d; wl_data_source_destroy(s); clip_cancelled = true; }
static const struct wl_data_source_listener src_l = {.target = src_target, .send = src_send, .cancelled = src_cancelled};
/* A small "Copied" window gives the keyboard focus a copy needs; then the picture is served until something else is copied. */
static bool to_clipboard(const struct image* im) {
    clip_data = png_memory(im, &clip_size); if (!clip_data || !ddm || !seat) return false;
    input_setup(); ddev = wl_data_device_manager_get_data_device(ddm, seat);
    struct shm_buffer sb = {0}; if (!shm_make(&sb, 260, 44)) return false;
    for (int i = 0; i < 260 * 44; i++) sb.px[i] = 0x2C2C30;
    struct wl_surface* s = wl_compositor_create_surface(comp); struct xdg_surface* x = xdg_wm_base_get_xdg_surface(wm, s); xdg_surface_add_listener(x, &clip_xdg_l, NULL);
    struct xdg_toplevel* t = xdg_surface_get_toplevel(x); xdg_toplevel_add_listener(t, &clip_top_l, NULL); xdg_toplevel_set_title(t, "Screenshot copied"); xdg_toplevel_set_app_id(t, "nexus.screenshot");
    clip_configured = false; wl_surface_commit(s); pump_until(&clip_configured, NULL, 5000);
    wl_surface_attach(s, sb.b, 0, 0); wl_surface_damage_buffer(s, 0, 0, 260, 44); wl_surface_commit(s);
    pump_until(&key_focus, NULL, 5000);
    struct wl_data_source* src = wl_data_device_manager_create_data_source(ddm); wl_data_source_add_listener(src, &src_l, NULL);
    wl_data_source_offer(src, "image/png"); wl_data_device_set_selection(ddev, src, last_serial); wl_display_roundtrip(wd);
    say("CLIPBOARD image/png %dx%d bytes=%zu", im->w, im->h, clip_size);
    uint64_t until = ms() + 1500; bool never = false; while (ms() < until) pump_until(&never, NULL, 100);
    xdg_toplevel_destroy(t); xdg_surface_destroy(x); wl_surface_destroy(s); shm_free(&sb); wl_display_flush(wd);
    while (!clip_cancelled && wl_display_dispatch(wd) >= 0) {}   /* serve paste requests until replaced */
    return true;
}
static int deliver(const struct image* im, bool clipboard, const char* path_arg, const char* what) {
    if (clipboard) return to_clipboard(im) ? 0 : 2;
    char path[PATH_MAX]; if (path_arg) snprintf(path, sizeof(path), "%s", path_arg); else if (!default_path(path, sizeof(path), "Screenshot", "png")) return 2;
    if (!png_file(path, im)) { say("FAILED to save %s: %s", path, strerror(errno)); return 2; }
    say("SAVED %s %dx%d path=%s", what, im->w, im->h, path); return 0;
}

/* ---------------------------------------------------------------- recording (APNG, 10 frames/s) */
static volatile sig_atomic_t record_stop;
static void stop_signal(int s) { (void)s; record_stop = 1; }
static int record(double seconds, const char* path_arg) {
    char path[PATH_MAX]; if (path_arg) snprintf(path, sizeof(path), "%s", path_arg); else if (!default_path(path, sizeof(path), "Screen Recording", "apng")) return 2;
    struct ext_image_capture_source_v1* src = ext_output_image_capture_source_manager_v1_create_source(osrc, output);
    struct shot st = {0}; st.s = ext_image_copy_capture_manager_v1_create_session(copier, src, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS);
    ext_image_copy_capture_session_v1_add_listener(st.s, &s_l, &st); ext_image_capture_source_v1_destroy(src);
    if (!pump_until(&st.done, &st.stopped, 5000) || !st.done) return 2;
    struct shm_buffer sb = {0}; if (!shm_make(&sb, st.w, st.h)) return 2;
    FILE* f = fopen(path, "w+e"); if (!f) return 2;
    struct image im = {st.w, st.h, sb.px}; uint8_t actl[8] = {0}; uint32_t frames = 0, seq = 0; long actl_at;
    if (!write_ihdr(f, &im)) { fclose(f); return 2; }
    actl_at = ftell(f); put_chunk(f, "acTL", actl, 8);
    signal(SIGTERM, stop_signal); signal(SIGINT, stop_signal);
    say("RECORDING %dx%d path=%s", st.w, st.h, path);
    uint64_t start = ms(), last = 0;
    while (!record_stop && !st.stopped && (double)(ms() - start) < seconds * 1000) {
        uint64_t wait = last ? last + 100 : 0; while (ms() < wait && !record_stop) { bool never = false; pump_until(&never, NULL, (int)(wait - ms())); }
        st.ready = st.failed = false;
        struct ext_image_copy_capture_frame_v1* fr = ext_image_copy_capture_session_v1_create_frame(st.s); ext_image_copy_capture_frame_v1_add_listener(fr, &f_l, &st);
        ext_image_copy_capture_frame_v1_attach_buffer(fr, sb.b); ext_image_copy_capture_frame_v1_damage_buffer(fr, 0, 0, st.w, st.h); ext_image_copy_capture_frame_v1_capture(fr);
        bool got = pump_until(&st.ready, &st.failed, 1000) && st.ready; ext_image_copy_capture_frame_v1_destroy(fr);
        uint64_t now = ms(); if (!got) { if (st.stopped) break; continue; }   /* nothing changed in 1 s: the previous frame lasts longer */
        unsigned long n; uint8_t* z = deflate_image(&im, &n); if (!z) break;
        uint8_t fctl[26]; be32(fctl, seq++); be32(fctl + 4, (uint32_t)st.w); be32(fctl + 8, (uint32_t)st.h); be32(fctl + 12, 0); be32(fctl + 16, 0);
        uint32_t delay = last ? (uint32_t)(now - last) : 100; fctl[20] = delay >> 8; fctl[21] = delay; fctl[22] = 1000 >> 8; fctl[23] = 1000 & 255; fctl[24] = 0; fctl[25] = 0;
        put_chunk(f, "fcTL", fctl, 26);
        if (!frames) put_chunk(f, "IDAT", z, (uint32_t)n);
        else { uint8_t* fd = malloc(n + 4); if (!fd) { free(z); break; } be32(fd, seq++); memcpy(fd + 4, z, n); put_chunk(f, "fdAT", fd, (uint32_t)(n + 4)); free(fd); }
        free(z); frames++; last = now;
    }
    put_chunk(f, "IEND", NULL, 0);
    be32(actl, frames); be32(actl + 4, 0); fseek(f, actl_at, SEEK_SET); put_chunk(f, "acTL", actl, 8);   /* the frame count, now known */
    bool ok = fclose(f) == 0 && frames > 0;
    shm_free(&sb); ext_image_copy_capture_session_v1_destroy(st.s); wl_display_flush(wd);
    say("RECORDED frames=%u seconds=%.1f stopped=%s path=%s", frames, (double)(ms() - start) / 1000, st.stopped ? "indicator" : record_stop ? "signal" : "time", path);
    return ok ? 0 : 2;
}

/* Each display (mirrors excepted), the primary one first under the usual name, the others with " (2)", " (3)" ... before
 * the extension (macOS-style); the clipboard gets the primary display. */
static int screens(bool clipboard, const char* path_arg) {
    int order[OUTPUTS], n = 0; order[n++] = primary_out;
    for (int i = 0; i < out_count; i++) if (i != primary_out && !outs[i].mirror) order[n++] = i;
    if (clipboard) { struct image im = {0}; if (!grab_output(outs[primary_out].o, &im)) { say("FAILED capture"); return 2; } return deliver(&im, true, NULL, "screen"); }
    char base[PATH_MAX]; if (path_arg) snprintf(base, sizeof(base), "%s", path_arg); else if (!default_path(base, sizeof(base), "Screenshot", "png")) return 2;
    int status = 0;
    for (int k = 0; k < n; k++) {
        struct out* o = &outs[order[k]]; struct image im = {0};
        if (!grab_output(o->o, &im)) { say("FAILED capture display=%s", o->name); status = 2; continue; }
        char path[PATH_MAX + 16]; snprintf(path, sizeof(path), "%s", base);
        if (k) {   /* "NAME (k+1).ext" */
            char* slash = strrchr(path, '/'); char* dot = strrchr(path, '.'); char ext[32] = "";
            if (dot && (!slash || dot > slash) && strlen(dot) < sizeof(ext)) { snprintf(ext, sizeof(ext), "%s", dot); *dot = 0; }
            size_t used = strlen(path); snprintf(path + used, sizeof(path) - used, " (%d)%s", k + 1, ext);
        }
        if (n > 1 || o->x || o->y) say("DISPLAY %s x=%d y=%d %dx%d primary=%d", o->name, o->x, o->y, im.w, im.h, k == 0);
        int r = deliver(&im, false, path, "screen"); if (r) status = r;
        free(im.px);
    }
    return status;
}
int aurora_screenshot_main(int argc, char** argv) {
    const char* mode = "screen"; const char* out = NULL; bool clipboard = false; double seconds = 300;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--screen")) mode = "screen"; else if (!strcmp(argv[i], "--region")) mode = "region";
        else if (!strcmp(argv[i], "--window")) mode = "window"; else if (!strcmp(argv[i], "--record")) { mode = "record"; if (i + 1 < argc && argv[i + 1][0] != '-') seconds = atof(argv[++i]); }
        else if (!strcmp(argv[i], "--clipboard")) clipboard = true; else if (!strcmp(argv[i], "--output") && i + 1 < argc) out = argv[++i];
        else { fprintf(stderr, "usage: aurora-app screenshot [--screen|--region|--window|--record [SECONDS]] [--clipboard] [--output PATH]\n"); return 2; }
    }
    if (seconds <= 0 || seconds > 3600) seconds = 300;
    wd = wl_display_connect(NULL); if (!wd) { perror("aurora-app screenshot: Aurora"); return 2; }
    struct wl_registry* r = wl_display_get_registry(wd); wl_registry_add_listener(r, &reg_l, NULL);
    if (wl_display_roundtrip(wd) < 0 || wl_display_roundtrip(wd) < 0 || !comp || !shm || !wm || !out_count || !osrc || !copier) { say("FAILED no screen capture (Aurora refused this program?)"); return 2; }
    displays_load();   /* the primary display; mirrors */
    const char* from = getenv(FROM);
    if (!permitted()) { if (from) { say("FAILED no permission to see the screen"); return 2; } wl_display_disconnect(wd); return AURORA_SCREENSHOT_ASK; }
    if (!strcmp(mode, "record")) return record(seconds, out);
    if (!strcmp(mode, "screen")) return screens(clipboard, out);
    int x = 0, y = 0, w = 0, h = 0, which = -1; char window[64] = "";
    if (!overlay(!strcmp(mode, "window"), &which, &x, &y, &w, &h, window, sizeof(window))) { say("CANCELLED"); return from ? 0 : 1; }   /* (from the panel nobody waits for an answer) */
    if (window[0]) { struct image win = {0}; if (!grab_window(window, &win)) { say("FAILED window %s", window); return 2; } return deliver(&win, clipboard, out, "window"); }
    const struct image* full = &ovs[which].im;
    if (ov_count > 1 || ovs[which].out->x || ovs[which].out->y) say("REGION display=%s x=%d y=%d w=%d h=%d", ovs[which].out->name, x, y, w, h);
    struct image part = {w, h, malloc((size_t)w * h * 4)}; if (!part.px) return 2;
    for (int row = 0; row < h; row++) memcpy(part.px + (size_t)row * w, full->px + (size_t)(y + row) * full->w + x, (size_t)w * 4);
    return deliver(&part, clipboard, out, "region");
}

/* ---------------------------------------------------------------- the panel (aurora-app screenshot) */
enum { MODE = 1, TARGET, GO, DENY, ALLOW };
/* The user pressed a button in a window of this process, so this process may see the screen: it becomes the tool. */
static void take(char** args, const char* from) {
    setenv(FROM, from, 1); aurora_child_disconnect(); usleep(400000);   /* the window is gone from the screen first */
    struct wl_display* d = wl_display_connect(NULL); if (d) { wl_display_roundtrip(d); wl_display_disconnect(d); }   /* and Aurora knows who closed it (viewer_gone()) before another program runs here */
    execv("/bin/aurora-app", args); say("FAILED to start: %s", strerror(errno)); _exit(2);
}
static const struct { const char *name, *detail, *option; int glyph; } modes[] = {
    {"Whole screen", "Everything you see now", "--screen", G_DISPLAY}, {"Window", "Click the window you want", "--window", G_LAYERS},
    {"Selection", "Drag over a part of the screen", "--region", G_RECT}, {"Record", "The screen as a moving picture", "--record", G_CIRCLE}};
static int panel_selected; static bool panel_clipboard;
static void panel_run(void) {
    char* args[6]; int n = 0; args[n++] = "/bin/aurora-app"; args[n++] = "screenshot"; args[n++] = (char*)modes[panel_selected].option;
    if (panel_clipboard && panel_selected < 3) args[n++] = "--clipboard"; args[n] = NULL;
    take(args, "panel");
}
static void panel_draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h); ui_txt_c(w / 2, 27, "Screenshot", 15, 1, UI_TEXT);
    int tile = (w - 40 - 3 * 12) / 4, y = UI_HEADER + 10;
    for (int i = 0; i < 4; i++) {
        int x = 20 + i * (tile + 12), hot = UI_ID(MODE, i); bool on = i == panel_selected; ui_hot(hot, x, y, tile, 104); ui_note_button(x, y, tile, 104, modes[i].name);
        ui_box(x, y, tile, 104, 12, on ? ui_mix_colors(UI_CARD, ui_accent, 70) : ui_over(hot) ? UI_CARD2 : UI_CARD); if (on) { ui_stroke_color(x, y, tile, 104, 12, ui_accent, 255); ui_stroke_color(x + 1, y + 1, tile - 2, 102, 11, ui_accent, 255); }
        ui_glyph(modes[i].glyph, x + tile / 2 - 16, y + 20, 32, i == 3 ? UI_RED : on ? 0xFFFFFF : UI_SUB); ui_txt_c(x + tile / 2, y + 78, modes[i].name, 13, on, UI_TEXT);
    }
    y += 104 + 18; ui_txt_c(w / 2, y + 4, modes[panel_selected].detail, 13, 0, UI_SUB); y += 24;
    static const char* const targets[] = {"Save in Pictures", "Copy"}; bool record = panel_selected == 3;
    ui_segments(UI_ID(TARGET, 0), 20, y, 250, 34, targets, 2, panel_clipboard && !record); ui_button(UI_ID(GO, 0), w - 20 - 130, y, 130, 34, record ? "Record" : "Take it", 0, UI_PRIMARY);
    ui_txt_c(w / 2, h - 20, "Print: screen    Shift+Print: selection    with Ctrl: copy", 12, 0, UI_FAINT);
}
static bool panel_key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)mods; (void)utf8; if (sym == XKB_KEY_Escape) { app_quit(); return true; }
    if (sym == XKB_KEY_Left || sym == XKB_KEY_Up) { panel_selected = (panel_selected + 3) % 4; return true; }
    if (sym == XKB_KEY_Right || sym == XKB_KEY_Down) { panel_selected = (panel_selected + 1) % 4; return true; }
    if (sym == XKB_KEY_space) { panel_clipboard = !panel_clipboard; return true; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { panel_run(); return true; }
    return false;
}
static void panel_click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y); switch (UI_KIND(hit)) {
        case MODE: if (UI_INDEX(hit) == panel_selected && app_clicks() == 2) panel_run(); else panel_selected = UI_INDEX(hit); break;
        case TARGET: panel_clipboard = UI_INDEX(hit) == 1; break; case GO: panel_run(); break; default: break; }
}

/* ---------------------------------------------------------------- the question: another program started the tool
 * "Deny" has the focus, and for a moment after the window got the keyboard nothing counts: what the user was typing
 * elsewhere is no answer. */
static char** ask_args; static bool ask_record, ask_allow; static uint64_t ask_since;
static void ask_deny(void) { say("CANCELLED"); exit(1); }
static bool ask_close(void) { ask_deny(); return true; }
static bool ask_ready(void) { return ask_since && app_ms() - ask_since >= 700; }
static bool ask_tick(void) { if (!app_focused()) ask_since = 0; else if (!ask_since) ask_since = app_ms(); return false; }
static bool ask_key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)mods; (void)utf8; if (!ask_ready()) return true;
    if (sym == XKB_KEY_Escape) ask_deny();
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Left || sym == XKB_KEY_Right) ask_allow = !ask_allow;
    else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { if (ask_allow) take(ask_args, "question"); ask_deny(); }
    return true;
}
static void ask_click(int id, int x, int y) { (void)id; int hit = ui_at(x, y); if (UI_KIND(hit) == DENY) ask_deny(); if (UI_KIND(hit) == ALLOW && ask_ready()) take(ask_args, "question"); }
static void ask_draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h);
    ui_box(28, 54, 52, 52, 14, ui_mix_colors(UI_BG, ui_accent, 60)); ui_glyph(G_SHIELD, 40, 66, 28, ui_shade(ui_accent, 25));
    ui_txt_fit(98, 66, w - 122, ask_record ? "Record the screen?" : "Take a picture of the screen?", 17, 1, UI_TEXT);
    ui_para(98, 84, w - 122, ask_record ? "Another program started this. The recording shows everything that is on your screen." : "Another program started this. The picture shows everything that is on your screen.", 14, 21, UI_SUB, 3);
    ui_button(UI_ID(ALLOW, 0), w - 24 - 104, h - 56, 104, 34, "Allow", 0, ask_allow ? UI_PRIMARY : 0); ui_button(UI_ID(DENY, 0), w - 36 - 208, h - 56, 104, 34, "Deny", 0, ask_allow ? 0 : UI_PRIMARY);
}
int aurora_screenshot_open(int argc, char** argv) {
    if (argc >= 3 && argv[2][0] == '-') {
        static const struct app_hooks question = {.key = ask_key, .close = ask_close, .tick = ask_tick, .tick_ms = 100};
        ask_args = argv; for (int i = 2; i < argc; i++) if (!strcmp(argv[i], "--record")) ask_record = true;
        say("ASK record=%d", ask_record); int id = window_create("Screenshot", 0, 0, 60, 14, ask_draw, NULL); if (id < 0) return id;
        app_size(500, 240, 380, 200); app_unified(44); app_hooks(&question); window_set_on_click(id, ask_click); return id;
    }
    static const struct app_hooks hooks = {.key = panel_key}; printf("[64] AURORA SCREENSHOT PANEL\n"); fflush(stdout);
    int id = window_create("Screenshot", 0, 0, 60, 18, panel_draw, NULL); if (id < 0) return id;
    app_size(560, 300, 560, 300); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, panel_click); return id;
}
