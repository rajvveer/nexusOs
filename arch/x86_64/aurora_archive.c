/* Archives: aurora_archive.h. zlib is linked; liblzma and libzstd are loaded when an xz/zstd archive needs them. */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include <lzma.h>
#include <zstd.h>
#include "aurora_archive.h"

/* ---------------------------------------------------------------- optional libraries */
static struct {
    bool tried, ok;
    __typeof__(lzma_easy_encoder)* easy_encoder; __typeof__(lzma_stream_decoder)* stream_decoder;
    __typeof__(lzma_code)* code; __typeof__(lzma_end)* end;
} xz;
static struct {
    bool tried, ok;
    __typeof__(ZSTD_createCStream)* create_c; __typeof__(ZSTD_freeCStream)* free_c; __typeof__(ZSTD_initCStream)* init_c;
    __typeof__(ZSTD_compressStream2)* compress; __typeof__(ZSTD_createDStream)* create_d; __typeof__(ZSTD_freeDStream)* free_d;
    __typeof__(ZSTD_initDStream)* init_d; __typeof__(ZSTD_decompressStream)* decompress; __typeof__(ZSTD_isError)* is_error;
} zs;
static bool xz_load(void) {
    if (xz.tried) return xz.ok; xz.tried = true;
    void* h = dlopen("liblzma.so.5", RTLD_NOW | RTLD_LOCAL); if (!h) return false;
    xz.easy_encoder = (__typeof__(xz.easy_encoder))dlsym(h, "lzma_easy_encoder"); xz.stream_decoder = (__typeof__(xz.stream_decoder))dlsym(h, "lzma_stream_decoder");
    xz.code = (__typeof__(xz.code))dlsym(h, "lzma_code"); xz.end = (__typeof__(xz.end))dlsym(h, "lzma_end");
    return xz.ok = xz.easy_encoder && xz.stream_decoder && xz.code && xz.end;
}
static bool zs_load(void) {
    if (zs.tried) return zs.ok; zs.tried = true;
    void* h = dlopen("libzstd.so.1", RTLD_NOW | RTLD_LOCAL); if (!h) return false;
#define ZS(f, n) zs.f = (__typeof__(zs.f))dlsym(h, n)
    ZS(create_c, "ZSTD_createCStream"); ZS(free_c, "ZSTD_freeCStream"); ZS(init_c, "ZSTD_initCStream"); ZS(compress, "ZSTD_compressStream2");
    ZS(create_d, "ZSTD_createDStream"); ZS(free_d, "ZSTD_freeDStream"); ZS(init_d, "ZSTD_initDStream"); ZS(decompress, "ZSTD_decompressStream");
    ZS(is_error, "ZSTD_isError");
#undef ZS
    return zs.ok = zs.create_c && zs.free_c && zs.init_c && zs.compress && zs.create_d && zs.free_d && zs.init_d && zs.decompress && zs.is_error;
}

/* ---------------------------------------------------------------- compressed streams */
enum { Z_RAW, Z_GZ, Z_XZ, Z_ZST };
struct zio {
    int fd, kind; bool writing, eof, done, failed;
    z_stream z; lzma_stream x; ZSTD_CStream* zc; ZSTD_DStream* zd;
    unsigned char in[65536]; size_t in_len, in_pos; unsigned char out[65536];
};
static bool write_all(int fd, const void* data, size_t n) {
    const unsigned char* p = data;
    while (n) { ssize_t w = write(fd, p, n); if (w < 0 && errno == EINTR) continue; if (w <= 0) return false; p += w; n -= (size_t)w; }
    return true;
}
static struct zio* zio_open(int fd, int kind, bool writing) {
    struct zio* io = calloc(1, sizeof(*io)); if (!io) return NULL;
    io->fd = fd; io->kind = kind; io->writing = writing; bool ok = true;
    if (kind == Z_GZ) ok = (writing ? deflateInit2(&io->z, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) : inflateInit2(&io->z, 15 + 32)) == Z_OK;
    else if (kind == Z_XZ) { lzma_stream init = LZMA_STREAM_INIT; io->x = init;
        ok = xz_load() && (writing ? xz.easy_encoder(&io->x, 6, LZMA_CHECK_CRC64) : xz.stream_decoder(&io->x, UINT64_MAX, LZMA_CONCATENATED)) == LZMA_OK; }
    else if (kind == Z_ZST) {
        ok = zs_load();
        if (ok && writing) { io->zc = zs.create_c(); ok = io->zc && !zs.is_error(zs.init_c(io->zc, 6)); }
        else if (ok) { io->zd = zs.create_d(); ok = io->zd && !zs.is_error(zs.init_d(io->zd)); }
    }
    if (!ok) { if (io->zc) zs.free_c(io->zc); if (io->zd) zs.free_d(io->zd); free(io); return NULL; }
    return io;
}
static bool fill(struct zio* io) {   /* more compressed input; false at end of file */
    if (io->in_pos < io->in_len) return true;
    if (io->eof) return false;
    ssize_t n; do n = read(io->fd, io->in, sizeof(io->in)); while (n < 0 && errno == EINTR);
    if (n < 0) { io->failed = true; io->eof = true; return false; }
    if (!n) { io->eof = true; return false; }
    io->in_len = (size_t)n; io->in_pos = 0; return true;
}
static ssize_t zio_read(struct zio* io, void* buffer, size_t size) {
    if (!size || io->done) return 0;
    if (io->kind == Z_RAW) { ssize_t n; do n = read(io->fd, buffer, size); while (n < 0 && errno == EINTR); return n; }
    for (;;) {
        bool more = fill(io);
        if (io->failed) return -1;
        if (io->kind == Z_GZ) {
            io->z.next_in = io->in + io->in_pos; io->z.avail_in = (uInt)(io->in_len - io->in_pos);
            io->z.next_out = buffer; io->z.avail_out = (uInt)size;
            int r = inflate(&io->z, Z_NO_FLUSH); size_t made = size - io->z.avail_out;
            io->in_pos = io->in_len - io->z.avail_in;
            if (r == Z_STREAM_END) { if (fill(io)) inflateReset(&io->z); else io->done = true; if (made) return (ssize_t)made; if (io->done) return 0; continue; }
            if (r != Z_OK && r != Z_BUF_ERROR) { errno = EBADMSG; return -1; }
            if (made) return (ssize_t)made;
            if (!more) { errno = EBADMSG; return -1; }   /* truncated */
        } else if (io->kind == Z_XZ) {
            io->x.next_in = io->in + io->in_pos; io->x.avail_in = io->in_len - io->in_pos; io->x.next_out = buffer; io->x.avail_out = size;
            lzma_ret r = xz.code(&io->x, more ? LZMA_RUN : LZMA_FINISH); size_t made = size - io->x.avail_out;
            io->in_pos = io->in_len - io->x.avail_in;
            if (r == LZMA_STREAM_END) { io->done = true; return (ssize_t)made; }
            if (r != LZMA_OK && r != LZMA_BUF_ERROR) { errno = EBADMSG; return -1; }
            if (made) return (ssize_t)made;
            if (!more) { errno = EBADMSG; return -1; }
        } else {
            ZSTD_inBuffer in = {io->in + io->in_pos, io->in_len - io->in_pos, 0}; ZSTD_outBuffer out = {buffer, size, 0};
            size_t r = zs.decompress(io->zd, &out, &in); io->in_pos += in.pos;
            if (zs.is_error(r)) { errno = EBADMSG; return -1; }
            if (out.pos) return (ssize_t)out.pos;
            if (!more) { if (r == 0) { io->done = true; return 0; } errno = EBADMSG; return -1; }
        }
    }
}
static bool zio_write(struct zio* io, const void* data, size_t n, bool finish) {
    if (io->kind == Z_RAW) return write_all(io->fd, data, n);
    if (io->kind == Z_GZ) {
        io->z.next_in = (Bytef*)data; io->z.avail_in = (uInt)n;
        for (;;) {
            io->z.next_out = io->out; io->z.avail_out = sizeof(io->out);
            int r = deflate(&io->z, finish ? Z_FINISH : Z_NO_FLUSH);
            if (r == Z_STREAM_ERROR) return false;
            if (!write_all(io->fd, io->out, sizeof(io->out) - io->z.avail_out)) return false;
            if (finish ? r == Z_STREAM_END : io->z.avail_in == 0 && io->z.avail_out) return true;
        }
    }
    if (io->kind == Z_XZ) {
        io->x.next_in = data; io->x.avail_in = n;
        for (;;) {
            io->x.next_out = io->out; io->x.avail_out = sizeof(io->out);
            lzma_ret r = xz.code(&io->x, finish ? LZMA_FINISH : LZMA_RUN);
            if (r != LZMA_OK && r != LZMA_STREAM_END) return false;
            if (!write_all(io->fd, io->out, sizeof(io->out) - io->x.avail_out)) return false;
            if (finish ? r == LZMA_STREAM_END : io->x.avail_in == 0 && io->x.avail_out) return true;
        }
    }
    ZSTD_inBuffer in = {data, n, 0};
    for (;;) {
        ZSTD_outBuffer out = {io->out, sizeof(io->out), 0};
        size_t r = zs.compress(io->zc, &out, &in, finish ? ZSTD_e_end : ZSTD_e_continue);
        if (zs.is_error(r)) return false;
        if (!write_all(io->fd, io->out, out.pos)) return false;
        if (finish ? r == 0 : in.pos == in.size && out.pos < out.size) return true;
    }
}
static void zio_free(struct zio* io) {
    if (!io) return;
    if (io->kind == Z_GZ) { if (io->writing) deflateEnd(&io->z); else inflateEnd(&io->z); }
    if (io->kind == Z_XZ) xz.end(&io->x);
    if (io->zc) zs.free_c(io->zc); if (io->zd) zs.free_d(io->zd);
    free(io);
}
static bool zio_exact(struct zio* io, void* buffer, size_t n) {   /* n bytes or false */
    unsigned char* p = buffer;
    while (n) { ssize_t r = zio_read(io, p, n); if (r <= 0) return false; p += r; n -= (size_t)r; }
    return true;
}

