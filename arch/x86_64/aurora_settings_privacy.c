/* System Settings > Privacy: Screen recording - which programs may capture the screen and windows directly
 * (Aurora's capture protocols, aurora_screencopy.h). Built in: Screenshot and screen sharing through the desktop portal
 * (which asks every time). Further programs are allowed by their absolute path (~/.aurora/screen-capture.conf,
 * "allow=PATH" lines; Aurora checks it whenever a program connects); a change applies to the program's next start. */
#define _GNU_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "aurora_settings.h"
#include "aurora_screencopy.h"
#include "aurora_ui.h"

#define MAX_ALLOWED 32
static char allowed[MAX_ALLOWED][PATH_MAX]; static int allowed_count; enum { REMOVE = 1, ALLOW, DEVICE };
/* Microphone and camera: the programs Aurora saw using them, each with a switch (aurora_appvolume.c:
 * "privacy" / "set-privacy"; a denied recorder hears silence, a denied program cannot open a camera: the kernel refuses it). */
struct device_app { char kind[12], app[64]; bool allow; };
static struct device_app device_apps[32]; static int device_count;
static void load_devices(void) {
    char reply[4096]; device_count = 0; if (!settings_request("privacy\n", reply, sizeof(reply))) return;
    for (char* save = NULL, *l = strtok_r(reply, "\n", &save); l && device_count < 32; l = strtok_r(NULL, "\n", &save)) {
        struct device_app* d = &device_apps[device_count]; int allow;
        if (sscanf(l, "%11s app=%63s allow=%d", d->kind, d->app, &allow) == 3 && (!strcmp(d->kind, "microphone") || !strcmp(d->kind, "camera"))) { d->allow = allow; device_count++; }
    }
}

