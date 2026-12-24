/* Files' search and thumbnails: aurora_files_more.h. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "aurora_files_more.h"
#include "aurora_image.h"
#include "../../kernel/macui.h"

#define THUMBS 96
#define THUMB_SIDE 128
#define BUDGET 3
struct thumb { char path[PATH_MAX]; time_t mtime; off_t size; struct aurora_image image; bool failed; unsigned long used; };
static struct thumb cache[THUMBS]; static unsigned long tick_counter; static int budget = BUDGET; static bool pending; static unsigned decoded;

bool files_is_picture(const char* name) {
    static const char* const ext[] = {".png", ".jpg", ".jpeg", ".gif", ".bmp", ".webp", ".tga", ".ppm", ".pgm", ".pnm"};
    size_t n = strlen(name); for (unsigned i = 0; i < sizeof(ext) / sizeof(*ext); i++) { size_t k = strlen(ext[i]); if (n > k && !strcasecmp(name + n - k, ext[i])) return true; }
    return false;
}
void files_thumb_frame(void) { budget = BUDGET; pending = false; }
bool files_thumb_pending(void) { return pending; }
unsigned files_thumb_count(void) { return decoded; }
bool files_thumb(const char* full, int x, int y, int box) {
    if (!files_is_picture(full)) return false;
    struct stat st; if (stat(full, &st) || !S_ISREG(st.st_mode) || st.st_size > (32 << 20) || st.st_size == 0) return false;
    struct thumb* hit = NULL; struct thumb* oldest = &cache[0];
    for (int i = 0; i < THUMBS; i++) {
        if (cache[i].path[0] && !strcmp(cache[i].path, full) && cache[i].mtime == st.st_mtime && cache[i].size == st.st_size) { hit = &cache[i]; break; }
        if (cache[i].used < oldest->used) oldest = &cache[i];
    }
    if (!hit) {
        if (budget <= 0) { pending = true; return false; }
        budget--; hit = oldest; aurora_image_free(&hit->image);
        snprintf(hit->path, sizeof(hit->path), "%s", full); hit->mtime = st.st_mtime; hit->size = st.st_size;
        hit->failed = !aurora_image_thumbnail(full, THUMB_SIDE, &hit->image); if (!hit->failed) decoded++;
    }
    hit->used = ++tick_counter;
    if (hit->failed || !hit->image.w) return false;
    int w = hit->image.w, h = hit->image.h; if (w >= h) { h = h * box / w; w = box; } else { w = w * box / h; h = box; } if (w < 1) w = 1; if (h < 1) h = 1;
    ui_image(x + (box - w) / 2, y + (box - h) / 2, w, h, hit->image.px, hit->image.w, hit->image.h, hit->image.w, hit->image.alpha);
    return true;
}

/* ---------------------------------------------------------------- search */
static bool text_contains(int dirfd, const char* name, const char* query) {
    int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY); if (fd < 0) return false;
    struct stat st; if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > (4 << 20) || !st.st_size) { close(fd); return false; }
    char* data = malloc((size_t)st.st_size + 1); size_t got = 0;
    while (data && got < (size_t)st.st_size) { ssize_t n = read(fd, data + got, (size_t)st.st_size - got); if (n <= 0) break; got += (size_t)n; }
    close(fd); if (!data) return false; data[got] = 0;
    bool found = !memchr(data, 0, got < 4096 ? got : 4096) && !memchr(data, 0, got) && strcasestr(data, query);
    free(data); return found;
}
static int by_name(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
size_t files_search(const char* root, const char* query, char*** results, bool* partial, size_t* content_hits) {
    *results = NULL; *partial = false; if (content_hits) *content_hits = 0; if (!query || !*query) return 0;
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    char** stack = malloc(sizeof(char*) * 4096); int depth_of[4096]; size_t top = 0, count = 0, cap = 0, scanned = 0;
    if (!stack) return 0; stack[top] = strdup(""); depth_of[top++] = 0;
    while (top) {
        char* rel = stack[--top]; int depth = depth_of[top]; char dir_path[PATH_MAX];
        snprintf(dir_path, sizeof(dir_path), "%s%s%s", root, rel[0] ? "/" : "", rel);
        DIR* d = opendir(dir_path); struct dirent* e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
            if (++scanned > 30000 || count >= 500 || (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000 > 4000) { *partial = true; break; }
            char child[PATH_MAX]; if (snprintf(child, sizeof(child), "%s%s%s", rel, rel[0] ? "/" : "", e->d_name) >= (int)sizeof(child)) continue;
            struct stat st; if (fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
            bool match = strcasestr(e->d_name, query) != NULL;
            if (!match && S_ISREG(st.st_mode) && text_contains(dirfd(d), e->d_name, query)) { match = true; if (content_hits) (*content_hits)++; }
            if (match) {
                if (count == cap) { cap = cap ? cap * 2 : 64; char** m = realloc(*results, cap * sizeof(char*)); if (!m) break; *results = m; }
                (*results)[count] = strdup(child); if ((*results)[count]) count++;
            }
            if (S_ISDIR(st.st_mode) && e->d_name[0] != '.' && depth < 12 && top < 4096) {
                char full[PATH_MAX]; snprintf(full, sizeof(full), "%s/%s", dir_path, e->d_name);
                if (strcmp(full, "/proc") && strcmp(full, "/sys") && strcmp(full, "/dev") && strcmp(full, "/run")) { stack[top] = strdup(child); if (stack[top]) depth_of[top++] = depth + 1; }
            }
        }
        if (d) closedir(d); free(rel);
        if (*partial) break;
    }
    while (top) free(stack[--top]); free(stack);
    if (count) qsort(*results, count, sizeof(char*), by_name);
    return count;
}