/* ---------------------------------------------------------------- kinds */
static bool ends(const char* s, const char* suffix) { size_t a = strlen(s), b = strlen(suffix); return a > b && !strcasecmp(s + a - b, suffix); }
enum aurora_archive_kind aurora_archive_kind_for_name(const char* name) {
    if (ends(name, ".tar.gz") || ends(name, ".tgz")) return AURORA_AR_TGZ;
    if (ends(name, ".tar.xz") || ends(name, ".txz")) return AURORA_AR_TXZ;
    if (ends(name, ".tar.zst") || ends(name, ".tzst")) return AURORA_AR_TZST;
    if (ends(name, ".tar")) return AURORA_AR_TAR;
    if (ends(name, ".zip")) return AURORA_AR_ZIP;
    if (ends(name, ".gz")) return AURORA_AR_GZ;
    if (ends(name, ".xz")) return AURORA_AR_XZ;
    if (ends(name, ".zst")) return AURORA_AR_ZST;
    return AURORA_AR_NONE;
}
static int stream_of(enum aurora_archive_kind k) {
    return k == AURORA_AR_TGZ || k == AURORA_AR_GZ ? Z_GZ : k == AURORA_AR_TXZ || k == AURORA_AR_XZ ? Z_XZ : k == AURORA_AR_TZST || k == AURORA_AR_ZST ? Z_ZST : Z_RAW;
}
bool aurora_archive_can(enum aurora_archive_kind kind) {
    int s = stream_of(kind); return kind != AURORA_AR_NONE && (s != Z_XZ || xz_load()) && (s != Z_ZST || zs_load());
}
static bool tar_inside(const char* path, int stream) {   /* a compressed file whose content is a tar archive */
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return false;
    struct zio* io = zio_open(fd, stream, false); unsigned char block[512]; bool tar = false;
    if (io) { tar = zio_exact(io, block, sizeof(block)) && !memcmp(block + 257, "ustar", 5); zio_free(io); }
    close(fd); return tar;
}
enum aurora_archive_kind aurora_archive_kind(const char* path) {
    enum aurora_archive_kind k = aurora_archive_kind_for_name(path);
    unsigned char head[512]; int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY); if (fd < 0) return AURORA_AR_NONE;
    ssize_t n = read(fd, head, sizeof(head)); close(fd); if (n < 0) return AURORA_AR_NONE;
    enum aurora_archive_kind magic = AURORA_AR_NONE;
    if (n >= 4 && (!memcmp(head, "PK\3\4", 4) || !memcmp(head, "PK\5\6", 4))) magic = AURORA_AR_ZIP;
    else if (n >= 2 && head[0] == 0x1f && head[1] == 0x8b) magic = AURORA_AR_GZ;
    else if (n >= 6 && !memcmp(head, "\xfd" "7zXZ\0", 6)) magic = AURORA_AR_XZ;
    else if (n >= 4 && !memcmp(head, "\x28\xb5\x2f\xfd", 4)) magic = AURORA_AR_ZST;
    else if (n == 512 && !memcmp(head + 257, "ustar", 5)) magic = AURORA_AR_TAR;
    if (magic == AURORA_AR_NONE) return AURORA_AR_NONE;   /* the name alone is not enough */
    if (magic == AURORA_AR_ZIP || magic == AURORA_AR_TAR) return magic;
    if (stream_of(k) == stream_of(magic) && k != magic) return k;   /* .tgz etc. */
    if (aurora_archive_can(magic) && tar_inside(path, stream_of(magic)))
        return magic == AURORA_AR_GZ ? AURORA_AR_TGZ : magic == AURORA_AR_XZ ? AURORA_AR_TXZ : AURORA_AR_TZST;
    return magic;
}