static bool conf_path(char* out, size_t size) {
    const char* home = getenv("HOME"); return home && home[0] == '/' && (size_t)snprintf(out, size, "%s/%s", home, AURORA_CAPTURE_CONF) < size;
}
static void load(void) {
    char path[PATH_MAX], line[PATH_MAX + 16]; allowed_count = 0;
    if (!conf_path(path, sizeof(path))) return;
    FILE* f = fopen(path, "re"); if (!f) return;
    while (fgets(line, sizeof(line), f) && allowed_count < MAX_ALLOWED) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "allow=/", 7)) snprintf(allowed[allowed_count++], PATH_MAX, "%s", line + 6);
    }
    fclose(f);
}
static bool save(void) {
    char path[PATH_MAX], tmp[PATH_MAX + 8]; if (!conf_path(path, sizeof(path))) return false;
    { char dir[PATH_MAX]; snprintf(dir, sizeof(dir), "%s", path); char* slash = strrchr(dir, '/'); if (slash) { *slash = 0; mkdir(dir, 0700); } }
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE* f = fopen(tmp, "we"); if (!f) return false;
    fputs("# System Settings > Privacy > Screen recording\n", f);
    for (int i = 0; i < allowed_count; i++) fprintf(f, "allow=%s\n", allowed[i]);
    if (fclose(f) || rename(tmp, path)) { unlink(tmp); return false; }
    return true;
}
static void enter(void) { load(); load_devices(); }
static int draw(int x, int y, int w) {
    static const char* const kinds[] = {"microphone", "camera"}; static const char* const titles[] = {"Microphone", "Camera"};
    for (int k = 0; k < 2; k++) {
        int rows = 0; for (int i = 0; i < device_count; i++) rows += !strcmp(device_apps[i].kind, kinds[k]); y = set_head(x, y, w, titles[k], k ? NULL : "Programs that have used it. A program that is switched off hears silence."); ui_card(x, y, w, (rows ? rows : 1) * SET_ROW); int row = 0;
        if (!rows) { ui_txt(x + 16, y + SET_ROW / 2, k ? "No program has used a camera yet" : "No program has used the microphone yet", 13, 0, UI_FAINT); y += SET_ROW; }
        for (int i = 0; i < device_count; i++) if (!strcmp(device_apps[i].kind, kinds[k])) { if (row++) set_line(x + 40, y, w - 40); set_badge(x + 16, y + 11, 28, k ? G_VIDEO : G_MIC, k ? 0x30D158 : 0xFF9F0A); set_row(x + 40, y, w - 40, SET_ROW, device_apps[i].app, NULL, 60); ui_switch(UI_ID(DEVICE, i), x + w - 54, y + 14, device_apps[i].allow, 0); y += SET_ROW; }
        y += SET_GAP;
    }
    y = set_head(x, y, w, "Screen recording", "Sharing in a browser and Screenshot ask you or are started by you. Programs listed here may record the screen without asking; the menu bar shows when it happens.");
    ui_card(x, y, w, (allowed_count ? allowed_count : 1) * SET_ROW); if (!allowed_count) { ui_txt(x + 16, y + SET_ROW / 2, "No other program is allowed", 13, 0, UI_FAINT); y += SET_ROW; }
    for (int i = 0; i < allowed_count; i++, y += SET_ROW) { const char* leaf = strrchr(allowed[i], '/'); if (i) set_line(x, y, w); set_row(x, y, w, SET_ROW, leaf ? leaf + 1 : allowed[i], allowed[i], 50); ui_icon_button(UI_ID(REMOVE, i), x + w - 46, y + 10, 30, G_CLOSE, 0, "Take the permission back"); }
    y += 14; int bw = ui_button_w("Allow a program", G_PLUS); ui_button(UI_ID(ALLOW, 0), x, y, bw, 32, "Allow a program", G_PLUS, 0); return y + 32;
}
static void allow(const char* typed) {
    if (!typed) return; char real[PATH_MAX]; struct stat st;
    if (typed[0] != '/' || !realpath(typed, real) || stat(real, &st) || !S_ISREG(st.st_mode) || access(real, X_OK)) { settings_message("There is no program at that path"); return; }
    for (int i = 0; i < allowed_count; i++) if (!strcmp(allowed[i], real)) { settings_message("That program is allowed already"); return; }
    if (allowed_count == MAX_ALLOWED) { settings_message("The list is full"); return; }
    snprintf(allowed[allowed_count++], PATH_MAX, "%s", real); printf("[64] AURORA PRIVACY screen recording allowed %s\n", real); fflush(stdout); settings_message(save() ? "It may record from its next start" : "This could not be saved");
}
static void click(int id, int x, int y) {
    (void)x; (void)y; int i = UI_INDEX(id);
    if (UI_KIND(id) == ALLOW) ui_ask_text("Allow a program", "The full path of the program that may record the screen without asking.", "/usr/bin/", "Allow", 0, allow);
    else if (UI_KIND(id) == REMOVE && i < allowed_count) { printf("[64] AURORA PRIVACY screen recording removed %s\n", allowed[i]); fflush(stdout); memmove(allowed[i], allowed[i + 1], (size_t)(allowed_count - i - 1) * sizeof(allowed[0])); allowed_count--; settings_message(save() ? "It can no longer record the screen" : "This could not be saved"); }
    else if (UI_KIND(id) == DEVICE && i < device_count) {
        struct device_app* d = &device_apps[i]; char line[160], reply[256]; snprintf(line, sizeof(line), "set-privacy kind=%s app=%s allow=%d\n", d->kind, d->app, !d->allow); bool ok = settings_request(line, reply, sizeof(reply)); if (ok) d->allow = !d->allow; else settings_message("This could not be changed");
        printf("[64] AURORA PRIVACY settings %s %s allow=%d ok=%d\n", d->kind, d->app, d->allow, ok); fflush(stdout);
    }
}
const struct settings_page settings_privacy = {"privacy", "Privacy", G_SHIELD, 0x5E5CE6, "security microphone camera screen recording permission", enter, NULL, draw, NULL, click, NULL, NULL, NULL};
