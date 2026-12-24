/* dmacaptest: dma-buf screen capture against Aurora (tests/test_aurora_capture_dmabuf.py, desk3b), on the virgl GPU path.
 * ext-image-copy-capture-v1 and zwlr_screencopy_manager_v1 version 3, each with wl_shm and zwp_linux_dmabuf_v1 buffers
 * (virtio-gpu resources made on /dev/dri/renderD128, linear XRGB8888, exported as dma-bufs): the dma-buf constraints are
 * advertised, a dma-buf capture holds the same pixels as a shared-memory one, buffers of the wrong size are refused.
 * Output: "DMACAP <check> PASS|FAIL detail" lines, then "DMACAP DONE passed=N failed=M" (exit 0 when all passed). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"

/* ---- zwp_linux_dmabuf_v1 v3 and zwlr_screencopy_manager_v1 v3 client glue (as wayland-scanner emits it) ---- */
extern const struct wl_interface zwp_linux_buffer_params_v1_interface;
static const struct wl_interface* lin_types[] = {NULL, NULL, NULL, NULL, NULL, NULL, &zwp_linux_buffer_params_v1_interface, &wl_buffer_interface, NULL, NULL, NULL, NULL, &wl_buffer_interface};
static const struct wl_message lin_requests[] = {{"destroy", "", lin_types + 0}, {"create_params", "n", lin_types + 6}};
static const struct wl_message lin_events[] = {{"format", "u", lin_types + 0}, {"modifier", "3uuu", lin_types + 0}};
const struct wl_interface zwp_linux_dmabuf_v1_interface = {"zwp_linux_dmabuf_v1", 3, 2, lin_requests, 2, lin_events};
static const struct wl_message par_requests[] = {{"destroy", "", lin_types + 0}, {"add", "huuuuu", lin_types + 0}, {"create", "iiuu", lin_types + 0}, {"create_immed", "2niiuu", lin_types + 7}};
static const struct wl_message par_events[] = {{"created", "n", lin_types + 12}, {"failed", "", lin_types + 0}};
const struct wl_interface zwp_linux_buffer_params_v1_interface = {"zwp_linux_buffer_params_v1", 3, 4, par_requests, 2, par_events};
extern const struct wl_interface zwlr_screencopy_frame_v1_interface;
static const struct wl_interface* wlr_types[] = {NULL, NULL, NULL, NULL, &zwlr_screencopy_frame_v1_interface, NULL, &wl_output_interface,
                                                 &zwlr_screencopy_frame_v1_interface, NULL, &wl_output_interface, NULL, NULL, NULL, NULL, &wl_buffer_interface};
static const struct wl_message wlr_manager_requests[] = {{"capture_output", "nio", wlr_types + 4}, {"capture_output_region", "nioiiii", wlr_types + 7}, {"destroy", "", wlr_types + 0}};
const struct wl_interface zwlr_screencopy_manager_v1_interface = {"zwlr_screencopy_manager_v1", 3, 3, wlr_manager_requests, 0, NULL};
static const struct wl_message wlr_frame_requests[] = {{"copy", "o", wlr_types + 14}, {"destroy", "", wlr_types + 0}, {"copy_with_damage", "2o", wlr_types + 14}};
static const struct wl_message wlr_frame_events[] = {{"buffer", "uuuu", wlr_types + 0}, {"flags", "u", wlr_types + 0}, {"ready", "uuu", wlr_types + 0}, {"failed", "", wlr_types + 0},
                                                     {"damage", "2uuuu", wlr_types + 0}, {"linux_dmabuf", "3uuu", wlr_types + 0}, {"buffer_done", "3", wlr_types + 0}};
const struct wl_interface zwlr_screencopy_frame_v1_interface = {"zwlr_screencopy_frame_v1", 3, 3, wlr_frame_requests, 7, wlr_frame_events};