/* ---------------------------------------------------------------- safe extraction */
struct sink { int root; struct aurora_archive_result* r; unsigned long long limit, written; unsigned long entries; bool stop; };
static void refuse(struct sink* s, const char* name, const char* why) {
    s->r->refused++; if (!s->r->note[0]) snprintf(s->r->note, sizeof(s->r->note), "refused %.120s: %s", name, why);
    printf("[64] AURORA ARCHIVE REFUSED name=%.200s why=%s\n", name, why); fflush(stdout);
}
/* name -> normalized components; false for ".." or nothing left. Leading "/" and "./" are dropped. */
static bool normalize(const char* name, char* out, size_t size, int* depth) {
    size_t used = 0; int d = 0; const char* p = name;
    while (*p) {
        while (*p == '/') p++; if (!*p) break;
        const char* e = strchr(p, '/'); size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == 1 && p[0] == '.') { p += n; continue; }
        if (n == 2 && p[0] == '.' && p[1] == '.') return false;
        if (used + n + 2 > size) return false;
        if (used) out[used++] = '/';
        memcpy(out + used, p, n); used += n; d++; p += n;
    }
    out[used] = 0; if (depth) *depth = d; return used > 0;
}
/* The directory holding the last component (created as needed, links never followed): its fd, or -1. */
static int parent_of(struct sink* s, char* path, const char** leaf) {
    int fd = dup(s->root); if (fd < 0) return -1;
    char* p = path;
    for (;;) {
        char* slash = strchr(p, '/');
        if (!slash) { *leaf = p; return fd; }
        *slash = 0;
        int next = openat(fd, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOENT && !mkdirat(fd, p, 0755)) { s->r->dirs++; next = openat(fd, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); }
        int e = errno; *slash = '/'; close(fd);
        if (next < 0) { errno = e; return -1; }
        fd = next; p = slash + 1;
    }
}
static bool budget(struct sink* s, unsigned long long more) {
    if (s->written + more > s->limit) { s->stop = true; snprintf(s->r->note, sizeof(s->r->note), "stopped: the extracted data would exceed %llu MiB", s->limit >> 20); return false; }
    return true;
}
static bool next_entry(struct sink* s) {
    if (++s->entries > AURORA_ARCHIVE_MAX_ENTRIES) { s->stop = true; snprintf(s->r->note, sizeof(s->r->note), "stopped: more than %d entries", AURORA_ARCHIVE_MAX_ENTRIES); return false; }
    return true;
}
static int create_file(struct sink* s, const char* name, mode_t mode, int* parent_out, char* leaf_copy, size_t leaf_size) {
    char path[PATH_MAX]; const char* leaf;
    if (!normalize(name, path, sizeof(path), NULL)) { refuse(s, name, "outside the destination"); return -1; }
    int parent = parent_of(s, path, &leaf); if (parent < 0) { refuse(s, name, errno == ELOOP || errno == ENOTDIR ? "a link or file is in the way" : strerror(errno)); return -1; }
    mode &= 0777; if (!mode) mode = 0644;
    int fd = openat(parent, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode | 0200);
    if (fd < 0 && errno == EEXIST) {   /* the same name twice (tar keeps the last), or a link: replace a non-directory */
        struct stat st; if (!fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW) && !S_ISDIR(st.st_mode) && !unlinkat(parent, leaf, 0))
            fd = openat(parent, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode | 0200);
    }
    if (fd < 0) { refuse(s, name, strerror(errno)); close(parent); return -1; }
    if (parent_out) { *parent_out = parent; snprintf(leaf_copy, leaf_size, "%s", leaf); } else close(parent);
    return fd;
}
static void make_dir(struct sink* s, const char* name) {
    char path[PATH_MAX]; const char* leaf;
    if (!normalize(name, path, sizeof(path), NULL)) { if (strcmp(name, "./") && strcmp(name, ".")) refuse(s, name, "outside the destination"); return; }
    size_t n = strlen(path); if (n + 3 > sizeof(path)) return;
    strcat(path, "/x");   /* parent_of creates every component before the leaf */
    int parent = parent_of(s, path, &leaf); if (parent < 0) { refuse(s, name, "a link or file is in the way"); return; }
    close(parent);
}
static void make_link(struct sink* s, const char* name, const char* target) {
    char path[PATH_MAX], clean[PATH_MAX]; const char* leaf; int depth;
    if (!normalize(name, path, sizeof(path), &depth)) { refuse(s, name, "outside the destination"); return; }
    if (!target[0] || target[0] == '/') { refuse(s, name, "absolute link"); return; }
    int level = depth - 1;   /* the link's folder below the destination */
    for (const char* p = target; *p;) {
        while (*p == '/') p++; if (!*p) break;
        const char* e = strchr(p, '/'); size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == 2 && p[0] == '.' && p[1] == '.') { if (--level < 0) { refuse(s, name, "link leaves the destination"); return; } }
        else if (!(n == 1 && p[0] == '.')) level++;
        p += n;
    }
    (void)clean;
    int parent = parent_of(s, path, &leaf); if (parent < 0) { refuse(s, name, "a link or file is in the way"); return; }
    if (symlinkat(target, parent, leaf) && errno == EEXIST) {
        struct stat st; if (!fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW) && !S_ISDIR(st.st_mode) && !unlinkat(parent, leaf, 0)) { if (symlinkat(target, parent, leaf)) refuse(s, name, strerror(errno)); else s->r->links++; }
        else refuse(s, name, "exists");
    } else s->r->links++;
    close(parent);
}
static void finish_file(int fd, int parent, const char* leaf, long long mtime, mode_t mode) {
    if (mtime > 0) { struct timespec t[2] = {{mtime, 0}, {mtime, 0}}; futimens(fd, t); }
    fchmod(fd, mode & 0777 ? mode & 0777 : 0644); close(fd); (void)parent; (void)leaf;
}
static unsigned long long free_bytes(int fd) { struct statvfs v; if (fstatvfs(fd, &v)) return AURORA_ARCHIVE_MAX_BYTES; return (unsigned long long)v.f_bavail * v.f_frsize; }

