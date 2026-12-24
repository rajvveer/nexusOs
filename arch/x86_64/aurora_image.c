/* Images: aurora_image.h. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include "aurora_image.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_MAX_DIMENSIONS 16384
#include <stb/stb_image.h>
#pragma clang diagnostic pop

static struct { bool tried; int (*info)(const uint8_t*, size_t, int*, int*); uint8_t* (*decode)(const uint8_t*, size_t, int*, int*); void (*release)(void*); } webp;
static bool webp_load(void) {
    if (!webp.tried) {
        webp.tried = true; void* h = dlopen("libwebp.so.7", RTLD_NOW | RTLD_LOCAL);
        if (h) { webp.info = (int (*)(const uint8_t*, size_t, int*, int*))dlsym(h, "WebPGetInfo"); webp.decode = (uint8_t * (*)(const uint8_t*, size_t, int*, int*))dlsym(h, "WebPDecodeRGBA");
                 webp.release = (void (*)(void*))dlsym(h, "WebPFree"); }
    }
    return webp.info && webp.decode && webp.release;
}
static unsigned char* slurp(const char* path, size_t* size, char* why, size_t why_size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY); struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) { snprintf(why, why_size, "%s", fd < 0 ? strerror(errno) : "not a regular file"); if (fd >= 0) close(fd); return NULL; }
    if ((unsigned long long)st.st_size > AURORA_IMAGE_MAX_BYTES) { snprintf(why, why_size, "file larger than %u MiB", AURORA_IMAGE_MAX_BYTES >> 20); close(fd); return NULL; }
    unsigned char* data = malloc((size_t)st.st_size + 1); size_t got = 0;
    while (data && got < (size_t)st.st_size) { ssize_t n = read(fd, data + got, (size_t)st.st_size - got); if (n < 0 && errno == EINTR) continue; if (n <= 0) break; got += (size_t)n; }
    close(fd); if (!data) { snprintf(why, why_size, "out of memory"); return NULL; }
    *size = got; return data;
}
static bool from_rgba(const uint8_t* rgba, int w, int h, struct aurora_image* out) {
    out->px = malloc((size_t)w * h * 4); if (!out->px) return false; out->w = w; out->h = h; out->alpha = false;
    for (size_t i = 0; i < (size_t)w * h; i++) { const uint8_t* p = rgba + i * 4; out->px[i] = (uint32_t)p[3] << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; if (p[3] != 255) out->alpha = true; }
    return true;
}
bool aurora_image_load(const char* path, struct aurora_image* out, char* why, size_t why_size) {
    memset(out, 0, sizeof(*out)); char scratch[8]; if (!why) { why = scratch; why_size = sizeof(scratch); } why[0] = 0;
    size_t size; unsigned char* data = slurp(path, &size, why, why_size); if (!data) return false;
    int w = 0, h = 0, n = 0; bool ok = false;
    if (size >= 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WEBP", 4)) {
        if (!webp_load()) snprintf(why, why_size, "WebP needs libwebp.so.7");
        else if (!webp.info(data, size, &w, &h) || w <= 0 || h <= 0) snprintf(why, why_size, "damaged WebP picture");
        else if ((unsigned long long)w * h > AURORA_IMAGE_MAX_PIXELS) snprintf(why, why_size, "picture too large (%dx%d)", w, h);
        else { uint8_t* rgba = webp.decode(data, size, &w, &h); if (rgba) { ok = from_rgba(rgba, w, h, out); webp.release(rgba); snprintf(out->format, sizeof(out->format), "WebP"); } else snprintf(why, why_size, "damaged WebP picture"); }
    } else if (size > INT_MAX || !stbi_info_from_memory(data, (int)size, &w, &h, &n)) snprintf(why, why_size, "not a picture Preview can read");
    else if (w <= 0 || h <= 0 || (unsigned long long)w * h > AURORA_IMAGE_MAX_PIXELS) snprintf(why, why_size, "picture too large (%dx%d)", w, h);
    else {
        uint8_t* rgba = stbi_load_from_memory(data, (int)size, &w, &h, &n, 4);
        if (!rgba) snprintf(why, why_size, "damaged picture (%s)", stbi_failure_reason() ? stbi_failure_reason() : "?");
        else {
            ok = from_rgba(rgba, w, h, out); stbi_image_free(rgba);
            const char* f = size >= 8 && !memcmp(data, "\x89PNG", 4) ? "PNG" : size >= 3 && data[0] == 0xff && data[1] == 0xd8 ? "JPEG" : size >= 3 && !memcmp(data, "GIF", 3) ? "GIF" : size >= 2 && data[0] == 'B' && data[1] == 'M' ? "BMP" : "image";
            snprintf(out->format, sizeof(out->format), "%s", f);
        }
    }
    free(data);
    if (!ok && !why[0]) snprintf(why, why_size, "out of memory");
    return ok;
}
void aurora_image_free(struct aurora_image* image) { free(image->px); image->px = NULL; image->w = image->h = 0; }
bool aurora_image_scale(const struct aurora_image* in, int w, int h, struct aurora_image* out) {   /* box filter when shrinking */
    if (w < 1) w = 1; if (h < 1) h = 1; memset(out, 0, sizeof(*out));
    out->px = malloc((size_t)w * h * 4); if (!out->px) return false; out->w = w; out->h = h; out->alpha = in->alpha;
    for (int y = 0; y < h; y++) {
        int y0 = (int)((long long)y * in->h / h), y1 = (int)((long long)(y + 1) * in->h / h); if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < w; x++) {
            int x0 = (int)((long long)x * in->w / w), x1 = (int)((long long)(x + 1) * in->w / w); if (x1 <= x0) x1 = x0 + 1;
            unsigned long a = 0, r = 0, g = 0, b = 0, n = 0; int step = (x1 - x0) * (y1 - y0) > 64 ? 2 : 1;
            for (int yy = y0; yy < y1 && yy < in->h; yy += step) for (int xx = x0; xx < x1 && xx < in->w; xx += step) {
                uint32_t p = in->px[(size_t)yy * in->w + xx]; a += p >> 24; r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255; n++; }
            if (!n) n = 1; out->px[(size_t)y * w + x] = (uint32_t)(a / n) << 24 | (uint32_t)(r / n) << 16 | (uint32_t)(g / n) << 8 | (uint32_t)(b / n);
        }
    }
    return true;
}
bool aurora_image_thumbnail(const char* path, int max_side, struct aurora_image* out) {
    struct aurora_image full; if (!aurora_image_load(path, &full, NULL, 0)) return false;
    int w = full.w, h = full.h; if (w > max_side || h > max_side) { if (w >= h) { h = (int)((long long)h * max_side / w); w = max_side; } else { w = (int)((long long)w * max_side / h); h = max_side; } }
    bool ok = aurora_image_scale(&full, w, h, out); snprintf(out->format, sizeof(out->format), "%s", full.format); aurora_image_free(&full); return ok;
}
bool aurora_image_rotate(struct aurora_image* image, bool clockwise) {
    uint32_t* px = malloc((size_t)image->w * image->h * 4); if (!px) return false;
    for (int y = 0; y < image->h; y++) for (int x = 0; x < image->w; x++) {
        int nx = clockwise ? image->h - 1 - y : y, ny = clockwise ? x : image->w - 1 - x;
        px[(size_t)ny * image->h + nx] = image->px[(size_t)y * image->w + x];
    }
    free(image->px); image->px = px; int t = image->w; image->w = image->h; image->h = t; return true;
}

