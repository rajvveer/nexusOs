/* System Settings > Storage: each mounted volume's capacity and free space (statvfs of /proc/self/mounts' block-device
 * mounts) and, for the home folder, what takes the space: Documents, Downloads, Pictures, Music, Movies, the Trash,
 * Applications' data (~/.config, ~/.local, ~/.aurora, ~/.wine) and Other. The home is measured in a child process
 * (it may take a while; lstat sizes, links not followed, at most 200000 entries) so the window stays responsive.
 * The Trash is emptied in Files, disks are changed in Disk Utility: both open from here. */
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
#include "aurora_filekit.h"
#include "aurora_launch.h"
#include "aurora_ui.h"

struct volume { char point[128], source[96]; unsigned long long total, free; };
enum { TRASH = 1, DISKS, SHOW };
static struct volume vols[12]; static int vol_count;
static const char* const CATS[] = {"Documents", "Downloads", "Pictures", "Music", "Films", "Trash", "Data of programs", "Everything else"};
#define CAT_COUNT 8
static unsigned long long cat_bytes[CAT_COUNT]; static bool measured; static pid_t worker = -1; static int worker_fd = -1; static char buffer[512]; static size_t used;
static const uint32_t COLORS[] = {0x0A84FF, 0x32D74B, 0xFF9F0A, 0xFF375F, 0xBF5AF2, 0x8E8E93, 0x64D2FF, 0x48484A};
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
    unsigned long budget = 200000; int h = open(file_home(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); unsigned long long sizes[CAT_COUNT] = {0};
    static const char* const map[][4] = {{"Documents"}, {"Downloads"}, {"Pictures"}, {"Music"}, {"Videos", "Movies"}, {".local/share/Trash"}, {".config", ".local", ".aurora", ".wine"}};
    if (h >= 0) {
        unsigned long long total = du(AT_FDCWD, file_home(), &budget, 0); budget = 200000; unsigned long long known = 0;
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
static int draw(int x, int y, int w) {
    char size[32], room[32], text[200]; y = set_head(x, y, w, "Drives", NULL); ui_card(x, y, w, vol_count * 84);
    for (int i = 0; i < vol_count; i++, y += 84) {
        const struct volume* v = &vols[i]; const char* leaf = strrchr(v->point, '/'); int part = (int)((v->total - v->free) * 1000 / v->total); if (i) set_line(x, y, w); set_badge(x + 16, y + 14, 28, G_DISK, 0x64697A); ui_txt_fit(x + 56, y + 22, w - 180, strcmp(v->point, "/") ? leaf && leaf[1] ? leaf + 1 : v->point : "NexusOS", 14, 1, UI_TEXT); ui_txt_fit(x + 56, y + 40, w - 180, v->source, 12, 0, UI_FAINT);
        file_size_text(size, sizeof(size), (int64_t)v->total); file_size_text(room, sizeof(room), (int64_t)v->free); snprintf(text, sizeof(text), "%s free of %s", room, size); ui_txt_r(x + w - 16, y + 30, text, 12, 0, UI_SUB); ui_progress(x + 16, y + 58, w - 32, 10, part, part > 900 ? UI_RED : ui_accent);
    }
    y += 12; int bw = ui_button_w("Disk Utility", G_DISK); ui_button(UI_ID(DISKS, 0), x, y, bw, 32, "Disk Utility", G_DISK, 0); y += 32 + SET_GAP;
    y = set_head(x, y, w, "Your files", NULL); ui_card(x, y, w, 58 + CAT_COUNT * 36); if (!measured) { ui_txt(x + 16, y + 30, "Counting...", 13, 0, UI_FAINT); return y + 58 + CAT_COUNT * 36; }
    unsigned long long sum = 0; for (int i = 0; i < CAT_COUNT; i++) sum += cat_bytes[i]; double at = 0, bar = w - 32; ui_box(x + 16, y + 20, w - 32, 16, 5, UI_FIELD);
    for (int i = 0; i < CAT_COUNT && sum; i++) { double part = bar * (double)cat_bytes[i] / (double)sum; int from = (int)at, to = (int)(at + part); if (to > from) ui_fill(x + 16 + from, y + 20, to - from - (to < bar - 1 && to - from > 3), 16, COLORS[i]); at += part; } y += 54;
    for (int i = 0; i < CAT_COUNT; i++, y += 36) { bool trash = i == 5 && cat_bytes[i] > 65536; ui_dot(x + 22, y + 18, 5, COLORS[i]); ui_txt(x + 38, y + 18, CATS[i], 13, 0, UI_TEXT); if (trash) ui_button(UI_ID(TRASH, 0), x + 90, y + 5, 60, 26, "Open", G_NONE, UI_SMALL); file_size_text(size, sizeof(size), (int64_t)cat_bytes[i]); ui_txt_r(x + w - 16, y + 18, size, 13, 0, UI_SUB); }
    return y + 4;
}
static void click(int id, int x, int y) {
    (void)x; (void)y; if (UI_KIND(id) == DISKS) app_start_aurora("diskutil", NULL);
    if (UI_KIND(id) == TRASH) { char path[PATH_MAX]; const char* data = getenv("XDG_DATA_HOME"); if (data && *data == '/') snprintf(path, sizeof(path), "%s/Trash/files", data); else snprintf(path, sizeof(path), "%s/.local/share/Trash/files", file_home()); app_start_aurora("files", path); }
}
const struct settings_page settings_storage = {"storage", "Storage", G_DISK, 0x8E8E93, "disk space free full files size drive trash", enter, NULL, draw, NULL, click, NULL, NULL, tick};