/* ---------------------------------------------------------------- tar */
static unsigned long long octal(const unsigned char* p, size_t n) {
    if (p[0] & 0x80) { unsigned long long v = p[0] & 0x3f; for (size_t i = 1; i < n; i++) { if (v >> 55) return ULLONG_MAX; v = v << 8 | p[i]; } return v; }   /* base-256 */
    unsigned long long v = 0; size_t i = 0; while (i < n && (p[i] == ' ' || p[i] == 0)) i++;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; i++) { if (v >> 60) return ULLONG_MAX; v = v * 8 + (unsigned)(p[i] - '0'); }
    return v;
}
static bool checksum_ok(const unsigned char* h) {
    unsigned long long want = octal(h + 148, 8); unsigned long sum = 0; long ssum = 0;
    for (int i = 0; i < 512; i++) { unsigned char c = i >= 148 && i < 156 ? ' ' : h[i]; sum += c; ssum += (signed char)c; }
    return want == sum || (long long)want == ssum;
}
static bool skip(struct zio* io, unsigned long long n) {
    unsigned char buffer[16384];
    while (n) { size_t k = n < sizeof(buffer) ? (size_t)n : sizeof(buffer); if (!zio_exact(io, buffer, k)) return false; n -= k; }
    return true;
}
static void pax_value(const char* data, size_t n, const char* key, char* out, size_t size) {   /* "LEN key=value\n" records */
    size_t i = 0, klen = strlen(key);
    while (i < n) {
        size_t len = 0, j = i; while (j < n && data[j] >= '0' && data[j] <= '9') { len = len * 10 + (size_t)(data[j] - '0'); j++; if (len > n) return; }
        if (!len || i + len > n || j >= n || data[j] != ' ') return;
        const char* rec = data + j + 1; size_t rl = i + len - (j + 1);
        if (rl > klen + 1 && !memcmp(rec, key, klen) && rec[klen] == '=') { size_t vl = rl - klen - 2; if (vl < size) { memcpy(out, rec + klen + 1, vl); out[vl] = 0; } }
        i += len;
    }
}
static bool tar_walk(struct zio* io, struct sink* s, aurora_archive_entry_fn list, void* data) {
    unsigned char h[512]; char longname[PATH_MAX] = "", longlink[PATH_MAX] = "", paxname[PATH_MAX] = "", paxlink[PATH_MAX] = "";
    int zeros = 0; bool any = false;
    while (!s->stop) {
        errno = 0;
        if (!zio_exact(io, h, sizeof(h))) {
            if (!any) { snprintf(s->r->note, sizeof(s->r->note), "not a tar archive (or damaged)"); return false; }
            if (errno == EBADMSG || io->failed) { snprintf(s->r->note, sizeof(s->r->note), "the archive is truncated or damaged"); return false; }
            return true;   /* no end-of-archive blocks: some writers stop at the last entry */
        }
        bool empty = true; for (int i = 0; i < 512; i++) if (h[i]) { empty = false; break; }
        if (empty) { if (++zeros == 2) return true; continue; }
        zeros = 0;
        if (!checksum_ok(h)) { snprintf(s->r->note, sizeof(s->r->note), "damaged tar header"); return any; }
        any = true;
        unsigned long long size = octal(h + 124, 12); if (size == ULLONG_MAX) { snprintf(s->r->note, sizeof(s->r->note), "damaged tar size"); return false; }
        unsigned long long padded = (size + 511) & ~511ULL; char type = (char)h[156];
        if (type == 'L' || type == 'K' || type == 'x') {   /* GNU long name/link, pax extended header: for the next entry */
            if (size > 65536) { if (!skip(io, padded)) return false; continue; }
            char* buf = malloc((size_t)padded + 1); if (!buf || !zio_exact(io, buf, (size_t)padded)) { free(buf); return false; }
            buf[size] = 0;
            if (type == 'L') snprintf(longname, sizeof(longname), "%s", buf); else if (type == 'K') snprintf(longlink, sizeof(longlink), "%s", buf);
            else { pax_value(buf, (size_t)size, "path", paxname, sizeof(paxname)); pax_value(buf, (size_t)size, "linkpath", paxlink, sizeof(paxlink)); }
            free(buf); continue;
        }
        char name[PATH_MAX], link[PATH_MAX];
        if (paxname[0]) snprintf(name, sizeof(name), "%s", paxname);
        else if (longname[0]) snprintf(name, sizeof(name), "%s", longname);
        else if (h[345] && !memcmp(h + 257, "ustar", 5)) snprintf(name, sizeof(name), "%.155s/%.100s", (const char*)h + 345, (const char*)h);
        else snprintf(name, sizeof(name), "%.100s", (const char*)h);
        if (paxlink[0]) snprintf(link, sizeof(link), "%s", paxlink); else if (longlink[0]) snprintf(link, sizeof(link), "%s", longlink);
        else snprintf(link, sizeof(link), "%.100s", (const char*)h + 157);
        longname[0] = longlink[0] = paxname[0] = paxlink[0] = 0;
        mode_t mode = (mode_t)(octal(h + 100, 8) & 07777); long long mtime = (long long)octal(h + 136, 12);
        if (!next_entry(s)) return true;
        if (list) { if (type == 'g' || type == 'V') { if (!skip(io, padded)) return false; continue; }
            list(data, name, size, type == '5'); if (type != '5' && !skip(io, padded)) return false; continue; }
        if (type == '0' || type == '\0' || type == '7') {
            if (!budget(s, size)) return true;
            int parent = -1; char leaf[NAME_MAX + 1];
            int fd = create_file(s, name, mode, &parent, leaf, sizeof(leaf));
            unsigned char buffer[65536]; unsigned long long left = size; bool ok = true;
            while (left) {
                size_t k = left < sizeof(buffer) ? (size_t)left : sizeof(buffer);
                if (!zio_exact(io, buffer, k)) { ok = false; break; }
                if (fd >= 0 && !write_all(fd, buffer, k)) { refuse(s, name, strerror(errno)); close(fd); fd = -1; if (parent >= 0) { unlinkat(parent, leaf, 0); } }
                left -= k;
            }
            if (fd >= 0) { if (ok) { finish_file(fd, parent, leaf, mtime, mode); s->r->files++; s->r->bytes += size; s->written += size; } else { close(fd); unlinkat(parent, leaf, 0); } }
            if (parent >= 0) close(parent);
            if (!ok) { snprintf(s->r->note, sizeof(s->r->note), "the archive ends inside %.150s", name); return false; }
            if (!skip(io, padded - size)) return false;
        } else if (type == '5') { make_dir(s, name); if (!skip(io, padded)) return false; }
        else if (type == '2') { make_link(s, name, link); if (!skip(io, padded)) return false; }
        else { if (type != 'g' && type != 'V') refuse(s, name, type == '1' ? "hard link" : "device or special file"); if (!skip(io, padded)) return false; }
    }
    return true;
}

