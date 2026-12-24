/* Activity Monitor (aurora-app activity): the processes with their CPU and memory use, Quit / Force Quit, and the
 * system's CPU, memory, disk and network activity over the last minute - from /proc (stat, meminfo, vmstat, net/dev,
 * PID/stat, PID/status), refreshed every second. Keyboard: typing selects the process whose name starts so (type-ahead),
 * Up/Down select, Enter quits it (SIGTERM), Delete force quits it (SIGKILL; press it twice), Tab sorts by CPU/memory. Another user's processes are listed but cannot be signalled (EPERM shown).
 * "[64] AURORA ACTIVITY ..." lines for tests. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pwd.h>
#include <strings.h>
#include "aurora_activity.h"
#include "../../kernel/window.h"
#include "../../kernel/appui.h"
#include "../../kernel/macui.h"

#define MAX_PROCS 512
#define HISTORY 60
struct proc { int pid; uid_t uid; char name[32], user[16]; uint64_t ticks; double cpu; uint64_t rss_kb; bool seen; };
static struct proc procs[MAX_PROCS]; static int proc_count, selected, scroll, rows = 1;
static bool by_memory, confirm_kill; static char status_line[160];
static double cpu_hist[HISTORY], mem_hist[HISTORY], disk_hist[HISTORY], net_hist[HISTORY]; static int hist_len;
static uint64_t last_total, last_idle, last_disk, last_net; static double last_time; static uint64_t mem_total_kb, mem_used_kb;
static long ticks_per_second = 100;

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }
static bool read_text(const char* path, char* out, size_t size) {
    FILE* f = fopen(path, "re"); if (!f) return false; size_t n = fread(out, 1, size - 1, f); fclose(f); out[n] = 0; return n > 0;
}
static void push(double* h, double v) { if (hist_len == HISTORY) memmove(h, h + 1, (HISTORY - 1) * sizeof(*h)); h[hist_len == HISTORY ? HISTORY - 1 : hist_len] = v; }
static void sample_system(double dt) {
    char text[8192];
    double cpu = 0, mem = 0, disk = 0, net = 0;
    if (read_text("/proc/stat", text, sizeof(text))) {
        uint64_t v[8] = {0}; sscanf(text, "cpu %lu %lu %lu %lu %lu %lu %lu %lu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
        uint64_t total = 0; for (int i = 0; i < 8; i++) total += v[i]; uint64_t idle = v[3] + v[4];
        if (last_total && total > last_total) cpu = 100.0 * (double)((total - last_total) - (idle - last_idle)) / (double)(total - last_total);
        last_total = total; last_idle = idle;
    }
    if (read_text("/proc/meminfo", text, sizeof(text))) {
        uint64_t total = 0, available = 0; char* p = strstr(text, "MemTotal:"); if (p) total = strtoull(p + 9, NULL, 10);
        p = strstr(text, "MemAvailable:"); if (p) available = strtoull(p + 13, NULL, 10); else if ((p = strstr(text, "MemFree:"))) available = strtoull(p + 8, NULL, 10);
        mem_total_kb = total; mem_used_kb = total > available ? total - available : 0; mem = total ? 100.0 * (double)mem_used_kb / (double)total : 0;
    }
    if (read_text("/proc/vmstat", text, sizeof(text))) {   /* disk: pages read + written (KiB) */
        uint64_t in = 0, out = 0; char* p = strstr(text, "pgpgin "); if (p) in = strtoull(p + 7, NULL, 10); p = strstr(text, "pgpgout "); if (p) out = strtoull(p + 8, NULL, 10);
        if (last_disk && dt > 0) disk = (double)(in + out - last_disk) / dt; last_disk = in + out;
    }
    if (read_text("/proc/net/dev", text, sizeof(text))) {   /* every interface but lo: bytes in + out */
        uint64_t sum = 0;
        for (char* save = NULL, *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char* colon = strchr(line, ':'); if (!colon) continue; *colon = 0; while (*line == ' ') line++; if (!strcmp(line, "lo")) continue;
            uint64_t f[16] = {0}; sscanf(colon + 1, "%lu %lu %lu %lu %lu %lu %lu %lu %lu", &f[0], &f[1], &f[2], &f[3], &f[4], &f[5], &f[6], &f[7], &f[8]); sum += f[0] + f[8];
        }
        if (last_net && dt > 0) net = (double)(sum - last_net) / 1024.0 / dt; last_net = sum;
    }
    push(cpu_hist, cpu); push(mem_hist, mem); push(disk_hist, disk); push(net_hist, net); if (hist_len < HISTORY) hist_len++;
}
static struct proc* find(int pid) { for (int i = 0; i < proc_count; i++) if (procs[i].pid == pid) return &procs[i]; return NULL; }
static int compare(const void* a, const void* b) {
    const struct proc *x = a, *y = b;
    if (by_memory) return x->rss_kb < y->rss_kb ? 1 : x->rss_kb > y->rss_kb ? -1 : x->pid - y->pid;
    return x->cpu < y->cpu ? 1 : x->cpu > y->cpu ? -1 : x->rss_kb < y->rss_kb ? 1 : x->rss_kb > y->rss_kb ? -1 : x->pid - y->pid;
}
static void sample_processes(double dt) {
    int keep = selected < proc_count ? procs[selected].pid : 0;
    for (int i = 0; i < proc_count; i++) procs[i].seen = false;
    DIR* d = opendir("/proc"); struct dirent* e;
    while (d && (e = readdir(d))) {
        if (!isdigit((unsigned char)e->d_name[0])) continue; int pid = atoi(e->d_name); char path[64], text[2048];
        snprintf(path, sizeof(path), "/proc/%d/stat", pid); if (!read_text(path, text, sizeof(text))) continue;
        char* open_paren = strchr(text, '('), *close_paren = strrchr(text, ')'); if (!open_paren || !close_paren) continue;
        uint64_t utime = 0, stime = 0; char state;   /* fields after ") ": 3 state ... 14 utime 15 stime */
        if (sscanf(close_paren + 2, "%c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &state, &utime, &stime) != 3) continue;
        struct proc* p = find(pid);
        if (!p) { if (proc_count >= MAX_PROCS) continue; p = &procs[proc_count++]; memset(p, 0, sizeof(*p)); p->pid = pid; p->ticks = utime + stime; }
        size_t n = (size_t)(close_paren - open_paren - 1); if (n >= sizeof(p->name)) n = sizeof(p->name) - 1; memcpy(p->name, open_paren + 1, n); p->name[n] = 0;
        uint64_t ticks = utime + stime; p->cpu = dt > 0 && ticks >= p->ticks ? 100.0 * (double)(ticks - p->ticks) / (double)ticks_per_second / dt : 0; p->ticks = ticks;
        snprintf(path, sizeof(path), "/proc/%d/status", pid);
        if (read_text(path, text, sizeof(text))) { char* r = strstr(text, "VmRSS:"); p->rss_kb = r ? strtoull(r + 6, NULL, 10) : 0;
            r = strstr(text, "Uid:"); p->uid = r ? (uid_t)strtoul(r + 4, NULL, 10) : 0; }
        struct passwd pw, *found = NULL; char buf[1024];
        if (!getpwuid_r(p->uid, &pw, buf, sizeof(buf), &found) && found) snprintf(p->user, sizeof(p->user), "%s", found->pw_name); else snprintf(p->user, sizeof(p->user), "%u", (unsigned)p->uid);
        p->seen = true;
    }
    if (d) closedir(d);
    int w = 0; for (int i = 0; i < proc_count; i++) if (procs[i].seen) procs[w++] = procs[i]; proc_count = w;   /* exited ones go */
    qsort(procs, (size_t)proc_count, sizeof(*procs), compare);
    selected = 0; for (int i = 0; i < proc_count; i++) if (procs[i].pid == keep) selected = i;
}
static void sample(void) { double t = now_s(), dt = last_time ? t - last_time : 0; last_time = t; sample_system(dt); sample_processes(dt); }
static void signal_selected(int sig) {
    if (selected >= proc_count) return; struct proc* p = &procs[selected];
    if (p->pid == getpid() || p->pid == 1) { snprintf(status_line, sizeof(status_line), "%s cannot be quit from here.", p->pid == 1 ? "The desktop" : "Activity Monitor"); return; }
    int r = kill(p->pid, sig);
    snprintf(status_line, sizeof(status_line), r ? "%s (%d): %s" : sig == SIGKILL ? "Force quit %s (%d)." : "Asked %s (%d) to quit.", p->name, p->pid, r ? strerror(errno) : "");
    printf("[64] AURORA ACTIVITY %s pid=%d name=%s result=%s\n", sig == SIGKILL ? "FORCEQUIT" : "QUIT", p->pid, p->name, r ? strerror(errno) : "ok"); fflush(stdout);
}
static void graph(int x, int y, int w, int h, const double* v, double scale, const char* title, const char* value, uint32_t color) {
    appui_px_card(x, y, w, h, 8, APPUI_PANEL); appui_px_text(x + 10, y + 6, title, APPUI_F_SMALL, APPUI_SUBTLE); appui_px_text_r(x + w - 10, y + 6, value, APPUI_F_SMALL, APPUI_TEXT);
    int gx = x + 10, gy = y + 26, gw = w - 20, gh = h - 34; if (gh < 4 || hist_len < 1) return;
    for (int i = 0; i < hist_len; i++) {
        double f = scale > 0 ? v[i] / scale : 0; if (f > 1) f = 1; if (f < 0) f = 0;
        int bh = (int)(f * gh), bx = gx + i * gw / HISTORY, bw = gw / HISTORY > 1 ? gw / HISTORY - 1 : 1;
        if (bh) appui_px_fill(bx, gy + gh - bh, bw, bh, color);
    }
}
static double peak(const double* v) { double m = 1; for (int i = 0; i < hist_len; i++) if (v[i] > m) m = v[i]; return m; }
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int x, y, w, h; window_content_px(id, &x, &y, &w, &h); appui_px_fill(x, y, w, h, APPUI_BG);
    char v1[32], v2[48], v3[32], v4[32]; int last = hist_len ? hist_len - 1 : 0;
    snprintf(v1, sizeof(v1), "%.0f %%", cpu_hist[last]); snprintf(v2, sizeof(v2), "%lu / %lu MiB", (unsigned long)(mem_used_kb / 1024), (unsigned long)(mem_total_kb / 1024));
    snprintf(v3, sizeof(v3), "%.0f KiB/s", disk_hist[last]); snprintf(v4, sizeof(v4), "%.0f KiB/s", net_hist[last]);
    int gw = (w - 50) / 4;
    graph(x + 10, y + 10, gw, 90, cpu_hist, 100, "CPU", v1, APPUI_GREEN); graph(x + 20 + gw, y + 10, gw, 90, mem_hist, 100, "Memory", v2, APPUI_ACCENT);
    graph(x + 30 + 2 * gw, y + 10, gw, 90, disk_hist, peak(disk_hist), "Disk", v3, APPUI_ORANGE); graph(x + 40 + 3 * gw, y + 10, gw, 90, net_hist, peak(net_hist), "Network", v4, APPUI_RED);
    int top = y + 112; appui_px_text(x + 16, top, "Process", APPUI_F_BOLD, APPUI_SUBTLE); appui_px_text(x + w - 360, top, "PID", APPUI_F_BOLD, APPUI_SUBTLE);
    appui_px_text(x + w - 290, top, "User", APPUI_F_BOLD, APPUI_SUBTLE); appui_px_text_r(x + w - 120, top, by_memory ? "% CPU" : "% CPU v", APPUI_F_BOLD, APPUI_SUBTLE);
    appui_px_text_r(x + w - 16, top, by_memory ? "Memory v" : "Memory", APPUI_F_BOLD, APPUI_SUBTLE); appui_px_sep(x, top + 22, w);
    rows = (h - (top - y) - 90) / 24; if (rows < 1) rows = 1;
    if (selected < scroll) scroll = selected; if (selected >= scroll + rows) scroll = selected - rows + 1;
    for (int r = 0; r < rows && scroll + r < proc_count; r++) {
        struct proc* p = &procs[scroll + r]; int ry = top + 28 + r * 24; char pid[16], cpu[16], mem[24];
        appui_px_row(x + 6, ry, w - 12, 22, scroll + r == selected);
        snprintf(pid, sizeof(pid), "%d", p->pid); snprintf(cpu, sizeof(cpu), "%.1f", p->cpu);
        if (p->rss_kb >= 1024) snprintf(mem, sizeof(mem), "%.1f MB", (double)p->rss_kb / 1024); else snprintf(mem, sizeof(mem), "%lu KB", (unsigned long)p->rss_kb);
        appui_px_text(x + 16, ry + 3, p->name, APPUI_F_BODY, APPUI_TEXT); appui_px_text(x + w - 360, ry + 3, pid, APPUI_F_BODY, APPUI_SUBTLE);
        appui_px_text(x + w - 290, ry + 3, p->user, APPUI_F_BODY, APPUI_SUBTLE); appui_px_text_r(x + w - 120, ry + 3, cpu, APPUI_F_BODY, APPUI_TEXT); appui_px_text_r(x + w - 16, ry + 3, mem, APPUI_F_BODY, APPUI_TEXT);
    }
    appui_px_sep(x, y + h - 52, w);
    appui_px_button(x + 12, y + h - 44, 90, 32, "Quit", false); appui_px_button(x + 112, y + h - 44, 120, 32, confirm_kill ? "Force Quit?" : "Force Quit", confirm_kill);
    char info[200]; snprintf(info, sizeof(info), "%d processes. %s", proc_count, status_line); appui_px_text(x + 250, y + h - 36, info, APPUI_F_SMALL, APPUI_SUBTLE);
}
static char typed[32]; static double typed_at;
static void key(int id, char k) {
    (void)id; unsigned char c = (unsigned char)k;
    if (c == 0x80 && selected > 0) { selected--; confirm_kill = false; }
    if (c == 0x81 && selected + 1 < proc_count) { selected++; confirm_kill = false; }
    if (k == '\n') signal_selected(SIGTERM);
    if (c == 127) { if (confirm_kill) { signal_selected(SIGKILL); confirm_kill = false; } else { confirm_kill = true; snprintf(status_line, sizeof(status_line), "Press Delete again to force quit."); } }
    if (k == '\t') { by_memory = !by_memory; qsort(procs, (size_t)proc_count, sizeof(*procs), compare); }
    if (k == 27) confirm_kill = false;
    if (c >= 32 && c < 127) {   /* type-ahead */
        double t = now_s(); size_t n = t - typed_at > 1.0 ? 0 : strlen(typed); typed_at = t;
        if (n + 1 < sizeof(typed)) { typed[n] = (char)tolower(c); typed[n + 1] = 0; }
        for (int i = 0; i < proc_count; i++) if (!strncasecmp(procs[i].name, typed, strlen(typed))) { selected = i; confirm_kill = false; break; }
    }
}
static void click(int id, int x, int y) {
    int cx, cy, w, h; window_content_px(id, &cx, &cy, &w, &h); (void)cx; (void)cy;
    int top = 112;
    if (y >= h - 44 && y < h - 12) { if (x >= 12 && x < 102) signal_selected(SIGTERM); else if (x >= 112 && x < 232) key(id, (char)127); return; }
    if (y >= top && y < top + 22) { by_memory = x > w - 110; qsort(procs, (size_t)proc_count, sizeof(*procs), compare); return; }
    if (y >= top + 28) { int r = (y - top - 28) / 24; if (r < rows && scroll + r < proc_count) { selected = scroll + r; confirm_kill = false; } }
}
static double next_sample;
bool aurora_activity_tick(void) {
    double t = now_s(); if (t < next_sample) return false;
    next_sample = t + 1.0; sample();
    static int reported; if (!reported++ || reported % 30 == 0) { printf("[64] AURORA ACTIVITY processes=%d cpu=%.0f mem_used_mb=%lu\n", proc_count, hist_len ? cpu_hist[hist_len - 1] : 0, (unsigned long)(mem_used_kb / 1024)); fflush(stdout); }
    return true;
}
int aurora_activity_open(void) {
    long t = sysconf(_SC_CLK_TCK); if (t > 0) ticks_per_second = t;
    sample(); snprintf(status_line, sizeof(status_line), "Type a name, Enter quits, Delete force quits, Tab sorts.");
    int id = window_create("Activity Monitor", 0, 0, 110, 40, draw, key); window_set_on_click(id, click); return id;
}