/* ---------------------------------------------------------------- writing */
static bool write_file(const char* path, const void* data, size_t n) {
    char temp[PATH_MAX + 16]; snprintf(temp, sizeof(temp), "%s.%d.tmp", path, (int)getpid());
    int fd = open(temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644); if (fd < 0) return false;
    const unsigned char* p = data; size_t left = n; bool ok = true;
    while (left) { ssize_t w = write(fd, p, left); if (w <= 0) { ok = false; break; } p += w; left -= (size_t)w; }
    if (ok && fsync(fd)) ok = false; if (close(fd)) ok = false;
    if (!ok || rename(temp, path)) { unlink(temp); return false; }
    return true;
}
static unsigned char* rgb_rows(const struct aurora_image* im, bool filter_byte, size_t* size) {   /* RGB, optional PNG filter 0 byte per row */
    size_t row = (size_t)im->w * 3 + (filter_byte ? 1 : 0); unsigned char* raw = malloc(row * im->h); if (!raw) return NULL;
    for (int y = 0; y < im->h; y++) {
        unsigned char* r = raw + row * y; if (filter_byte) *r++ = 0;
        for (int x = 0; x < im->w; x++) {   /* transparent pixels over white */
            uint32_t p = im->px[(size_t)y * im->w + x]; unsigned a = im->alpha ? p >> 24 : 255;
            for (int c = 2; c >= 0; c--) { unsigned v = (p >> (c * 8)) & 255; *r++ = (unsigned char)((v * a + 255 * (255 - a)) / 255); }
        }
    }
    *size = row * im->h; return raw;
}
static void be32(unsigned char* p, uint32_t v) { p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v; }
bool aurora_image_save_png(const struct aurora_image* im, const char* path) {
    size_t raw_size; unsigned char* raw = rgb_rows(im, true, &raw_size); if (!raw) return false;
    uLongf zsize = compressBound(raw_size); unsigned char* out = malloc(zsize + 8 + 25 + 12 + 12); if (!out) { free(raw); return false; }
    unsigned char* z = out + 8 + 25 + 8; if (compress2(z, &zsize, raw, raw_size, 6) != Z_OK) { free(raw); free(out); return false; } free(raw);
    memcpy(out, "\x89PNG\r\n\x1a\n", 8); unsigned char* ih = out + 8; be32(ih, 13); memcpy(ih + 4, "IHDR", 4); be32(ih + 8, (uint32_t)im->w); be32(ih + 12, (uint32_t)im->h);
    ih[16] = 8; ih[17] = 2; ih[18] = ih[19] = ih[20] = 0; be32(ih + 21, (uint32_t)crc32(0, ih + 4, 17));
    unsigned char* id = out + 33; be32(id, (uint32_t)zsize); memcpy(id + 4, "IDAT", 4); be32(z + zsize, (uint32_t)crc32(0, id + 4, (uInt)zsize + 4));
    unsigned char* end = z + zsize + 4; be32(end, 0); memcpy(end + 4, "IEND", 4); be32(end + 8, (uint32_t)crc32(0, end + 4, 4));
    bool ok = write_file(path, out, (size_t)(end + 12 - out)); free(out); return ok;
}
bool aurora_image_save_pdf(const struct aurora_image* im, const char* path) {
    size_t raw_size; unsigned char* raw = rgb_rows(im, false, &raw_size); if (!raw) return false;
    uLongf zsize = compressBound(raw_size); unsigned char* z = malloc(zsize); if (!z || compress2(z, &zsize, raw, raw_size, 6) != Z_OK) { free(raw); free(z); return false; } free(raw);
    char head[1024]; size_t offsets[6]; size_t cap = zsize + 4096, n = 0; unsigned char* pdf = malloc(cap); if (!pdf) { free(z); return false; }
#define EMIT(...) do { int k = snprintf(head, sizeof(head), __VA_ARGS__); memcpy(pdf + n, head, (size_t)k); n += (size_t)k; } while (0)
    EMIT("%%PDF-1.4\n%%\xe2\xe3\xcf\xd3\n");
    offsets[1] = n; EMIT("1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    offsets[2] = n; EMIT("2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    offsets[3] = n; EMIT("3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << /XObject << /Im0 4 0 R >> >> /Contents 5 0 R >>\nendobj\n", im->w, im->h);
    offsets[4] = n; EMIT("4 0 obj\n<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode /Length %lu >>\nstream\n", im->w, im->h, (unsigned long)zsize);
    memcpy(pdf + n, z, zsize); n += zsize; free(z); EMIT("\nendstream\nendobj\n");
    char content[128]; int cl = snprintf(content, sizeof(content), "q %d 0 0 %d 0 0 cm /Im0 Do Q", im->w, im->h);
    offsets[5] = n; EMIT("5 0 obj\n<< /Length %d >>\nstream\n%s\nendstream\nendobj\n", cl, content);
    size_t xref = n; EMIT("xref\n0 6\n0000000000 65535 f \n");
    for (int i = 1; i <= 5; i++) EMIT("%010zu 00000 n \n", offsets[i]);
    EMIT("trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", xref);
#undef EMIT
    bool ok = write_file(path, pdf, n); free(pdf); return ok;
}

/* ---------------------------------------------------------------- PDF through poppler */
bool aurora_image_is_pdf(const char* path) {
    char head[5]; int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY); if (fd < 0) return false;
    bool pdf = read(fd, head, 5) == 5 && !memcmp(head, "%PDF-", 5); close(fd); return pdf;
}
bool aurora_pdf_available(void) { return !access("/usr/bin/pdftoppm", X_OK) && !access("/usr/bin/pdfinfo", X_OK); }
/* Run argv (stdout into out, at most size-1 bytes), killed after timeout_ms: the exit status, -1 failure/timeout. */
static int run(char* const argv[], char* out, size_t size, int timeout_ms) {
    int p[2]; if (pipe2(p, O_CLOEXEC)) return -1;
    pid_t pid = fork(); if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (!pid) {
        int null = open("/dev/null", O_RDWR); if (null >= 0) { dup2(null, 0); dup2(null, 2); }
        dup2(p[1], 1); execv(argv[0], argv); _exit(127);
    }
    close(p[1]); size_t used = 0; struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0); bool open_pipe = true; int status = -1;
    for (;;) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now); long ms = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
        if (ms > timeout_ms) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); close(p[0]); return -1; }
        if (open_pipe) {
            struct pollfd f = {p[0], POLLIN, 0};
            if (poll(&f, 1, 100) > 0) { char scratch[4096]; ssize_t n = read(p[0], used + 1 < size ? out + used : scratch, used + 1 < size ? size - 1 - used : sizeof(scratch));
                if (n <= 0) open_pipe = false; else if (used + 1 < size) used += (size_t)n; }
        } else { struct timespec d = {0, 20000000}; nanosleep(&d, NULL); }
        pid_t r = waitpid(pid, &status, WNOHANG); if (r == pid) { if (open_pipe) { ssize_t n; while (used + 1 < size && (n = read(p[0], out + used, size - 1 - used)) > 0) used += (size_t)n; } break; }
    }
    close(p[0]); if (size) out[used < size ? used : size - 1] = 0;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