/* ---------------------------------------------------------------- zip */
static uint16_t le16(const unsigned char* p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const unsigned char* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const unsigned char* p) { return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32; }
static bool read_at(int fd, void* buffer, size_t n, uint64_t offset) {
    unsigned char* p = buffer;
    while (n) { ssize_t r = pread(fd, p, n, (off_t)offset); if (r < 0 && errno == EINTR) continue; if (r <= 0) return false; p += r; n -= (size_t)r; offset += (uint64_t)r; }
    return true;
}
static time_t dos_time(uint16_t t, uint16_t d) {
    struct tm tm = {.tm_sec = (t & 31) * 2, .tm_min = (t >> 5) & 63, .tm_hour = t >> 11, .tm_mday = d & 31, .tm_mon = ((d >> 5) & 15) - 1, .tm_year = (d >> 9) + 80, .tm_isdst = -1};
    return mktime(&tm);
}
static bool zip_walk(int zfd, struct sink* s, aurora_archive_entry_fn list, void* data) {
    struct stat st; if (fstat(zfd, &st) || st.st_size < 22) { snprintf(s->r->note, sizeof(s->r->note), "not a zip archive"); return false; }
    uint64_t size = (uint64_t)st.st_size, tail_len = size < 65557 ? size : 65557; unsigned char* tail = malloc((size_t)tail_len);
    if (!tail || !read_at(zfd, tail, (size_t)tail_len, size - tail_len)) { free(tail); return false; }
    long eocd = -1; for (long i = (long)tail_len - 22; i >= 0; i--) if (!memcmp(tail + i, "PK\5\6", 4)) { eocd = i; break; }
    if (eocd < 0) { free(tail); snprintf(s->r->note, sizeof(s->r->note), "not a zip archive (no central directory)"); return false; }
    uint64_t eocd_at = size - tail_len + (uint64_t)eocd; uint64_t count = le16(tail + eocd + 10), cd_size = le32(tail + eocd + 12), cd_at = le32(tail + eocd + 16);
    if ((count == 0xffff || cd_at == 0xffffffff || cd_size == 0xffffffff) && eocd >= 20 && !memcmp(tail + eocd - 20, "PK\6\7", 4)) {   /* zip64 */
        uint64_t z64 = le64(tail + eocd - 20 + 8); unsigned char r[56];
        if (z64 + 56 <= eocd_at && read_at(zfd, r, 56, z64) && !memcmp(r, "PK\6\6", 4)) { count = le64(r + 32); cd_size = le64(r + 40); cd_at = le64(r + 48); eocd_at = z64; }
    }
    free(tail);
    if (cd_at > eocd_at || cd_size > eocd_at - cd_at || cd_size > (256u << 20)) { snprintf(s->r->note, sizeof(s->r->note), "damaged zip central directory"); return false; }
    unsigned char* cd = malloc((size_t)cd_size + 1); if (!cd || !read_at(zfd, cd, (size_t)cd_size, cd_at)) { free(cd); return false; }
    size_t at = 0; bool ok = true;
    for (uint64_t e = 0; e < count && !s->stop; e++) {
        if (at + 46 > cd_size || memcmp(cd + at, "PK\1\2", 4)) { snprintf(s->r->note, sizeof(s->r->note), "damaged zip entry %llu", (unsigned long long)e); ok = false; break; }
        const unsigned char* c = cd + at; uint16_t made = le16(c + 4), flags = le16(c + 8), method = le16(c + 10), mt = le16(c + 12), md = le16(c + 14);
        uint32_t crc = le32(c + 16); uint64_t csize = le32(c + 20), usize = le32(c + 24); uint16_t nlen = le16(c + 28), xlen = le16(c + 30), klen = le16(c + 32);
        uint32_t ext = le32(c + 38); uint64_t local = le32(c + 42);
        if (at + 46 + (size_t)nlen + xlen + klen > cd_size) { ok = false; break; }
        char name[PATH_MAX]; size_t nl = nlen < sizeof(name) - 1 ? nlen : sizeof(name) - 1; memcpy(name, c + 46, nl); name[nl] = 0;
        for (size_t x = 46 + (size_t)nlen; x + 4 <= 46 + (size_t)nlen + xlen;) {   /* zip64 extra: the 0xffffffff fields in order */
            uint16_t id = le16(c + x), len = le16(c + x + 2); const unsigned char* v = c + x + 4; size_t vl = len, k = 0;
            if (x + 4 + len > 46 + (size_t)nlen + xlen) break;
            if (id == 1) {
                if (usize == 0xffffffff && k + 8 <= vl) { usize = le64(v + k); k += 8; }
                if (csize == 0xffffffff && k + 8 <= vl) { csize = le64(v + k); k += 8; }
                if (local == 0xffffffff && k + 8 <= vl) { local = le64(v + k); k += 8; }
            }
            x += 4 + len;
        }
        at += 46 + (size_t)nlen + xlen + klen;
        if (memchr(c + 46, 0, nlen)) { refuse(s, "(name with NUL)", "bad name"); continue; }
        bool directory = nl && name[nl - 1] == '/'; mode_t mode = (made >> 8) == 3 ? (mode_t)(ext >> 16) : 0;
        if (!next_entry(s)) break;
        if (list) { list(data, name, usize, directory); continue; }
        if (directory || S_ISDIR(mode)) { make_dir(s, name); continue; }
        if (flags & 1) { refuse(s, name, "encrypted"); continue; }
        if (method != 0 && method != 8) { refuse(s, name, "compression method not supported"); continue; }
        unsigned char lh[30]; if (local + 30 > cd_at || !read_at(zfd, lh, 30, local) || memcmp(lh, "PK\3\4", 4)) { refuse(s, name, "damaged local header"); continue; }
        uint64_t start = local + 30 + le16(lh + 26) + le16(lh + 28);
        if (start > cd_at || csize > cd_at - start) { refuse(s, name, "data outside the archive"); continue; }
        if (method == 0 && csize != usize) { refuse(s, name, "size mismatch"); continue; }
        if (S_ISLNK(mode)) {
            if (usize >= PATH_MAX || csize > 65536) { refuse(s, name, "bad link"); continue; }
            char target[PATH_MAX]; unsigned char raw[65536];
            if (!read_at(zfd, raw, (size_t)csize, start)) { refuse(s, name, "truncated"); continue; }
            uLongf tl = sizeof(target) - 1;
            if (method == 0) { memcpy(target, raw, (size_t)csize); tl = (uLongf)csize; }
            else { z_stream z = {0}; if (inflateInit2(&z, -15) != Z_OK) continue; z.next_in = raw; z.avail_in = (uInt)csize; z.next_out = (Bytef*)target; z.avail_out = (uInt)tl;
                   int r = inflate(&z, Z_FINISH); tl = z.total_out; inflateEnd(&z); if (r != Z_STREAM_END) { refuse(s, name, "damaged"); continue; } }
            target[tl] = 0; if (tl != usize || memchr(target, 0, tl)) { refuse(s, name, "bad link"); continue; }
            make_link(s, name, target); continue;
        }
        if (!budget(s, usize)) break;
        int parent = -1; char leaf[NAME_MAX + 1]; int fd = create_file(s, name, mode, &parent, leaf, sizeof(leaf)); if (fd < 0) continue;
        unsigned char inbuf[65536], outbuf[65536]; uint64_t got = 0, read_pos = 0; uLong sum = crc32(0, NULL, 0); bool good = true;
        z_stream z = {0}; if (method == 8 && inflateInit2(&z, -15) != Z_OK) good = false;
        int r = Z_OK;
        while (good && (method == 0 ? got < usize : r != Z_STREAM_END)) {
            size_t k = csize - read_pos < sizeof(inbuf) ? (size_t)(csize - read_pos) : sizeof(inbuf);
            if (method == 0) {
                if (!k || !read_at(zfd, inbuf, k, start + read_pos)) { good = false; break; }
                read_pos += k; got += k; sum = crc32(sum, inbuf, (uInt)k); if (!write_all(fd, inbuf, k)) good = false; continue;
            }
            if (!z.avail_in) { if (!k) { good = false; break; } if (!read_at(zfd, inbuf, k, start + read_pos)) { good = false; break; } read_pos += k; z.next_in = inbuf; z.avail_in = (uInt)k; }
            z.next_out = outbuf; z.avail_out = sizeof(outbuf); r = inflate(&z, Z_NO_FLUSH);
            if (r != Z_OK && r != Z_STREAM_END) { good = false; break; }
            size_t made_now = sizeof(outbuf) - z.avail_out; got += made_now;
            if (got > usize) { good = false; break; }   /* more than the directory says: a zip bomb or damage */
            sum = crc32(sum, outbuf, (uInt)made_now); if (!write_all(fd, outbuf, made_now)) good = false;
        }
        if (method == 8) inflateEnd(&z);
        if (good && (got != usize || sum != crc)) good = false;
        if (!good) { close(fd); unlinkat(parent, leaf, 0); close(parent); refuse(s, name, "damaged (size or CRC-32)"); continue; }
        finish_file(fd, parent, leaf, (long long)dos_time(mt, md), mode ? mode : 0644); close(parent);
        s->r->files++; s->r->bytes += usize; s->written += usize;
    }
    free(cd);
    return ok || s->r->files || s->r->dirs;
}