#define XRGB8888 0x34325258u
static int passed, failed;
static void result(const char* name, bool ok, const char* format, ...) {
    char detail[400]; va_list a; va_start(a, format); vsnprintf(detail, sizeof(detail), format, a); va_end(a);
    printf("DMACAP %s %s %s\n", name, ok ? "PASS" : "FAIL", detail); fflush(stdout); if (ok) passed++; else failed++;
}
static uint64_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

static struct wl_display* wd; static struct wl_shm* shm; static struct wl_output* output; static struct wl_proxy* linux_dmabuf; static struct wl_proxy* wlr;
static struct ext_output_image_capture_source_manager_v1* osrc; static struct ext_image_copy_capture_manager_v1* copier;
static void lin_format(void* d, struct wl_proxy* p, uint32_t f) { (void)d; (void)p; (void)f; }
static void lin_modifier(void* d, struct wl_proxy* p, uint32_t f, uint32_t hi, uint32_t lo) { (void)d; (void)p; (void)f; (void)hi; (void)lo; }
static const struct { void (*format)(void*, struct wl_proxy*, uint32_t); void (*modifier)(void*, struct wl_proxy*, uint32_t, uint32_t, uint32_t); } lin_listener = {lin_format, lin_modifier};
static void global(void* d, struct wl_registry* r, uint32_t id, const char* name, uint32_t version) {
    (void)d;
    if (!strcmp(name, "wl_shm")) shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (!strcmp(name, "wl_output") && !output) output = wl_registry_bind(r, id, &wl_output_interface, 1);
    else if (!strcmp(name, "zwp_linux_dmabuf_v1") && version >= 3 && !linux_dmabuf) { linux_dmabuf = wl_registry_bind(r, id, &zwp_linux_dmabuf_v1_interface, 3); wl_proxy_add_listener(linux_dmabuf, (void (**)(void))&lin_listener, NULL); }
    else if (!strcmp(name, "zwlr_screencopy_manager_v1") && version >= 3) wlr = wl_registry_bind(r, id, &zwlr_screencopy_manager_v1_interface, 3);
    else if (!strcmp(name, "ext_output_image_capture_source_manager_v1")) osrc = wl_registry_bind(r, id, &ext_output_image_capture_source_manager_v1_interface, 1);
    else if (!strcmp(name, "ext_image_copy_capture_manager_v1")) copier = wl_registry_bind(r, id, &ext_image_copy_capture_manager_v1_interface, 1);
}
static void global_remove(void* d, struct wl_registry* r, uint32_t id) { (void)d; (void)r; (void)id; }
static const struct wl_registry_listener reg_l = {global, global_remove};
static bool pump(bool* a, bool* b, int timeout) {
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

/* ---- buffers: shared memory, and virtio-gpu dma-bufs ---- */
struct buf { struct wl_buffer* b; uint32_t* px; size_t size; int w, h, fd; uint32_t handle; };
static bool shm_buf(struct buf* o, int w, int h) {
    memset(o, 0, sizeof(*o)); o->fd = -1; o->w = w; o->h = h; o->size = (size_t)w * h * 4;
    int fd = memfd_create("dmacap", MFD_CLOEXEC); if (fd < 0 || ftruncate(fd, (off_t)o->size)) return false;
    o->px = mmap(NULL, o->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (o->px == MAP_FAILED) { o->px = NULL; close(fd); return false; }
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, (int32_t)o->size); close(fd);
    o->b = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888); wl_shm_pool_destroy(pool); return o->b != NULL;
}
static int render_fd = -1;
struct virtgpu_create { uint32_t target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, bo_handle, res_handle, size, stride; };
struct virtgpu_map { uint64_t offset; uint32_t handle, pad; };
struct drm_prime { uint32_t handle, flags; int32_t fd; };
#define VIRTGPU_IOWR(nr, size) (0xC0000000U | ((uint32_t)(size) << 16) | ('d' << 8) | (nr))
static bool dma_buf(struct buf* o, int w, int h) {
    memset(o, 0, sizeof(*o)); o->fd = -1; o->w = w; o->h = h; o->size = (size_t)w * h * 4;
    struct virtgpu_create c; memset(&c, 0, sizeof(c));
    c.target = 2; c.format = 2; c.bind = (1u << 1) | (1u << 3) | (1u << 20);   /* 2D texture, B8G8R8X8; render target, sampler view, shared */
    c.width = (uint32_t)w; c.height = (uint32_t)h; c.depth = 1; c.array_size = 1; c.size = (uint32_t)o->size; c.stride = (uint32_t)w * 4u;
    if (ioctl(render_fd, VIRTGPU_IOWR(0x44, sizeof(c)), &c)) return false;
    o->handle = c.bo_handle;
    struct drm_prime prime = {c.bo_handle, O_CLOEXEC | O_RDWR, -1};
    if (ioctl(render_fd, VIRTGPU_IOWR(0x2D, sizeof(prime)), &prime) || prime.fd < 0) return false;
    o->fd = prime.fd;
    struct virtgpu_map m = {0, c.bo_handle, 0};
    if (ioctl(render_fd, VIRTGPU_IOWR(0x41, sizeof(m)), &m)) return false;
    o->px = mmap(NULL, o->size, PROT_READ, MAP_SHARED, render_fd, (off_t)m.offset); if (o->px == MAP_FAILED) { o->px = NULL; return false; }
    struct wl_proxy* params = wl_proxy_marshal_flags(linux_dmabuf, 1, &zwp_linux_buffer_params_v1_interface, 3, 0, NULL);
    wl_proxy_marshal_flags(params, 1, NULL, 3, 0, o->fd, 0u, 0u, (uint32_t)w * 4u, 0u, 0u);
    o->b = (struct wl_buffer*)wl_proxy_marshal_flags(params, 3, &wl_buffer_interface, 3, 0, NULL, w, h, XRGB8888, 0u);
    wl_proxy_marshal_flags(params, 0, NULL, 3, WL_MARSHAL_FLAG_DESTROY);
    return o->b != NULL;
}
static void buf_free(struct buf* o) {
    if (o->b) wl_buffer_destroy(o->b);
    if (o->px) munmap(o->px, o->size);
    if (o->fd >= 0) close(o->fd);
    if (o->handle) { struct { uint32_t handle, pad; } close_request = {o->handle, 0}; ioctl(render_fd, 0x40086409, &close_request); }
    memset(o, 0, sizeof(*o)); o->fd = -1;
}
/* the share of equal pixels (RGB) in the middle half of the rows (the menu-bar clock may tick between captures) */
static double same(const struct buf* a, const struct buf* b) {
    if (!a->px || !b->px || a->w != b->w || a->h != b->h) return 0;
    size_t equal = 0, total = 0;
    for (int y = a->h / 4; y < a->h * 3 / 4; y++) for (int x = 0; x < a->w; x++, total++) equal += ((a->px[(size_t)y * a->w + x] ^ b->px[(size_t)y * a->w + x]) & 0xFFFFFF) == 0;
    return total ? (double)equal / (double)total : 0;
}
static bool varied(const struct buf* a) {   /* not a blank buffer */
    uint32_t first = a->px[(size_t)(a->h / 2) * a->w] & 0xFFFFFF; size_t differ = 0;
    for (int y = a->h / 4; y < a->h * 3 / 4; y += 7) for (int x = 0; x < a->w; x += 7) differ += (a->px[(size_t)y * a->w + x] & 0xFFFFFF) != first;
    return differ > 100;
}

