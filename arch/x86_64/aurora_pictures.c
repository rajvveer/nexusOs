/* Decoding of picture files and the thumbnail worker (aurora_pictures.h). gdk-pixbuf recognizes the format from the data; its
 * loader scales while it decodes, so a thumbnail of a large JPEG costs little. BMP files are also read without a module. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "aurora_graphics.h"
#include "aurora_pictures.h"
#include "../../kernel/framebuffer.h"

#define FILE_LIMIT (96u << 20)
#define PIXEL_LIMIT 48000000ull
static struct {
    bool ready;
    void* (*loader)(void); void* (*typed)(const char*, void**); unsigned long (*connect)(void*, const char*, void (*)(void*, int, int, void*), void*, void*, int); void (*resize)(void*, int, int);
    int (*feed)(void*, const uint8_t*, size_t, void**); int (*finish)(void*, void**); void* (*get)(void*); void* (*orient)(void*);
    int (*width)(void*); int (*height)(void*); int (*stride)(void*); int (*channels)(void*); uint8_t* (*pixels)(void*); void (*unref)(void*);
    void* (*wrap)(const uint8_t*, int, int, int, int, int, int, void*, void*); int (*save)(void*, const char*, const char*, char**, char**, void**);
} api;
static pthread_mutex_t api_lock = PTHREAD_MUTEX_INITIALIZER;
static bool api_open(void) {
    pthread_mutex_lock(&api_lock);
    if (!api.ready) {
        void* lib = dlopen("libgdk_pixbuf-2.0.so.0", RTLD_NOW | RTLD_LOCAL); bool ok = lib != NULL;
        #define SYM(field, name) if (ok && !(api.field = dlsym(lib, name))) ok = false
        SYM(loader, "gdk_pixbuf_loader_new"); SYM(typed, "gdk_pixbuf_loader_new_with_type"); SYM(connect, "g_signal_connect_data"); SYM(resize, "gdk_pixbuf_loader_set_size"); SYM(feed, "gdk_pixbuf_loader_write"); SYM(finish, "gdk_pixbuf_loader_close");
        SYM(get, "gdk_pixbuf_loader_get_pixbuf"); SYM(orient, "gdk_pixbuf_apply_embedded_orientation"); SYM(width, "gdk_pixbuf_get_width"); SYM(height, "gdk_pixbuf_get_height"); SYM(stride, "gdk_pixbuf_get_rowstride");
        SYM(channels, "gdk_pixbuf_get_n_channels"); SYM(pixels, "gdk_pixbuf_get_pixels"); SYM(unref, "g_object_unref"); SYM(wrap, "gdk_pixbuf_new_from_data"); SYM(save, "gdk_pixbuf_savev");
        #undef SYM
        if (!ok && lib) dlclose(lib);
        api.ready = ok;
    }
    bool ready = api.ready; pthread_mutex_unlock(&api_lock); return ready;
}
static const char* format_of(const uint8_t* b, size_t n) {
    if (n >= 8 && !memcmp(b, "\x89PNG\r\n\x1a\n", 8)) return "PNG";
    if (n >= 3 && b[0] == 255 && b[1] == 216 && b[2] == 255) return "JPEG";
    if (n >= 18 && b[0] == 'B' && b[1] == 'M') return "BMP";
    if (n >= 6 && !memcmp(b, "GIF8", 4)) return "GIF";
    if (n >= 12 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4)) return "WebP";
    if (n >= 4 && (!memcmp(b, "II*\0", 4) || !memcmp(b, "MM\0*", 4))) return "TIFF";
    if (n >= 4 && !memcmp(b, "\0\0\1\0", 4)) return "ICO";
    return NULL;
}
struct sizing { int max, w, h; bool oversized; };
static void prepared(void* loader, int w, int h, void* data) {
    struct sizing* s = data; s->w = w; s->h = h;
    if (w < 1 || h < 1 || w > 32768 || h > 32768 || (uint64_t)w * h > PIXEL_LIMIT) { s->oversized = true; api.resize(loader, 1, 1); return; }
    if (s->max > 0 && (w > s->max || h > s->max)) { double k = (double)s->max / (w > h ? w : h); int nw = (int)(w * k + .5), nh = (int)(h * k + .5); api.resize(loader, nw < 1 ? 1 : nw, nh < 1 ? 1 : nh); }
}
static uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static bool bmp(const uint8_t* d, size_t n, struct picture* out) {   /* BI_RGB with 24 or 32 bits */
    if (n < 54 || le32(d + 14) < 40 || d[26] != 1 || d[27] || (d[28] != 24 && d[28] != 32) || d[29] || le32(d + 30)) return false;
    int w = (int32_t)le32(d + 18), h = (int32_t)le32(d + 22), rows = h == INT32_MIN ? 0 : h < 0 ? -h : h, bytes = d[28] / 8; if (w < 1 || rows < 1 || w > 32768 || rows > 32768 || (uint64_t)w * rows > PIXEL_LIMIT) return false;
    size_t start = le32(d + 10), stride = ((size_t)w * bytes + 3) & ~(size_t)3; if (start > n || stride * rows > n - start || !(out->pixels = malloc((size_t)w * rows * 4))) return false;
    for (int y = 0; y < rows; y++) { const uint8_t* p = d + start + stride * (h < 0 ? y : rows - 1 - y); for (int x = 0; x < w; x++, p += bytes) out->pixels[(size_t)y * w + x] = 0xFF000000u | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }
    out->w = out->full_w = w; out->h = out->full_h = rows; return true;
}
const char* picture_load(const char* path, int max_side, struct picture* out) {
    memset(out, 0, sizeof(*out)); struct stat st; int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK); if (fd < 0) return "The picture cannot be opened.";
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 1) { close(fd); return "This is not a picture."; }
    if (st.st_size > FILE_LIMIT) { close(fd); return "The picture is too large."; }
    size_t size = (size_t)st.st_size, have = 0; uint8_t* data = malloc(size); if (!data) { close(fd); return "Not enough memory for this picture."; }
    while (have < size) { ssize_t n = read(fd, data + have, size - have); if (n < 0 && errno == EINTR) continue; if (n <= 0) break; have += (size_t)n; }
    close(fd); out->format = format_of(data, have); const char* fault = "The picture is damaged or has an unknown format.";
    if (have != size || !out->format) { free(data); return fault; }
    if (!strcmp(out->format, "BMP") && bmp(data, size, out)) { free(data); return NULL; }
    if (!api_open()) { free(data); return "The picture library is not installed."; }
    struct sizing s = {.max = max_side}; char type[8]; size_t letters = strlen(out->format); for (size_t i = 0; i <= letters; i++) type[i] = (char)tolower((unsigned char)out->format[i]);
    void* loader = api.typed(type, NULL); if (!loader) loader = api.loader();      /* by name: guessing the type needs the MIME database, which a small system has not */
    if (!loader) { free(data); return fault; }
    api.connect(loader, "size-prepared", prepared, &s, NULL, 0); bool ok = true;
    for (size_t i = 0; i < size && ok && !s.oversized; i += 65536) ok = api.feed(loader, data + i, size - i > 65536 ? 65536 : size - i, NULL);
    if (!api.finish(loader, NULL)) ok = false;
    free(data); void* raw = ok && !s.oversized ? api.get(loader) : NULL; void* image = raw ? api.orient(raw) : NULL; api.unref(loader);
    if (s.oversized) return "The picture has too many pixels.";
    if (!image) return fault;
    int w = api.width(image), h = api.height(image), stride = api.stride(image), n = api.channels(image); const uint8_t* base = api.pixels(image);
    if (base && w > 0 && h > 0 && (n == 3 || n == 4) && (out->pixels = malloc((size_t)w * h * 4))) {
        for (int y = 0; y < h; y++) { const uint8_t* p = base + (size_t)y * stride; uint32_t* d = out->pixels + (size_t)y * w; for (int x = 0; x < w; x++, p += n) d[x] = (n == 4 ? (uint32_t)p[3] : 255u) << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; }
        bool turned = (w > h) != (s.w > s.h) && w != h; out->w = w; out->h = h; out->full_w = turned ? s.h : s.w; out->full_h = turned ? s.w : s.h; fault = NULL;
    } else fault = "Not enough memory for this picture.";
    api.unref(image); return fault;
}
bool picture_save_png(const char* path, const uint32_t* pixels, int w, int h, bool alpha) {
    if (w < 1 || h < 1 || !api_open()) return false;
    int n = alpha ? 4 : 3; uint8_t* bytes = malloc((size_t)w * h * n); if (!bytes) return false;
    for (size_t i = 0; i < (size_t)w * h; i++) { uint8_t* p = bytes + i * n; p[0] = (uint8_t)(pixels[i] >> 16); p[1] = (uint8_t)(pixels[i] >> 8); p[2] = (uint8_t)pixels[i]; if (alpha) p[3] = (uint8_t)(pixels[i] >> 24); }
    void* image = api.wrap(bytes, 0, alpha, 8, w, h, w * n, NULL, NULL); char part[4200]; snprintf(part, sizeof(part), "%s.XXXXXX", path);
    int fd = image ? mkostemp(part, O_CLOEXEC) : -1; if (fd >= 0) { if (fchmod(fd, 0644)) {} close(fd); }   /* a new file: a fixed name could be a link that came with an unpacked archive */
    bool ok = fd >= 0 && api.save(image, part, "png", NULL, NULL, NULL) && !rename(part, path); if (!ok && fd >= 0) { int e = errno; unlink(part); errno = e; } if (image) api.unref(image); free(bytes); return ok;
}