/* ---------------------------------------------------------------- public: extract and list */
static bool run(const char* archive, const char* dest, aurora_archive_entry_fn list, void* data, struct aurora_archive_result* r) {
    memset(r, 0, sizeof(*r));
    enum aurora_archive_kind kind = aurora_archive_kind(archive);
    if (kind == AURORA_AR_NONE) { snprintf(r->note, sizeof(r->note), "not an archive Archive Utility knows"); return false; }
    if (!aurora_archive_can(kind)) { snprintf(r->note, sizeof(r->note), "%s is not installed", stream_of(kind) == Z_XZ ? "liblzma (xz)" : "libzstd (zstd)"); return false; }
    int afd = open(archive, O_RDONLY | O_CLOEXEC); if (afd < 0) { snprintf(r->note, sizeof(r->note), "%s", strerror(errno)); return false; }
    struct sink s = {.root = -1, .r = r};
    if (!list) {
        s.root = open(dest, O_RDONLY | O_DIRECTORY | O_CLOEXEC); if (s.root < 0) { snprintf(r->note, sizeof(r->note), "%s: %s", dest, strerror(errno)); close(afd); return false; }
        unsigned long long room = free_bytes(s.root); s.limit = room > (32ULL << 20) ? room - (32ULL << 20) : 0; if (s.limit > AURORA_ARCHIVE_MAX_BYTES) s.limit = AURORA_ARCHIVE_MAX_BYTES;
    }
    bool ok;
    if (kind == AURORA_AR_ZIP) ok = zip_walk(afd, &s, list, data);
    else if (kind == AURORA_AR_GZ || kind == AURORA_AR_XZ || kind == AURORA_AR_ZST) {   /* one compressed file */
        const char* base = strrchr(archive, '/'); base = base ? base + 1 : archive; char name[NAME_MAX + 1]; snprintf(name, sizeof(name), "%s", base);
        char* dot = strrchr(name, '.'); if (dot && dot != name) *dot = 0; else snprintf(name, sizeof(name), "%s.out", base);
        struct zio* io = zio_open(afd, stream_of(kind), false); ok = io != NULL;
        if (ok && list) list(data, name, 0, false);
        else if (ok) {
            int parent = -1; char leaf[NAME_MAX + 1]; int fd = create_file(&s, name, 0644, &parent, leaf, sizeof(leaf)); unsigned char buffer[65536]; ssize_t n;
            if (fd < 0) ok = false;
            while (ok && (n = zio_read(io, buffer, sizeof(buffer))) != 0) {
                if (n < 0 || !budget(&s, (unsigned long long)n) || !write_all(fd, buffer, (size_t)n)) { ok = false; if (n < 0) snprintf(r->note, sizeof(r->note), "damaged compressed data"); break; }
                s.written += (unsigned long long)n; r->bytes += (unsigned long long)n;
            }
            if (fd >= 0) { if (ok) { close(fd); r->files++; } else { close(fd); unlinkat(parent, leaf, 0); } }
            if (parent >= 0) close(parent);
        }
        zio_free(io);
    } else {
        struct zio* io = zio_open(afd, stream_of(kind), false); ok = io && tar_walk(io, &s, list, data); zio_free(io);
    }
    if (s.root >= 0) close(s.root); close(afd);
    return ok;
}
bool aurora_archive_extract(const char* archive, const char* dest, struct aurora_archive_result* result) { return run(archive, dest, NULL, NULL, result); }
bool aurora_archive_list(const char* archive, aurora_archive_entry_fn fn, void* data, struct aurora_archive_result* result) { return run(archive, NULL, fn, data, result); }

bool aurora_archive_target(const char* archive, char* folder, size_t size) {
    char dir[PATH_MAX]; snprintf(dir, sizeof(dir), "%s", archive); char* slash = strrchr(dir, '/'); if (!slash) return false;
    *slash = 0; if (!dir[0]) strcpy(dir, "/");
    enum aurora_archive_kind kind = aurora_archive_kind(archive);
    if (kind == AURORA_AR_GZ || kind == AURORA_AR_XZ || kind == AURORA_AR_ZST) { snprintf(folder, size, "%s", dir); return true; }
    char name[NAME_MAX + 1]; snprintf(name, sizeof(name), "%s", slash + 1);
    static const char* const exts[] = {".tar.gz", ".tar.xz", ".tar.zst", ".tgz", ".txz", ".tzst", ".tar", ".zip"};
    for (unsigned i = 0; i < sizeof(exts) / sizeof(*exts); i++) if (ends(name, exts[i])) { name[strlen(name) - strlen(exts[i])] = 0; break; }
    if (!name[0]) strcpy(name, "Archive");
    for (int n = 1; n < 1000; n++) {
        if (n == 1) snprintf(folder, size, "%s/%s", strcmp(dir, "/") ? dir : "", name); else snprintf(folder, size, "%s/%s %d", strcmp(dir, "/") ? dir : "", name, n);
        if (!mkdir(folder, 0755)) return true;
        if (errno != EEXIST) return false;
    }
    return false;
}

