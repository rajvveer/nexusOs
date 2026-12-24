/* System Settings > Date & Time: the clock, automatic time (NTP), the time zone, setting the time by hand.
 * ext4 installs (timedatectl + chrony, nexus-polkitd running): every change runs `timedatectl set-...` as root through the
 * authentication dialog (aurora-app authenticate org.nexus.settings.datetime -- /usr/bin/timedatectl ...).
 * Other desktops (FAT32 roots: no root process): the desktop does it (aurora_datetime.h: the user's time zone, SNTP, the
 * clock through the kernel's desktop-owner rule) through the control socket ("datetime" / "set-datetime").
 * Time zones are the files below /usr/share/zoneinfo (package tzdata): type to filter, click one to use it. */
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
#include <xkbcommon/xkbcommon-keysyms.h>
#include "aurora_settings.h"
#include "aurora_authdialog.h"
#include "aurora_ui.h"

#define ZONES 700
#define SHOWN 8
enum { NTP = 1, SYNC, SET, ZONE, FILTER, MATCH, SERVER, SAVE };
static char* zones[ZONES]; static int zone_count;
static char current_zone[128], saved_server[128], last[200]; static struct ui_edit filter, server; static bool ntp, system_mode, choosing; static int focus;
static int matches[SHOWN], match_count; static pid_t job = -1; static char job_what[80];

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
    match_count = 0; char want[64]; snprintf(want, sizeof(want), "%.63s", filter.text); for (char* c = want; *c; c++) if (*c == ' ') *c = '_';   /* New York is New_York */
    for (int i = 0; i < zone_count && match_count < SHOWN; i++) if (want[0] ? strcasestr(zones[i], want) != NULL : !strncmp(zones[i], current_zone, strcspn(current_zone, "/") + 1)) matches[match_count++] = i;
}
static void refresh(void) {
    system_mode = !access("/usr/bin/timedatectl", X_OK) && aurora_authz_available();
    char reply[512] = "";
    if (system_mode) {
        current_zone[0] = 0; char link[PATH_MAX]; ssize_t n = readlink("/etc/localtime", link, sizeof(link) - 1);
        if (n > 0) { link[n] = 0; char* z = strstr(link, "zoneinfo/"); snprintf(current_zone, sizeof(current_zone), "%s", z ? z + 9 : link); }
        else { FILE* f = fopen("/etc/timezone", "re"); if (f) { if (fgets(current_zone, sizeof(current_zone), f)) current_zone[strcspn(current_zone, "\n")] = 0; fclose(f); } }
        if (!current_zone[0]) strcpy(current_zone, "Etc/UTC");
        ntp = !access("/run/chrony/chronyd.pid", F_OK); last[0] = 0;
    } else if (settings_request("datetime\n", reply, sizeof(reply))) {
        char* z = strstr(reply, "zone="); char* nt = strstr(reply, "ntp="); char* s = strstr(reply, "server="); char* l = strstr(reply, "last=");
        if (z) { z += 5; size_t k = strcspn(z, " \n"); snprintf(current_zone, sizeof(current_zone), "%.*s", (int)k, z); }
        if (nt) ntp = nt[4] == '1';
        if (s && focus != SERVER) { s += 7; snprintf(saved_server, sizeof(saved_server), "%.*s", (int)strcspn(s, " \n"), s); ui_edit_set(&server, saved_server); }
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
    job = pid; snprintf(job_what, sizeof(job_what), "%s", what); 
}
static void request(const char* line) {
    char reply[256]; bool ok = settings_request(line, reply, sizeof(reply));
    if (!ok) settings_message(reply[0] ? reply : "The desktop refused the change");
    printf("[64] AURORA SETTINGS DATETIME %s -> %s\n", line, ok ? "OK" : reply); fflush(stdout); refresh();
}
static void choose_zone(const char* z) {
    printf("[64] AURORA SETTINGS DATETIME zone choose %s\n", z); fflush(stdout);
    if (system_mode) { char* args[] = {"set-timezone", (char*)z, NULL}; run_system("set the time zone", args); }
    else { char line[200]; snprintf(line, sizeof(line), "set-datetime zone=%s\n", z); request(line); char tz[160]; snprintf(tz, sizeof(tz), ":%s", z); setenv("TZ", tz, 1); tzset(); }
    ui_edit_set(&filter, ""); choosing = false; focus = 0;
}
static void toggle_ntp(void) {
    if (system_mode) { char* args[] = {"set-ntp", ntp ? "false" : "true", NULL}; run_system(ntp ? "turn off automatic time" : "turn on automatic time", args); return; }
    char line[200]; snprintf(line, sizeof(line), "set-datetime ntp=%d server=%s\n", !ntp, server.text[0] ? server.text : saved_server); request(line);
}
static void set_manual(const char* manual) {
    if (!manual) return; struct tm tm = {0}; if (!strptime(manual, "%Y-%m-%d %H:%M", &tm)) { settings_message("Type it like 2027-01-31 18:05"); return; }
    tm.tm_isdst = -1; time_t t = mktime(&tm); if (t == (time_t)-1) return;
    if (system_mode) { char text[40]; strftime(text, sizeof(text), "%Y-%m-%d %H:%M:00", &tm); char* args[] = {"set-time", text, NULL}; run_system("set the time", args); }
    else { char line[64]; snprintf(line, sizeof(line), "set-datetime time=%lld\n", (long long)t); request(line); }
}
static bool tick(void) {
    static time_t shown; time_t now = time(NULL); bool redraw = now != shown; shown = now;
    if (job > 0) { int status; if (waitpid(job, &status, WNOHANG) == job) { job = -1; bool ok = WIFEXITED(status) && !WEXITSTATUS(status);
        settings_message(ok ? "Changed" : "Not changed"); printf("[64] AURORA SETTINGS DATETIME %s status=%d\n", job_what, WIFEXITED(status) ? WEXITSTATUS(status) : -1); fflush(stdout); refresh(); redraw = true; } }
    return redraw;
}
/* "Asia/Kolkata" -> "Kolkata", "Asia, UTC+05:30" */
static void zone_text(const char* zone, char* city, size_t city_size, char* where, size_t where_size) {
    const char* leaf = strrchr(zone, '/'); snprintf(city, city_size, "%s", leaf ? leaf + 1 : zone[0] ? zone : "UTC"); for (char* c = city; *c; c++) if (*c == '_') *c = ' ';
    snprintf(where, where_size, "%.*s", leaf ? (int)(leaf - zone) : 0, zone); for (char* c = where; *c; c++) if (*c == '_') *c = ' ';
}
static int draw(int x, int y, int w) {
    time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm); char text[160], city[80], where[80], offset[24]; long o = tm.tm_gmtoff / 60; snprintf(offset, sizeof(offset), "UTC%c%02ld:%02ld", o < 0 ? '-' : '+', labs(o) / 60, labs(o) % 60);
    ui_card(x, y, w, 104); strftime(text, sizeof(text), "%H:%M", &tm); int end = ui_txt(x + 22, y + 44, text, 40, 1, UI_TEXT); strftime(text, sizeof(text), "%S", &tm); ui_txt(end + 8, y + 52, text, 18, 0, UI_FAINT); strftime(text, sizeof(text), "%A, %d %B %Y", &tm); ui_txt(x + 22, y + 82, text, 13, 0, UI_SUB); y += 104 + SET_GAP;
    int rows = 1 + (!system_mode && ntp) + !ntp, top = y; ui_card(x, y, w, rows * SET_ROW); set_row(x, y, w, SET_ROW, "Set the time from the internet", !last[0] ? NULL : strcmp(last, "never") ? last : "It has not been set this way yet", 60); ui_switch(UI_ID(NTP, 0), x + w - 54, y + 14, ntp, job > 0 ? UI_OFF : 0); y += SET_ROW;
    if (!system_mode && ntp) { set_line(x, y, w); bool changed = strcmp(server.text, saved_server) != 0; const char* label = changed ? "Save" : "Set now"; int bw = 84; set_row(x, y, w, SET_ROW, "Time server", NULL, 330); ui_button(UI_ID(changed ? SAVE : SYNC, 0), x + w - 16 - bw, y + 10, bw, 30, label, G_NONE, changed ? UI_PRIMARY : 0); ui_entry(UI_ID(SERVER, 0), x + w - 16 - bw - 8 - 230, y + 9, 230, 32, &server, focus == SERVER, "pool.ntp.org", G_NONE, 0); y += SET_ROW; }
    if (!ntp) { set_line(x, y, w); set_row(x, y, w, SET_ROW, "Set it by hand", NULL, 110); ui_button(UI_ID(SET, 0), x + w - 16 - 90, y + 10, 90, 30, "Change...", G_NONE, 0); y += SET_ROW; } (void)top; y += SET_GAP;
    y = set_head(x, y, w, "Time zone", NULL); zone_text(current_zone, city, sizeof(city), where, sizeof(where)); snprintf(text, sizeof(text), "%s%s%s", where, where[0] ? ", " : "", offset); ui_card(x, y, w, SET_ROW + (choosing ? 52 + (match_count ? match_count : 1) * 38 + 8 : 0));
    set_badge(x + 16, y + 11, 28, G_GLOBE, 0x30B0C7); set_row(x + 40, y, w - 40, SET_ROW, city, text, 110); ui_button(UI_ID(ZONE, 0), x + w - 16 - 90, y + 10, 90, 30, choosing ? "Close" : "Change...", G_NONE, zone_count ? 0 : UI_OFF); y += SET_ROW;
    if (choosing) {
        set_line(x, y, w); ui_entry(UI_ID(FILTER, 0), x + 16, y + 10, w - 32, 34, &filter, focus == FILTER, "City or region", G_SEARCH, 0); y += 52; if (!match_count) { ui_txt(x + 20, y + 19, "No place with that name", 13, 0, UI_FAINT); y += 38; }
        for (int i = 0; i < match_count; i++, y += 38) { const char* z = zones[matches[i]]; zone_text(z, city, sizeof(city), where, sizeof(where)); ui_row(UI_ID(MATCH, i), x + 8, y, w - 16, 36, !strcmp(z, current_zone)); int at = ui_txt(x + 20, y + 18, city, 14, 0, UI_TEXT); ui_txt_fit(at + 10, y + 18, x + w - 50 - at, where, 12, 0, UI_FAINT); if (!strcmp(z, current_zone)) ui_glyph(G_CHECK, x + w - 40, y + 10, 16, ui_shade(ui_accent, 20)); }
        y += 8;
    }
    if (!zone_count) y = set_note(x, y + 14, w, G_INFO, UI_ORANGE, "The list of time zones is not installed (package tzdata).");
    return set_note(x, y + 14, w, G_INFO, UI_FAINT, system_mode ? "Changes need an administrator's password." : "Programs that are already open keep the old time zone until they are started again.");
}
static void click(int id, int x, int y) {
    (void)y; int kind = UI_KIND(id), i = UI_INDEX(id); focus = kind == FILTER || kind == SERVER ? kind : 0;
    switch (kind) {
    case NTP: if (job <= 0) toggle_ntp(); break; case SYNC: request("set-datetime sync\n"); break; case SAVE: { char line[1100]; snprintf(line, sizeof(line), "set-datetime ntp=1 server=%s\n", server.text); request(line); break; }
    case SET: { char text[40]; time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm); strftime(text, sizeof(text), "%Y-%m-%d %H:%M", &tm); ui_ask_text("Set the clock", "Year-month-day hour:minute", text, "Set", -1, set_manual); break; }
    case ZONE: choosing = !choosing; ui_edit_set(&filter, ""); focus = choosing ? FILTER : 0; refilter(); break; case MATCH: if (i < match_count) choose_zone(zones[matches[i]]); break;
    case FILTER: ui_edit_click(&filter, id, x); break; case SERVER: ui_edit_click(&server, id, x); break; default: break;
    }
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (!focus) return false; bool enter = sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter;
    if (sym == XKB_KEY_Escape) { if (focus == SERVER) ui_edit_set(&server, saved_server); else choosing = false; focus = 0; return true; }
    if (focus == FILTER) { if (enter) { if (match_count) choose_zone(zones[matches[0]]); return true; } if (!ui_edit_key(&filter, sym, mods, utf8)) return false; refilter(); return true; }
    if (enter) { click(UI_ID(SAVE, 0), 0, 0); return true; } return ui_edit_key(&server, sym, mods, utf8);
}
const struct settings_page settings_datetime = {"datetime", "Date & Time", G_CLOCK, 0xFF9F0A, "clock time zone ntp internet hour date", enter, NULL, draw, NULL, click, NULL, key, tick};