/* ---- ext-image-copy-capture: one session per capture (its first frame is immediate) ---- */
struct ext { int w, h; bool done, stopped, dmabuf_device, dmabuf_xrgb_linear, shm_xrgb, ready, failed; uint32_t reason; dev_t device; };
static void s_size(void* d, struct ext_image_copy_capture_session_v1* s, uint32_t w, uint32_t h) { (void)s; ((struct ext*)d)->w = (int)w; ((struct ext*)d)->h = (int)h; }
static void s_shm(void* d, struct ext_image_copy_capture_session_v1* s, uint32_t f) { (void)s; if (f == WL_SHM_FORMAT_XRGB8888) ((struct ext*)d)->shm_xrgb = true; }
static void s_dev(void* d, struct ext_image_copy_capture_session_v1* s, struct wl_array* a) { (void)s; struct ext* e = d; if (a->size == sizeof(dev_t)) { memcpy(&e->device, a->data, sizeof(dev_t)); e->dmabuf_device = true; } }
static void s_dma(void* d, struct ext_image_copy_capture_session_v1* s, uint32_t f, struct wl_array* m) {
    (void)s; struct ext* e = d; if (f != XRGB8888) return;
    for (size_t i = 0; i + 8 <= m->size; i += 8) { uint64_t mod; memcpy(&mod, (char*)m->data + i, 8); if (!mod) e->dmabuf_xrgb_linear = true; }
}
static void s_done(void* d, struct ext_image_copy_capture_session_v1* s) { (void)s; ((struct ext*)d)->done = true; }
static void s_stopped(void* d, struct ext_image_copy_capture_session_v1* s) { (void)s; ((struct ext*)d)->stopped = true; }
static const struct ext_image_copy_capture_session_v1_listener s_l = {s_size, s_shm, s_dev, s_dma, s_done, s_stopped};
static void f_transform(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t t) { (void)d; (void)f; (void)t; }
static void f_damage(void* d, struct ext_image_copy_capture_frame_v1* f, int32_t x, int32_t y, int32_t w, int32_t h) { (void)d; (void)f; (void)x; (void)y; (void)w; (void)h; }
static void f_time(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t a, uint32_t b, uint32_t c) { (void)d; (void)f; (void)a; (void)b; (void)c; }
static void f_ready(void* d, struct ext_image_copy_capture_frame_v1* f) { (void)f; ((struct ext*)d)->ready = true; }
static void f_failed(void* d, struct ext_image_copy_capture_frame_v1* f, uint32_t r) { (void)f; ((struct ext*)d)->failed = true; ((struct ext*)d)->reason = r; }
static const struct ext_image_copy_capture_frame_v1_listener f_l = {f_transform, f_damage, f_time, f_ready, f_failed};
/* constraints into *e; with a buffer maker: one frame into o (made at w+shrink x h) */
static bool ext_capture(struct ext* e, bool dmabuf, int shrink, struct buf* o) {
    memset(e, 0, sizeof(*e));
    struct ext_image_capture_source_v1* src = ext_output_image_capture_source_manager_v1_create_source(osrc, output);
    struct ext_image_copy_capture_session_v1* s = ext_image_copy_capture_manager_v1_create_session(copier, src, 0); ext_image_capture_source_v1_destroy(src);
    ext_image_copy_capture_session_v1_add_listener(s, &s_l, e);
    bool ok = pump(&e->done, &e->stopped, 5000) && e->done && e->w > 0;
    if (ok && o) {
        ok = dmabuf ? dma_buf(o, e->w + shrink, e->h) : shm_buf(o, e->w + shrink, e->h);
        if (ok) {
            struct ext_image_copy_capture_frame_v1* f = ext_image_copy_capture_session_v1_create_frame(s); ext_image_copy_capture_frame_v1_add_listener(f, &f_l, e);
            ext_image_copy_capture_frame_v1_attach_buffer(f, o->b); ext_image_copy_capture_frame_v1_damage_buffer(f, 0, 0, o->w, o->h); ext_image_copy_capture_frame_v1_capture(f);
            ok = pump(&e->ready, &e->failed, 5000); ext_image_copy_capture_frame_v1_destroy(f);
        }
    }
    ext_image_copy_capture_session_v1_destroy(s); wl_display_roundtrip(wd); return ok;
}

