/* Settings > Date & Time: the clock, automatic time (NTP), the time zone, setting the time by hand.
 * ext4 installs (timedatectl + chrony, nexus-polkitd running): every change runs `timedatectl set-...` as root through the
 * authentication dialog (aurora-app authenticate org.nexus.settings.datetime -- /usr/bin/timedatectl ...).
 * Other desktops (FAT32 roots: no root process): the desktop does it (aurora_datetime.h: the user's time zone, SNTP, the
 * clock through the kernel's desktop-owner rule) through the control socket ("datetime" / "set-datetime").
 * Time zones are the files below /usr/share/zoneinfo (tzdata: media_install.py --groups datetime on FAT32 disks): type to
 * filter, click one to use it. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "aurora_settings.h"
#include "aurora_authdialog.h"
#include "../../kernel/macui.h"
#include "../../kernel/appui.h"

#define ZONES 700
static char* zones[ZONES]; static int zone_count;
static char filter[64], current_zone[128], server[128], last[200], manual[32]; static bool ntp, system_mode, typing_filter, typing_server, typing_manual;
static int matches[10], match_count, page_y; static pid_t job = -1; static char job_what[80];

static int by_name(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
static void collect(const char* dir, const char* prefix, int depth) {
    DIR* d = opendir(dir); if (!d || depth > 2) { if (d) closedir(d); return; } struct dirent* e;
    while ((e = readdir(d)) && zone_count < ZONES) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "posix") || !strcmp(e->d_name, "right") || !strcmp(e->d_name, "SystemV") || strchr(e->d_name, '.')) continue;
        if (!depth && islower((unsigned char)e->d_name[0])) continue;   /* posixrules, leapseconds, ... */
        char path[PATH_MAX], name[160]; snprintf(path, sizeof(path), "%s/%s", dir, e->d_name); snprintf(name, sizeof(name), "%s%s", prefix, e->d_name);
        struct stat st; if (stat(path, &st)) continue;
        if (S_ISDIR(st.st_mode)) { char next[170]; snprintf(next, sizeof(next), "%s/", name); collect(path, next, depth + 1); }
        else if (S_ISREG(st.st_mode) && depth) zones[zone_count++] = strdup(name);
        else if (S_ISREG(st.st_mode) && (!strcmp(e->d_name, "UTC") || !strcmp(e->d_name, "GMT"))) zones[zone_count++] = strdup(name);
    }
    closedir(d);
}
static void refilter(void) {
    match_count = 0;
    for (int i = 0; i < zone_count && match_count < 10; i++) if (filter[0] && strcasestr(zones[i], filter)) matches[match_count++] = i;
}
static void refresh(void) {
    system_mode = !access("/usr/bin/timedatectl", X_OK) && aurora_authz_available();
    char reply[512] = "";
    if (system_mode) {
        current_zone[0] = 0; char link[PATH_MAX]; ssize_t n = readlink("/etc/localtime", link, sizeof(link) - 1);
        if (n > 0) { link[n] = 0; char* z = strstr(link, "zoneinfo/"); snprintf(current_zone, sizeof(current_zone), "%s", z ? z + 9 : link); }
        else { FILE* f = fopen("/etc/timezone", "re"); if (f) { if (fgets(current_zone, sizeof(current_zone), f)) current_zone[strcspn(current_zone, "\n")] = 0; fclose(f); } }
        if (!current_zone[0]) strcpy(current_zone, "Etc/UTC");
        ntp = !access("/run/chrony/chronyd.pid", F_OK); snprintf(server, sizeof(server), "chrony (/etc/chrony)"); last[0] = 0;
    } else if (settings_request("datetime\n", reply, sizeof(reply))) {
        char* z = strstr(reply, "zone="); char* nt = strstr(reply, "ntp="); char* s = strstr(reply, "server="); char* l = strstr(reply, "last=");
        if (z) { z += 5; size_t k = strcspn(z, " \n"); snprintf(current_zone, sizeof(current_zone), "%.*s", (int)k, z); }
        if (nt) ntp = nt[4] == '1';
        if (s && !typing_server) { s += 7; size_t k = strcspn(s, " \n"); snprintf(server, sizeof(server), "%.*s", (int)k, s); }
        if (l) { l += 5; snprintf(last, sizeof(last), "%.*s", (int)strcspn(l, "\n"), l); }
    }
}
static void enter(void) {
    if (!zone_count) { collect("/usr/share/zoneinfo", "", 0); qsort(zones, (size_t)zone_count, sizeof(char*), by_name); }
    refresh(); printf("[64] AURORA SETTINGS DATETIME zones=%d mode=%s zone=%s ntp=%d\n", zone_count, system_mode ? "timedatectl" : "desktop", current_zone, ntp); fflush(stdout);
}
static void run_system(const char* what, char* const args[]) {   /* timedatectl ARGS as root through the dialog */
    if (job > 0) return;
    pid_t pid = fork(); if (pid < 0) return;
    if (!pid) {
        char* argv[16]; int n = 0; argv[n++] = "/bin/aurora-app"; argv[n++] = "authenticate"; argv[n++] = "org.nexus.settings.datetime"; argv[n++] = "--app"; argv[n++] = "System Settings";
        argv[n++] = "--description"; argv[n++] = (char*)what; argv[n++] = "--"; argv[n++] = "/usr/bin/timedatectl"; for (int i = 0; args[i] && n < 15; i++) argv[n++] = args[i]; argv[n] = NULL;
        execv(argv[0], argv); _exit(127);
    }
    job = pid; snprintf(job_what, sizeof(job_what), "%s", what); settings_message("Waiting for authentication...");
}
static void request(const char* line) {
    char reply[256]; bool ok = settings_request(line, reply, sizeof(reply));
    settings_message(ok ? "Saved." : reply[0] ? reply : "The desktop refused the change.");
    printf("[64] AURORA SETTINGS DATETIME %s -> %s\n", line, ok ? "OK" : reply); fflush(stdout); refresh();
}
static void choose_zone(const char* z) {
    printf("[64] AURORA SETTINGS DATETIME zone choose %s\n", z); fflush(stdout);
    if (system_mode) { char* args[] = {"set-timezone", (char*)z, NULL}; run_system("set the time zone", args); }
    else { char line[200]; snprintf(line, sizeof(line), "set-datetime zone=%s\n", z); request(line); char tz[160]; snprintf(tz, sizeof(tz), ":%s", z); setenv("TZ", tz, 1); tzset(); }
    filter[0] = 0; match_count = 0; typing_filter = false;
}
static void toggle_ntp(void) {
    if (system_mode) { char* args[] = {"set-ntp", ntp ? "false" : "true", NULL}; run_system(ntp ? "turn off automatic time" : "turn on automatic time", args); return; }
    char line[200]; snprintf(line, sizeof(line), "set-datetime ntp=%d server=%s\n", !ntp, server); request(line);
}
static void set_manual(void) {
    struct tm tm = {0}; if (!strptime(manual, "%Y-%m-%d %H:%M", &tm)) { settings_message("Type the time as YYYY-MM-DD HH:MM."); return; }
    tm.tm_isdst = -1; time_t t = mktime(&tm); if (t == (time_t)-1) return;
    if (system_mode) { char text[40]; strftime(text, sizeof(text), "%Y-%m-%d %H:%M:00", &tm); char* args[] = {"set-time", text, NULL}; run_system("set the time", args); }
    else { char line[64]; snprintf(line, sizeof(line), "set-datetime time=%lld\n", (long long)t); request(line); }
    typing_manual = false;
}
static bool tick(void) {
    static time_t shown; time_t now = time(NULL); bool redraw = now != shown; shown = now;
    if (job > 0) { int status; if (waitpid(job, &status, WNOHANG) == job) { job = -1; bool ok = WIFEXITED(status) && !WEXITSTATUS(status);
        settings_message(ok ? "Done." : "Not changed."); printf("[64] AURORA SETTINGS DATETIME %s status=%d\n", job_what, WIFEXITED(status) ? WEXITSTATUS(status) : -1); fflush(stdout); refresh(); redraw = true; } }
    return redraw;
}
static void draw(int x, int y, int w, int h) {
    (void)h; page_y = y;
    appui_px_text(x + 20, y + 14, "Date & Time", APPUI_F_TITLE, APPUI_TEXT);
    time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm); char text[96];
    strftime(text, sizeof(text), "%A, %d %B %Y   %H:%M:%S", &tm); appui_px_text(x + 20, y + 52, text, APPUI_F_BOLD, APPUI_TEXT);
    appui_px_text(x + 20, y + 76, system_mode ? "Changes ask for an administrator (timedatectl, chrony)." : "Changes apply to this desktop (no root service on this system).", APPUI_F_SMALL, APPUI_SUBTLE);
    int ry = y + 108; appui_px_card(x + 16, ry, w - 32 < 620 ? w - 32 : 620, 76, 10, APPUI_PANEL);
    appui_px_text(x + 30, ry + 12, "Set time and date automatically", APPUI_F_BODY, APPUI_TEXT); appui_px_toggle(x + 560, ry + 8, ntp);
    appui_px_text(x + 30, ry + 44, "Server", APPUI_F_SMALL, APPUI_SUBTLE);
    if (system_mode) appui_px_text(x + 110, ry + 44, server, APPUI_F_SMALL, APPUI_TEXT); else { appui_px_field(x + 110, ry + 38, 300, 28, server, typing_server); appui_px_button(x + 420, ry + 38, 110, 28, "Sync Now", false); }
    if (last[0]) appui_px_text(x + 30, ry + 84, last, APPUI_F_SMALL, APPUI_SUBTLE);
    int zy = ry + 110; appui_px_text(x + 20, zy, "Time Zone", APPUI_F_BOLD, APPUI_TEXT); appui_px_text(x + 140, zy, current_zone[0] ? current_zone : "UTC", APPUI_F_BODY, APPUI_ACCENT);
    appui_px_field(x + 20, zy + 28, 400, 28, typing_filter || filter[0] ? filter : "Type a city or region", typing_filter);
    if (!zone_count) appui_px_text(x + 430, zy + 34, "No time zone data (tzdata) is installed.", APPUI_F_SMALL, APPUI_SUBTLE);
    for (int i = 0; i < match_count; i++) { appui_px_row(x + 20, zy + 62 + i * 26, 400, 24, false); appui_px_text(x + 30, zy + 65 + i * 26, zones[matches[i]], APPUI_F_SMALL, APPUI_TEXT); }
    int my = zy + 62 + (match_count ? match_count : 0) * 26 + 12;
    appui_px_text(x + 20, my + 6, "Set by hand", APPUI_F_SMALL, APPUI_SUBTLE); appui_px_field(x + 120, my, 200, 28, typing_manual || manual[0] ? manual : "YYYY-MM-DD HH:MM", typing_manual); appui_px_button(x + 330, my, 70, 28, "Set", false);
}
static void click(int x, int y) {
    int ay = page_y + y, ry = page_y + 108, zy = ry + 110, my = zy + 62 + match_count * 26 + 12;
    typing_filter = typing_server = typing_manual = false;
    if (ay >= ry + 8 && ay < ry + 36 && x >= 540 && x < 620) { toggle_ntp(); return; }
    if (!system_mode && ay >= ry + 38 && ay < ry + 66) { if (x >= 110 && x < 410) { typing_server = true; return; } if (x >= 420 && x < 530) { request("set-datetime sync\n"); return; } }
    if (ay >= zy + 28 && ay < zy + 56 && x >= 20 && x < 420) { typing_filter = true; return; }
    for (int i = 0; i < match_count; i++) if (ay >= zy + 62 + i * 26 && ay < zy + 86 + i * 26 && x >= 20 && x < 420) { choose_zone(zones[matches[i]]); return; }
    if (ay >= my && ay < my + 28) { if (x >= 120 && x < 320) typing_manual = true; else if (x >= 330 && x < 400) set_manual(); }
}
static void key(char k) {
    char* field = typing_filter ? filter : typing_server ? server : typing_manual ? manual : NULL; size_t cap = typing_filter ? sizeof(filter) : typing_server ? sizeof(server) : sizeof(manual);
    if (!field) return; size_t n = strlen(field);
    if (k == 27) { typing_filter = typing_server = typing_manual = false; return; }
    if (k == '\n') {
        if (typing_filter && match_count) choose_zone(zones[matches[0]]);
        else if (typing_server) { typing_server = false; char line[200]; snprintf(line, sizeof(line), "set-datetime ntp=%d server=%s\n", ntp, server); request(line); }
        else if (typing_manual) set_manual();
        return;
    }
    if (k == '\b') { if (n) field[n - 1] = 0; } else if ((unsigned char)k >= 32 && (unsigned char)k < 127 && n + 1 < cap) { field[n] = k; field[n + 1] = 0; }
    if (typing_filter) refilter();
}
const struct settings_page settings_datetime = {"datetime", "Date & Time", ICON_CLOCK, enter, draw, click, NULL, key, tick};