bool aurora_pdf_info(const char* path, int* pages, double* width_pt, double* height_pt, char* why, size_t why_size) {
    if (!aurora_pdf_available()) { snprintf(why, why_size, "PDF needs poppler (media_install.py --groups documents)"); return false; }
    char out[8192]; char* argv[] = {"/usr/bin/pdfinfo", (char*)path, NULL};
    int status = run(argv, out, sizeof(out), 20000);
    if (status != 0) { if (status < 0) snprintf(why, why_size, "pdfinfo did not finish"); else snprintf(why, why_size, "not a readable PDF (pdfinfo status %d)", status); return false; }
    *pages = 0; *width_pt = 612; *height_pt = 792;
    for (char* line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
        if (!strncmp(line, "Pages:", 6)) *pages = atoi(line + 6);
        else if (!strncmp(line, "Page size:", 10)) { double w, h; if (sscanf(line + 10, " %lf x %lf", &w, &h) == 2 && w > 0 && h > 0) { *width_pt = w; *height_pt = h; } }
    }
    if (*pages <= 0) { snprintf(why, why_size, "the PDF has no pages"); return false; }
    return true;
}
bool aurora_pdf_render(const char* path, int page, int dpi, struct aurora_image* out, char* why, size_t why_size) {
    memset(out, 0, sizeof(*out)); if (!aurora_pdf_available()) { snprintf(why, why_size, "PDF needs poppler"); return false; }
    const char* base = getenv("XDG_RUNTIME_DIR"); char dir[PATH_MAX]; snprintf(dir, sizeof(dir), "%s/aurora-preview-XXXXXX", base && base[0] == '/' ? base : "/tmp");
    if (!mkdtemp(dir)) { snprintf(dir, sizeof(dir), "/tmp/aurora-preview-XXXXXX"); if (!mkdtemp(dir)) { snprintf(why, why_size, "no temporary folder: %s", strerror(errno)); return false; } }
    char prefix[PATH_MAX + 8], png[PATH_MAX + 16], pg[16], res[16]; snprintf(prefix, sizeof(prefix), "%s/page", dir); snprintf(png, sizeof(png), "%s.png", prefix);
    snprintf(pg, sizeof(pg), "%d", page); snprintf(res, sizeof(res), "%d", dpi);
    char* argv[] = {"/usr/bin/pdftoppm", "-png", "-singlefile", "-f", pg, "-l", pg, "-r", res, (char*)path, prefix, NULL};
    char scratch[16]; int status = run(argv, scratch, sizeof(scratch), 30000);
    bool ok = status == 0 && aurora_image_load(png, out, why, why_size);
    if (status < 0) snprintf(why, why_size, "the page took too long to render"); else if (status) snprintf(why, why_size, "pdftoppm could not render page %d (status %d)", page, status);
    unlink(png); rmdir(dir);
    if (ok) snprintf(out->format, sizeof(out->format), "PDF");
    return ok;
}