/* ---- wlr-screencopy: one frame object per copy ---- */
struct wlr { uint32_t shm_format, shm_w, shm_h, shm_stride, dma_format, dma_w, dma_h; bool done, ready, failed, flags_seen, damage_seen; };
static void w_buffer(void* d, struct wl_proxy* p, uint32_t f, uint32_t w, uint32_t h, uint32_t stride) { (void)p; struct wlr* r = d; r->shm_format = f; r->shm_w = w; r->shm_h = h; r->shm_stride = stride; }
static void w_flags(void* d, struct wl_proxy* p, uint32_t f) { (void)p; (void)f; ((struct wlr*)d)->flags_seen = true; }
static void w_ready(void* d, struct wl_proxy* p, uint32_t a, uint32_t b, uint32_t c) { (void)p; (void)a; (void)b; (void)c; ((struct wlr*)d)->ready = true; }
static void w_failed(void* d, struct wl_proxy* p) { (void)p; ((struct wlr*)d)->failed = true; }
static void w_damage(void* d, struct wl_proxy* p, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { (void)p; (void)x; (void)y; (void)w; (void)h; ((struct wlr*)d)->damage_seen = true; }
static void w_dmabuf(void* d, struct wl_proxy* p, uint32_t f, uint32_t w, uint32_t h) { (void)p; struct wlr* r = d; r->dma_format = f; r->dma_w = w; r->dma_h = h; }
static void w_done(void* d, struct wl_proxy* p) { (void)p; ((struct wlr*)d)->done = true; }
static const struct {
    void (*buffer)(void*, struct wl_proxy*, uint32_t, uint32_t, uint32_t, uint32_t); void (*flags)(void*, struct wl_proxy*, uint32_t);
    void (*ready)(void*, struct wl_proxy*, uint32_t, uint32_t, uint32_t); void (*failed)(void*, struct wl_proxy*);
    void (*damage)(void*, struct wl_proxy*, uint32_t, uint32_t, uint32_t, uint32_t); void (*linux_dmabuf)(void*, struct wl_proxy*, uint32_t, uint32_t, uint32_t);
    void (*buffer_done)(void*, struct wl_proxy*);
} w_l = {w_buffer, w_flags, w_ready, w_failed, w_damage, w_dmabuf, w_done};
/* 0: shm, 1: dma-buf; damage: copy_with_damage; shrink: a wrong-size buffer */
static bool wlr_capture(struct wlr* r, bool dmabuf, bool damage, int shrink, struct buf* o) {
    memset(r, 0, sizeof(*r));
    struct wl_proxy* frame = wl_proxy_marshal_flags(wlr, 0, &zwlr_screencopy_frame_v1_interface, 3, 0, NULL, 0, output);
    wl_proxy_add_listener(frame, (void (**)(void))&w_l, r);
    bool ok = pump(&r->done, &r->failed, 5000) && r->done && r->shm_w > 0;
    if (ok) {
        int w = (int)(dmabuf ? r->dma_w : r->shm_w) + shrink, h = (int)(dmabuf ? r->dma_h : r->shm_h);
        ok = dmabuf ? (r->dma_w > 0 && dma_buf(o, w, h)) : shm_buf(o, w, h);
        if (ok) { wl_proxy_marshal_flags(frame, damage ? 2 : 0, NULL, 3, 0, o->b); ok = pump(&r->ready, &r->failed, 5000); }
    }
    wl_proxy_marshal_flags(frame, 1, NULL, 3, WL_MARSHAL_FLAG_DESTROY); wl_display_roundtrip(wd); return ok;
}

int main(int argc, char** argv) {
    int settle = argc > 1 ? atoi(argv[1]) : 8; sleep((unsigned)settle);   /* the desktop is up and still */
    wd = wl_display_connect(NULL); if (!wd) { printf("DMACAP DONE passed=0 failed=1 (no Wayland display)\n"); return 1; }
    struct wl_registry* reg = wl_display_get_registry(wd); wl_registry_add_listener(reg, &reg_l, NULL); wl_display_roundtrip(wd); wl_display_roundtrip(wd);
    render_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    result("globals", shm && output && osrc && copier && linux_dmabuf && wlr && render_fd >= 0, "shm=%d output=%d ext=%d linux_dmabuf=%d wlr=%d render=%d", !!shm, !!output, osrc && copier, !!linux_dmabuf, !!wlr, render_fd >= 0);
    if (!shm || !output || !osrc || !copier) { printf("DMACAP DONE passed=%d failed=%d\n", passed, failed); return 1; }
    struct stat st; bool render_ok = render_fd >= 0 && !fstat(render_fd, &st);
    struct ext e; struct buf ref = {0}, dma = {0}, bad = {0};
    ext_capture(&e, false, 0, &ref);
    result("ext-shm", e.ready && varied(&ref), "%dx%d ready=%d", e.w, e.h, e.ready);
    result("ext-dmabuf-constraints", e.dmabuf_device && e.dmabuf_xrgb_linear && render_ok && e.device == st.st_rdev, "device=%d (%u:%u, render node %u:%u) xrgb_linear=%d",
           e.dmabuf_device, major(e.device), minor(e.device), render_ok ? major(st.st_rdev) : 0, render_ok ? minor(st.st_rdev) : 0, e.dmabuf_xrgb_linear);
    if (linux_dmabuf && render_fd >= 0) {
        bool got = ext_capture(&e, true, 0, &dma);
        double share = got && e.ready ? same(&ref, &dma) : 0;
        result("ext-dmabuf-pixels", got && e.ready && share >= 0.98, "ready=%d failed=%d same=%.4f", e.ready, e.failed, share);
        buf_free(&dma);
        ext_capture(&e, true, -16, &bad);
        result("ext-dmabuf-wrong-size", e.failed && e.reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS && !e.ready, "failed=%d reason=%u", e.failed, e.reason);
        buf_free(&bad);
    }
    if (wlr) {
        struct wlr r; struct buf w1 = {0};
        wlr_capture(&r, false, false, 0, &w1);
        double share = r.ready ? same(&ref, &w1) : 0;
        result("wlr-shm", r.ready && r.flags_seen && r.shm_format == WL_SHM_FORMAT_XRGB8888 && share >= 0.98, "buffer %u %ux%u stride %u ready=%d same=%.4f", r.shm_format, r.shm_w, r.shm_h, r.shm_stride, r.ready, share);
        result("wlr-linux-dmabuf-event", r.dma_format == XRGB8888 && r.dma_w == r.shm_w && r.dma_h == r.shm_h, "format=0x%x %ux%u", r.dma_format, r.dma_w, r.dma_h);
        buf_free(&w1);
        if (linux_dmabuf && render_fd >= 0) {
            wlr_capture(&r, true, false, 0, &w1); share = r.ready ? same(&ref, &w1) : 0;
            result("wlr-dmabuf-pixels", r.ready && share >= 0.98, "ready=%d failed=%d same=%.4f", r.ready, r.failed, share);
            buf_free(&w1);
            wlr_capture(&r, true, true, 0, &w1);
            result("wlr-dmabuf-copy-with-damage", r.ready && r.damage_seen, "ready=%d damage=%d", r.ready, r.damage_seen);
            buf_free(&w1);
        }
    }
    buf_free(&ref);
    result("connection-alive", wl_display_roundtrip(wd) >= 0, "error=%d", wl_display_get_error(wd));
    if (wlr) {   /* last: a buffer of the wrong size is wlr-screencopy's invalid_buffer protocol error, which ends this connection */
        struct wlr r; struct buf w1 = {0}; bool use_dma = linux_dmabuf && render_fd >= 0;
        wlr_capture(&r, use_dma, false, -16, &w1);
        const struct wl_interface* iface = NULL; uint32_t id = 0; int code = wl_display_get_error(wd) == EPROTO ? (int)wl_display_get_protocol_error(wd, &iface, &id) : -1;
        result("wlr-wrong-size-refused", !r.ready && code == 1 && iface && !strcmp(iface->name, "zwlr_screencopy_frame_v1"), "%s buffer: ready=%d error=%d %s code=%d",
               use_dma ? "dma-buf" : "shm", r.ready, wl_display_get_error(wd), iface ? iface->name : "-", code);
        if (w1.px) munmap(w1.px, w1.size);
        if (w1.fd >= 0) close(w1.fd);
    }
    printf("DMACAP DONE passed=%d failed=%d\n", passed, failed); fflush(stdout);
    return failed ? 1 : 0;
}
