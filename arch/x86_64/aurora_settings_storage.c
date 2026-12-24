/* Settings > Storage: each mounted volume's capacity and free space (statvfs of /proc/self/mounts' block-device
 * mounts) and, for the home folder, what takes the space: Documents, Downloads, Pictures, Music, Movies, the Trash,
 * Applications' data (~/.config, ~/.local, ~/.aurora, ~/.wine) and Other. The home is measured in a child process
 * (it may take a while; lstat sizes, links not followed, at most 200000 entries) so the window stays responsive.
 * "Empty Trash" empties ~/.local/share/Trash (aurora_trash.h). */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include "aurora_settings.h"
#include "aurora_trash.h"
#include "../../kernel/macui.h"
#include "../../kernel/appui.h"

struct volume { char point[128], source[96]; unsigned long long total, free; };
static struct volume vols[12]; static int vol_count, page_y;
static const char* const CATS[] = {"Documents", "Downloads", "Pictures", "Music", "Movies", "Trash", "Applications' data", "Other"};
#define CAT_COUNT 8
static unsigned long long cat_bytes[CAT_COUNT]; static bool measured; static pid_t worker = -1; static int worker_fd = -1; static char buffer[512]; static size_t used;
static const uint32_t COLORS[] = {0x0A84FF, 0x32D74B, 0xFF9F0A, 0xFF375F, 0xBF5AF2, 0x8E8E93, 0x64D2FF, 0x48484A};
static const char* home(void) { const char* h = getenv("HOME"); return h && h[0] == '/' ? h : "/home/nexus"; }
static unsigned long long du(int at, const char* name, unsigned long* budget, int depth) {
    struct stat st; if (fstatat(at, name, &st, AT_SYMLINK_NOFOLLOW)) return 0;
    if (!S_ISDIR(st.st_mode)) return (unsigned long long)st.st_blocks * 512;
    if (depth > 40 || !*budget) return 0;
    int fd = openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); if (fd < 0) return 0;
    DIR* d = fdopendir(fd); if (!d) { close(fd); return 0; } unsigned long long sum = (unsigned long long)st.st_blocks * 512; struct dirent* e;
    while ((e = readdir(d)) && *budget) { if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue; (*budget)--; sum += du(dirfd(d), e->d_name, budget, depth + 1); }
    closedir(d); return sum;
}
static void measure_child(int out) {
    unsigned long budget = 200000; int h = open(home(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); unsigned long long sizes[CAT_COUNT] = {0};
    static const char* const map[][4] = {{"Documents"}, {"Downloads"}, {"Pictures"}, {"Music"}, {"Videos", "Movies"}, {".local/share/Trash"}, {".config", ".local", ".aurora", ".wine"}};
    if (h >= 0) {
        unsigned long long total = du(AT_FDCWD, home(), &budget, 0); budget = 200000; unsigned long long known = 0;
        for (int c = 0; c < 7; c++) for (int k = 0; k < 4 && map[c][k]; k++) { unsigned long long s = du(h, map[c][k], &budget, 1); sizes[c] += s; known += s; }
        if (sizes[6] >= sizes[5]) sizes[6] -= sizes[5];   /* the Trash is inside ~/.local */
        sizes[7] = total > known ? total - known : 0; close(h);
    }
    char line[512]; int n = snprintf(line, sizeof(line), "%llu %llu %llu %llu %llu %llu %llu %llu\n", sizes[0], sizes[1], sizes[2], sizes[3], sizes[4], sizes[5], sizes[6], sizes[7]);
    if (write(out, line, (size_t)n) < 0) {} _exit(0);
}
static void load_volumes(void) {
    vol_count = 0; FILE* f = fopen("/proc/self/mounts", "re"); if (!f) return; char line[1024];
    while (fgets(line, sizeof(line), f) && vol_count < 12) {
        char src[256], point[256], type[64]; if (sscanf(line, "%255s %255s %63s", src, point, type) != 3) continue;
        if (strncmp(src, "/dev/", 5) && strcmp(point, "/")) continue;
        struct statvfs s; if (statvfs(point, &s) || !s.f_blocks) continue;
        bool dup = false; for (int i = 0; i < vol_count; i++) if (!strcmp(vols[i].source, src)) dup = true; if (dup) continue;
        struct volume* v = &vols[vol_count++]; snprintf(v->point, sizeof(v->point), "%s", point); snprintf(v->source, sizeof(v->source), "%s", src);
        v->total = (unsigned long long)s.f_blocks * s.f_frsize; v->free = (unsigned long long)s.f_bavail * s.f_frsize;
    }
    fclose(f);
}
static void start_measure(void) {
    if (worker > 0) return; int p[2]; if (pipe2(p, O_CLOEXEC)) return;
    pid_t pid = fork(); if (pid < 0) { close(p[0]); close(p[1]); return; }
    if (!pid) { close(p[0]); measure_child(p[1]); }
    close(p[1]); worker = pid; worker_fd = p[0]; fcntl(worker_fd, F_SETFL, O_NONBLOCK); used = 0; measured = false;
}
static void enter(void) { load_volumes(); start_measure(); printf("[64] AURORA SETTINGS STORAGE volumes=%d\n", vol_count); fflush(stdout); }
static bool tick(void) {
    if (worker <= 0) return false;
    ssize_t n = read(worker_fd, buffer + used, sizeof(buffer) - 1 - used); if (n > 0) used += (size_t)n; buffer[used] = 0;
    int status; if (waitpid(worker, &status, WNOHANG) != worker) return false;
    while ((n = read(worker_fd, buffer + used, sizeof(buffer) - 1 - used)) > 0) used += (size_t)n; buffer[used] = 0;
    close(worker_fd); worker = -1; worker_fd = -1;
    if (sscanf(buffer, "%llu %llu %llu %llu %llu %llu %llu %llu", &cat_bytes[0], &cat_bytes[1], &cat_bytes[2], &cat_bytes[3], &cat_bytes[4], &cat_bytes[5], &cat_bytes[6], &cat_bytes[7]) == 8) measured = true;
    printf("[64] AURORA SETTINGS STORAGE home"); for (int i = 0; i < CAT_COUNT; i++) printf(" %s=%llu", CATS[i], cat_bytes[i]); printf("\n"); fflush(stdout);
    return true;
}
static void size_text(unsigned long long b, char* out, size_t n) { if (b >= 1000000000ULL) snprintf(out, n, "%.1f GB", b / 1e9); else if (b >= 1000000ULL) snprintf(out, n, "%.1f MB", b / 1e6); else snprintf(out, n, "%llu KB", b / 1000); }
static void draw(int x, int y, int w, int h) {
    (void)h; page_y = y; int cw = w - 32 < 620 ? w - 32 : 620;
    appui_px_text(x + 20, y + 14, "Storage", APPUI_F_TITLE, APPUI_TEXT);
    int ry = y + 56;
    for (int i = 0; i < vol_count; i++, ry += 50) {
        struct volume* v = &vols[i]; char total[32], avail[32], text[200]; size_text(v->total, total, sizeof(total)); size_text(v->free, avail, sizeof(avail));
        snprintf(text, sizeof(text), "%s (%s)", v->point, v->source); appui_px_text(x + 20, ry, text, APPUI_F_BODY, APPUI_TEXT);
        snprintf(text, sizeof(text), "%s available of %s", avail, total); appui_px_text_r(x + 16 + cw, ry, text, APPUI_F_SMALL, APPUI_SUBTLE);
        appui_px_card(x + 20, ry + 24, cw - 4, 12, 6, 0x48484A); appui_px_card(x + 20, ry + 24, (int)((cw - 4) * ((v->total - v->free) / (double)v->total)), 12, 6, APPUI_ACCENT);
    }
    appui_px_text(x + 20, ry + 6, "Home folder", APPUI_F_BOLD, APPUI_TEXT);
    if (!measured) { appui_px_text(x + 140, ry + 8, "Measuring...", APPUI_F_SMALL, APPUI_SUBTLE); return; }
    unsigned long long sum = 0; for (int i = 0; i < CAT_COUNT; i++) sum += cat_bytes[i]; if (!sum) sum = 1;
    int bx = x + 20, bw = cw - 4, at = 0;
    for (int i = 0; i < CAT_COUNT; i++) { int part = (int)(bw * (cat_bytes[i] / (double)sum)); if (part > 0) appui_px_fill(bx + at, ry + 34, part, 14, COLORS[i]); at += part; }
    for (int i = 0; i < CAT_COUNT; i++) {
        int ly = ry + 60 + i * 24; char size[32]; size_text(cat_bytes[i], size, sizeof(size));
        appui_px_fill(x + 24, ly + 4, 10, 10, COLORS[i]); appui_px_text(x + 44, ly, CATS[i], APPUI_F_SMALL, APPUI_TEXT); appui_px_text_r(x + 340, ly, size, APPUI_F_SMALL, APPUI_SUBTLE);
        if (i == 5 && cat_bytes[5]) appui_px_text(x + 360, ly, "Empty Trash", APPUI_F_SMALL, APPUI_ACCENT);
    }
}
static void click(int x, int y) {
    int ry = page_y + 56 + vol_count * 50, ly = ry + 60 + 5 * 24, ay = page_y + y;
    if (measured && ay >= ly && ay < ly + 20 && x >= 360 && x < 460) { int n = aurora_trash_empty(); printf("[64] AURORA SETTINGS STORAGE trash emptied=%d\n", n); fflush(stdout); settings_message(n >= 0 ? "The Trash is empty." : "Could not empty the Trash."); start_measure(); load_volumes(); }
}
const struct settings_page settings_storage = {"storage", "Storage", ICON_MONITOR, enter, draw, click, NULL, NULL, tick};