/* ---------------------------------------------------------------- create */
struct writer { int kind; struct zio* io; int fd; unsigned char* cd; size_t cd_len, cd_cap; unsigned long count; uint64_t offset; struct aurora_archive_result* r; bool failed; };
static void octal_field(char* p, size_t n, unsigned long long v) {
    if (v >= (1ULL << (3 * (n - 1)))) { memset(p, 0, n); p[0] = (char)0x80; for (size_t i = n - 1; i > 0 && v; i--) { p[i] = (char)(v & 0xff); v >>= 8; } return; }
    snprintf(p, n, "%0*llo", (int)n - 1, v);
}
static bool tar_header(struct writer* w, const char* name, const struct stat* st, char type, const char* link, unsigned long long size) {
    unsigned char h[512]; size_t n = strlen(name);
    if (n > 100) {   /* ustar prefix/name split, else a GNU long-name entry first */
        const char* split = NULL; for (const char* p = name + (n > 256 ? n - 256 : 0); *p; p++) if (*p == '/' && (size_t)(p - name) <= 155 && n - (size_t)(p - name) - 1 <= 100 && p != name) { split = p; break; }
        if (!split) {
            memset(h, 0, sizeof(h)); strcpy((char*)h, "././@LongLink"); memcpy(h + 100, "0000644", 7); memcpy(h + 108, "0000000", 7); memcpy(h + 116, "0000000", 7);
            octal_field((char*)h + 124, 12, n + 1); octal_field((char*)h + 136, 12, 0); h[156] = 'L'; memcpy(h + 257, "ustar  ", 8);
            unsigned sum = 0; memset(h + 148, ' ', 8); for (int i = 0; i < 512; i++) sum += h[i]; snprintf((char*)h + 148, 8, "%06o", sum); h[155] = ' ';
            if (!zio_write(w->io, h, 512, false)) return false;
            size_t padded = (n + 1 + 511) & ~(size_t)511; unsigned char* body = calloc(1, padded); if (!body) return false; memcpy(body, name, n);
            bool ok = zio_write(w->io, body, padded, false); free(body); if (!ok) return false;
        }
        memset(h, 0, sizeof(h));
        if (split) { memcpy(h + 345, name, (size_t)(split - name)); memcpy(h, split + 1, n - (size_t)(split - name) - 1); } else memcpy(h, name, 100);
    } else { memset(h, 0, sizeof(h)); memcpy(h, name, n); }
    octal_field((char*)h + 100, 8, st->st_mode & 07777); octal_field((char*)h + 108, 8, st->st_uid); octal_field((char*)h + 116, 8, st->st_gid);
    octal_field((char*)h + 124, 12, size); octal_field((char*)h + 136, 12, (unsigned long long)(st->st_mtime > 0 ? st->st_mtime : 0)); h[156] = (unsigned char)type;
    if (link) snprintf((char*)h + 157, 100, "%s", link);
    memcpy(h + 257, "ustar\0" "00", 8);
    unsigned sum = 0; memset(h + 148, ' ', 8); for (int i = 0; i < 512; i++) sum += h[i]; snprintf((char*)h + 148, 8, "%06o", sum); h[155] = ' ';
    return zio_write(w->io, h, 512, false);
}
static bool cd_add(struct writer* w, const void* data, size_t n) {
    if (w->cd_len + n > w->cd_cap) { size_t cap = (w->cd_cap + n) * 2; unsigned char* m = realloc(w->cd, cap); if (!m) return false; w->cd = m; w->cd_cap = cap; }
    memcpy(w->cd + w->cd_len, data, n); w->cd_len += n; return true;
}
static void put16(unsigned char* p, unsigned v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }
static void put32(unsigned char* p, uint32_t v) { put16(p, v & 0xffff); put16(p + 2, v >> 16); }
static void dos_stamp(time_t t, unsigned* time_out, unsigned* date_out) {
    struct tm tm; localtime_r(&t, &tm); if (tm.tm_year < 80) { *time_out = 0; *date_out = (1 << 5) | 1; return; }
    *time_out = (unsigned)(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2); *date_out = (unsigned)((tm.tm_year - 80) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
}
static bool zip_entry(struct writer* w, const char* name, const struct stat* st, int fd) {
    if (S_ISREG(st->st_mode) && (uint64_t)st->st_size >= 0xffffffffULL) { refuse(&(struct sink){.r = w->r}, name, "4 GiB or larger (no zip64 writing)"); return true; }
    size_t n = strlen(name); unsigned char lh[30] = {'P', 'K', 3, 4}; unsigned t, d; dos_stamp(st->st_mtime, &t, &d);
    bool dir = S_ISDIR(st->st_mode); unsigned method = dir || !st->st_size ? 0 : 8;
    put16(lh + 4, 20); put16(lh + 6, 0x0800); put16(lh + 8, method); put16(lh + 10, t); put16(lh + 12, d); put16(lh + 26, (unsigned)n);
    uint64_t header_at = w->offset;
    if (!write_all(w->fd, lh, 30) || !write_all(w->fd, name, n)) return false;
    w->offset += 30 + n; uLong sum = crc32(0, NULL, 0); uint64_t csize = 0, usize = 0;
    if (!dir) {
        unsigned char in[65536], out[65536]; z_stream z = {0}; if (method == 8 && deflateInit2(&z, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
        for (bool end = false; !end;) {
            ssize_t k = read(fd, in, sizeof(in)); if (k < 0 && errno == EINTR) continue; if (k < 0) { if (method == 8) deflateEnd(&z); return false; }
            end = k == 0; usize += (uint64_t)k; sum = crc32(sum, in, (uInt)k);
            if (method == 0) continue;
            z.next_in = in; z.avail_in = (uInt)k;
            do { z.next_out = out; z.avail_out = sizeof(out); deflate(&z, end ? Z_FINISH : Z_NO_FLUSH); size_t made = sizeof(out) - z.avail_out;
                 if (!write_all(w->fd, out, made)) { deflateEnd(&z); return false; } csize += made; } while (z.avail_out == 0);
        }
        if (method == 8) deflateEnd(&z);
        if (usize >= 0xffffffffULL || csize >= 0xffffffffULL) return false;
    }
    w->offset += csize; put32(lh + 14, (uint32_t)sum); put32(lh + 18, (uint32_t)csize); put32(lh + 22, (uint32_t)usize);
    if (pwrite(w->fd, lh, 30, (off_t)header_at) != 30) return false;
    unsigned char c[46] = {'P', 'K', 1, 2}; put16(c + 4, 3 << 8 | 20); put16(c + 6, 20); put16(c + 8, 0x0800); put16(c + 10, method); put16(c + 12, t); put16(c + 14, d);
    put32(c + 16, (uint32_t)sum); put32(c + 20, (uint32_t)csize); put32(c + 24, (uint32_t)usize); put16(c + 28, (unsigned)n);
    put32(c + 38, (uint32_t)(st->st_mode & 0xffff) << 16 | (dir ? 0x10 : 0)); put32(c + 42, (uint32_t)header_at);
    if (header_at >= 0xffffffffULL || !cd_add(w, c, 46) || !cd_add(w, name, n)) return false;
    w->count++; if (dir) w->r->dirs++; else { w->r->files++; w->r->bytes += usize; }
    return true;
}
static bool add_path(struct writer* w, int at, const char* leaf, const char* name, int depth) {
    if (w->failed || depth > 64) return false;
    struct stat st; if (fstatat(at, leaf, &st, AT_SYMLINK_NOFOLLOW)) return false;
    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX]; ssize_t n = readlinkat(at, leaf, target, sizeof(target) - 1); if (n < 0) return false; target[n] = 0;
        if (w->kind == AURORA_AR_ZIP) { refuse(&(struct sink){.r = w->r}, name, "symbolic link (not stored in zip)"); return true; }
        w->r->links++; return tar_header(w, name, &st, '2', target, 0);
    }
    if (S_ISREG(st.st_mode)) {
        int fd = openat(at, leaf, O_RDONLY | O_CLOEXEC | O_NOFOLLOW); if (fd < 0) return false;
        bool ok;
        if (w->kind == AURORA_AR_ZIP) ok = zip_entry(w, name, &st, fd);
        else {
            ok = tar_header(w, name, &st, '0', NULL, (unsigned long long)st.st_size); unsigned char buffer[65536]; unsigned long long left = (unsigned long long)st.st_size;
            while (ok && left) { ssize_t k = read(fd, buffer, left < sizeof(buffer) ? (size_t)left : sizeof(buffer)); if (k < 0 && errno == EINTR) continue;
                if (k <= 0) { memset(buffer, 0, sizeof(buffer)); k = (ssize_t)(left < sizeof(buffer) ? left : sizeof(buffer)); }   /* shrank while read: pad */
                ok = zio_write(w->io, buffer, (size_t)k, false); left -= (unsigned long long)k; }
            size_t pad = (size_t)((512 - st.st_size % 512) % 512); memset(buffer, 0, 512); if (ok && pad) ok = zio_write(w->io, buffer, pad, false);
            if (ok) { w->r->files++; w->r->bytes += (unsigned long long)st.st_size; }
        }
        close(fd); return ok;
    }
    if (!S_ISDIR(st.st_mode)) { refuse(&(struct sink){.r = w->r}, name, "special file"); return true; }
    char dname[PATH_MAX]; snprintf(dname, sizeof(dname), "%s/", name);
    if (w->kind == AURORA_AR_ZIP) { if (!zip_entry(w, dname, &st, -1)) return false; } else { if (!tar_header(w, dname, &st, '5', NULL, 0)) return false; w->r->dirs++; }
    int sub = openat(at, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); if (sub < 0) return false;
    DIR* dir = fdopendir(sub); if (!dir) { close(sub); return false; }
    struct dirent** names = NULL; size_t count = 0, cap = 0; struct dirent* e; bool ok = true;
    while ((e = readdir(dir))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (count == cap) { cap = cap ? cap * 2 : 32; struct dirent** m = realloc(names, cap * sizeof(*names)); if (!m) { ok = false; break; } names = m; }
        names[count] = malloc(sizeof(struct dirent)); if (!names[count]) { ok = false; break; } memcpy(names[count++], e, sizeof(struct dirent));
    }
    for (size_t i = 0; i < count; i++) {
        char child[PATH_MAX]; if (ok && snprintf(child, sizeof(child), "%s/%s", name, names[i]->d_name) < (int)sizeof(child)) ok = add_path(w, dirfd(dir), names[i]->d_name, child, depth + 1);
        free(names[i]);
    }
    free(names); closedir(dir); return ok;
}
bool aurora_archive_create(const char* out, const char* const* paths, int count, struct aurora_archive_result* r) {
    memset(r, 0, sizeof(*r));
    enum aurora_archive_kind kind = aurora_archive_kind_for_name(out);
    if (kind == AURORA_AR_NONE) { snprintf(r->note, sizeof(r->note), "use .zip, .tar, .tar.gz, .tar.xz or .tar.zst"); return false; }
    if (!aurora_archive_can(kind)) { snprintf(r->note, sizeof(r->note), "the %s library is not installed", stream_of(kind) == Z_XZ ? "xz" : "zstd"); return false; }
    bool single = kind == AURORA_AR_GZ || kind == AURORA_AR_XZ || kind == AURORA_AR_ZST;
    struct stat st; if (single && (count != 1 || stat(paths[0], &st) || !S_ISREG(st.st_mode))) { snprintf(r->note, sizeof(r->note), ".gz/.xz/.zst compress one file (use .tar.gz for more)"); return false; }
    int fd = open(out, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644); if (fd < 0) { snprintf(r->note, sizeof(r->note), "%s: %s", out, strerror(errno)); return false; }
    struct writer w = {.kind = kind, .fd = fd, .r = r}; bool ok = true;
    if (kind != AURORA_AR_ZIP) { w.io = zio_open(fd, stream_of(kind), true); ok = w.io != NULL; }
    if (ok && single) {
        int in = open(paths[0], O_RDONLY | O_CLOEXEC); unsigned char buffer[65536]; ssize_t n; ok = in >= 0;
        while (ok && (n = read(in, buffer, sizeof(buffer))) > 0) { ok = zio_write(w.io, buffer, (size_t)n, false); r->bytes += (unsigned long long)n; }
        if (in >= 0) close(in); if (ok) r->files = 1;
    } else for (int i = 0; ok && i < count; i++) {
        char full[PATH_MAX]; if (!realpath(paths[i], full)) { ok = false; break; }
        if (!strcmp(full, "/")) { ok = false; snprintf(r->note, sizeof(r->note), "refusing to archive /"); break; }
        char* slash = strrchr(full, '/'); *slash = 0; const char* parent = full[0] ? full : "/"; const char* leaf = slash + 1;
        int pfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC); if (pfd < 0) { ok = false; break; }
        ok = add_path(&w, pfd, leaf, leaf, 0); close(pfd);
    }
    if (ok && kind == AURORA_AR_ZIP) {
        unsigned char e[22] = {'P', 'K', 5, 6}; put16(e + 8, (unsigned)(w.count > 0xffff ? 0xffff : w.count)); put16(e + 10, (unsigned)(w.count > 0xffff ? 0xffff : w.count));
        put32(e + 12, (uint32_t)w.cd_len); put32(e + 16, (uint32_t)w.offset);
        ok = w.count <= 0xffff && w.offset < 0xffffffffULL && write_all(fd, w.cd, w.cd_len) && write_all(fd, e, 22);
    } else if (ok && !single) { unsigned char zero[1024] = {0}; ok = zio_write(w.io, zero, sizeof(zero), false); }
    if (ok && w.io) ok = zio_write(w.io, NULL, 0, true);
    zio_free(w.io); free(w.cd);
    if (fsync(fd) && ok) ok = false; if (close(fd)) ok = false;
    if (!ok) { unlink(out); if (!r->note[0]) snprintf(r->note, sizeof(r->note), "could not write %s", out); }
    return ok;
}