/* ---- thumbnails: a table of entries; the worker takes the entry that was asked for last ---- */
#define THUMBS 512
struct thumb { char* path; int64_t mtime; int side; unsigned used; int state; struct picture image; };   /* state: 0 free, 1 wanted, 2 being made, 3 done */
static struct thumb thumbs[THUMBS]; static unsigned clock_now; static bool worker_on, arrived;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t wanted = PTHREAD_COND_INITIALIZER;
static void* worker(void* unused) {
    (void)unused; pthread_mutex_lock(&lock);
    for (;;) {
        struct thumb* t = NULL; for (int i = 0; i < THUMBS; i++) if (thumbs[i].state == 1 && (!t || thumbs[i].used > t->used)) t = &thumbs[i];
        if (!t) { pthread_cond_wait(&wanted, &lock); continue; }
        char path[4200]; snprintf(path, sizeof(path), "%s", t->path); int side = t->side; t->state = 2; pthread_mutex_unlock(&lock);
        struct picture p; if (picture_load(path, side, &p)) { free(p.pixels); p.pixels = NULL; }
        pthread_mutex_lock(&lock); t->image = p; t->state = 3; arrived = true;
    }
    return NULL;
}
const struct picture* picture_thumb(const char* path, int64_t mtime, int side) {
    pthread_mutex_lock(&lock); struct thumb *t = NULL, *oldest = NULL; clock_now++;
    for (int i = 0; i < THUMBS && !t; i++) {
        struct thumb* e = &thumbs[i];
        if (e->state && e->side == side && e->mtime == mtime && !strcmp(e->path, path)) t = e;
        else if (e->state != 2 && (!oldest || !e->state || (oldest->state && e->used < oldest->used))) oldest = e;
    }
    if (!t && oldest) {
        t = oldest; free(t->path); free(t->image.pixels); memset(t, 0, sizeof(*t)); t->path = strdup(path);
        if (t->path) { t->mtime = mtime; t->side = side; t->state = 1; if (!worker_on) { pthread_t id; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED); worker_on = !pthread_create(&id, &a, worker, NULL); pthread_attr_destroy(&a); } pthread_cond_signal(&wanted); }
    }
    if (t) t->used = clock_now;
    const struct picture* p = t && t->state == 3 && t->image.pixels ? &t->image : NULL; pthread_mutex_unlock(&lock); return p;
}
bool thumbs_ready(void) { pthread_mutex_lock(&lock); bool r = arrived; arrived = false; pthread_mutex_unlock(&lock); return r; }
bool thumbs_busy(void) { pthread_mutex_lock(&lock); bool busy = arrived; for (int i = 0; i < THUMBS && !busy; i++) busy = thumbs[i].state == 1 || thumbs[i].state == 2; pthread_mutex_unlock(&lock); return busy; }

/* ---- drawing at the physical resolution: box average when it shrinks, bilinear when it grows a little, pixels above 3x ---- */
static int corner_cover(double dx, double dy, double r) { double d = sqrt(dx * dx + dy * dy) - r; return d <= -.5 ? 256 : d >= .5 ? 0 : (int)((.5 - d) * 256); }
void picture_draw(const struct picture* p, double sx, double sy, double sw, double sh, int x, int y, int w, int h, int radius) {
    uint32_t* canvas = fb_get_backbuffer(); int cw, ch; aurora_canvas_physical(&cw, &ch); int k = aurora_canvas_scale(); if (!canvas || !p || !p->pixels || w < 1 || h < 1 || sw <= 0 || sh <= 0) return;
    int x0 = (x * k) / 120, y0 = (y * k) / 120, x1 = ((x + w) * k) / 120, y1 = ((y + h) * k) / 120, pw = x1 - x0, ph = y1 - y0; if (pw < 1 || ph < 1) return;
    double fx = sw / pw, fy = sh / ph, r = radius * k / 120.0; bool shrink = fx > 1.05 || fy > 1.05, sharp = fx < .34;
    int cx0 = x0 < 0 ? 0 : x0, cx1 = x1 > cw ? cw : x1; if (cx0 >= cx1) return;
    struct col { int a, b; unsigned t; }* cols = malloc((size_t)(cx1 - cx0) * sizeof(*cols)); if (!cols) return;
    for (int i = cx0; i < cx1; i++) {
        double a = sx + (i - x0) * fx; struct col* c = &cols[i - cx0];
        if (shrink) { c->a = (int)a; c->b = (int)(a + fx); if (c->b <= c->a) c->b = c->a + 1; } else if (sharp) { c->a = c->b = (int)a; } else { a += fx * .5 - .5; c->a = (int)floor(a); c->t = (unsigned)((a - floor(a)) * 256); c->b = c->a + 1; }
        if (c->a < 0) c->a = 0; if (c->a >= p->w) c->a = p->w - 1; if (c->b < (shrink ? 1 : 0)) c->b = shrink ? 1 : 0; if (c->b > p->w - (shrink ? 0 : 1)) c->b = p->w - (shrink ? 0 : 1);
    }
    for (int j = y0 < 0 ? 0 : y0; j < y1 && j < ch; j++) {
        double b = sy + (j - y0) * fy; int ya, yb; unsigned ty = 0;
        if (shrink) { ya = (int)b; yb = (int)(b + fy); if (yb <= ya) yb = ya + 1; } else if (sharp) ya = yb = (int)b; else { b += fy * .5 - .5; ya = (int)floor(b); ty = (unsigned)((b - floor(b)) * 256); yb = ya + 1; }
        if (ya < 0) ya = 0; if (ya >= p->h) ya = p->h - 1; if (yb < (shrink ? 1 : 0)) yb = shrink ? 1 : 0; if (yb > p->h - (shrink ? 0 : 1)) yb = p->h - (shrink ? 0 : 1);
        uint32_t* out = canvas + (size_t)j * cw; int step_y = shrink && yb - ya > 6 ? (yb - ya) / 6 : 1;
        for (int i = cx0; i < cx1; i++) {
            const struct col* c = &cols[i - cx0]; unsigned A, R, G, B;
            if (shrink) {
                uint64_t sa = 0, sr = 0, sg = 0, sb = 0; unsigned n = 0; int step_x = c->b - c->a > 6 ? (c->b - c->a) / 6 : 1;
                for (int yy = ya; yy < yb; yy += step_y) { const uint32_t* row = p->pixels + (size_t)yy * p->w; for (int xx = c->a; xx < c->b; xx += step_x) { uint32_t v = row[xx]; unsigned a = v >> 24; sa += a; sr += (v >> 16 & 255) * a; sg += (v >> 8 & 255) * a; sb += (v & 255) * a; n++; } }
                if (!n || !sa) continue;
                A = (unsigned)(sa / n); R = (unsigned)(sr / sa); G = (unsigned)(sg / sa); B = (unsigned)(sb / sa);
            } else if (sharp) { uint32_t v = p->pixels[(size_t)ya * p->w + c->a]; A = v >> 24; R = v >> 16 & 255; G = v >> 8 & 255; B = v & 255; }
            else {
                uint32_t v[4] = {p->pixels[(size_t)ya * p->w + c->a], p->pixels[(size_t)ya * p->w + c->b], p->pixels[(size_t)yb * p->w + c->a], p->pixels[(size_t)yb * p->w + c->b]}; unsigned q[4]; unsigned f[4] = {(256 - c->t) * (256 - ty), c->t * (256 - ty), (256 - c->t) * ty, c->t * ty};
                for (int s = 0; s < 4; s++) { unsigned sum = 0; for (int m = 0; m < 4; m++) sum += (v[m] >> (s * 8) & 255) * f[m]; q[s] = sum >> 16; }
                A = q[3]; R = q[2]; G = q[1]; B = q[0];
            }
            unsigned alpha = A + (A >> 7);
            if (r > 0) { double px = i + .5 - x0, py = j + .5 - y0, dx = px < r ? r - px : px > pw - r ? px - (pw - r) : 0, dy = py < r ? r - py : py > ph - r ? py - (ph - r) : 0; if (dx > 0 && dy > 0) alpha = alpha * (unsigned)corner_cover(dx, dy, r) >> 8; }
            if (!alpha) continue;
            uint32_t d = out[i]; if (alpha >= 256) { out[i] = R << 16 | G << 8 | B; continue; }
            unsigned dr = d >> 16 & 255, dg = d >> 8 & 255, db = d & 255; out[i] = (dr + ((int)(R - dr) * (int)alpha >> 8)) << 16 | (dg + ((int)(G - dg) * (int)alpha >> 8)) << 8 | (db + ((int)(B - db) * (int)alpha >> 8));
        }
    }
    free(cols);
}
