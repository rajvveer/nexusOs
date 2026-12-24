/* Settings > Privacy & Security: Screen Recording - which programs may capture the screen and windows directly
 * (Aurora's capture protocols, aurora_screencopy.h). Built in: Screenshot and screen sharing through the desktop portal
 * (which asks every time). Further programs are allowed by their absolute path (~/.aurora/screen-capture.conf,
 * "allow=PATH" lines; Aurora checks it whenever a program connects). Type a path and press Enter to allow it, click
 * "Remove" to take the permission back; the change applies to the program's next start. */
#define _GNU_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "aurora_settings.h"
#include "aurora_screencopy.h"
#include "../../kernel/macui.h"
#include "../../kernel/appui.h"

#define MAX_ALLOWED 32
static char allowed[MAX_ALLOWED][PATH_MAX]; static int allowed_count, list_y, page_y;
static char typed[PATH_MAX]; static bool typing;
/* Microphone and Camera (desk3 round 2): the programs Aurora saw using them, each with a switch (aurora_appvolume.c:
 * "privacy" / "set-privacy"; a denied recorder hears silence, a denied program cannot open a camera: the kernel refuses it, desk3b). */
struct device_app { char kind[12], app[64]; bool allow; };
static struct device_app device_apps[32]; static int device_count, devices_y;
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
    fputs("# System Settings > Privacy & Security > Screen Recording\n", f);
    for (int i = 0; i < allowed_count; i++) fprintf(f, "allow=%s\n", allowed[i]);
    if (fclose(f) || rename(tmp, path)) { unlink(tmp); return false; }
    return true;
}
static void enter(void) { load(); load_devices(); typing = false; typed[0] = 0; }
static void draw(int x, int y, int w, int h) {
    (void)h; page_y = y;
    appui_px_text(x + 20, y + 14, "Privacy & Security", APPUI_F_TITLE, APPUI_TEXT);
    appui_px_text(x + 20, y + 56, "Screen Recording", APPUI_F_BOLD, APPUI_TEXT);
    appui_px_text(x + 20, y + 80, "These programs may record the screen and windows directly. Screenshot and screen sharing", APPUI_F_SMALL, APPUI_SUBTLE);
    appui_px_text(x + 20, y + 98, "in browsers (which asks you every time) are always allowed. The menu bar shows when it happens.", APPUI_F_SMALL, APPUI_SUBTLE);
    list_y = y + 126;
    if (!allowed_count) appui_px_text(x + 28, list_y + 7, "No other program is allowed.", APPUI_F_BODY, APPUI_SUBTLE);
    for (int i = 0; i < allowed_count; i++) {
        int ry = list_y + i * 34; appui_px_row(x + 16, ry, w - 32 < 600 ? w - 32 : 600, 30, false);
        appui_px_text(x + 28, ry + 7, allowed[i], APPUI_F_BODY, APPUI_TEXT); appui_px_text_r(x + 600, ry + 7, "Remove", APPUI_F_SMALL, APPUI_ACCENT);
    }
    int fy = list_y + (allowed_count ? allowed_count : 1) * 34 + 16;
    appui_px_text(x + 20, fy + 6, "Allow:", APPUI_F_BODY, APPUI_SUBTLE);
    appui_px_field(x + 80, fy, 440, 28, typed[0] || typing ? typed : "/path/to/program", typing);
    devices_y = fy + 48; int dy = devices_y;
    static const char* const kinds[] = {"microphone", "camera"}; static const char* const titles[] = {"Microphone", "Camera"};
    for (int k = 0; k < 2; k++) {
        appui_px_text(x + 20, dy, titles[k], APPUI_F_BOLD, APPUI_TEXT); dy += 26; int shown = 0;
        for (int i = 0; i < device_count; i++) if (!strcmp(device_apps[i].kind, kinds[k])) {
            appui_px_row(x + 16, dy, w - 32 < 600 ? w - 32 : 600, 30, false); appui_px_text(x + 28, dy + 7, device_apps[i].app, APPUI_F_BODY, APPUI_TEXT);
            appui_px_toggle(x + 540, dy + 3, device_apps[i].allow); dy += 34; shown++; }
        if (!shown) { appui_px_text(x + 28, dy + 4, k ? "No program has used a camera yet." : "No program has used the microphone yet.", APPUI_F_SMALL, APPUI_SUBTLE); dy += 26; }
        dy += 10;
    }
}
static void click(int x, int y) {
    int absolute = page_y + y;
    int row = (absolute - list_y) / 34;
    if (absolute >= list_y && row < allowed_count && x >= 520 && x <= 610) {
        printf("[64] AURORA PRIVACY screen recording removed %s\n", allowed[row]); fflush(stdout);
        memmove(allowed[row], allowed[row + 1], (size_t)(allowed_count - row - 1) * sizeof(allowed[0])); allowed_count--;
        settings_message(save() ? "Removed. The program can no longer record the screen." : "Could not save the setting.");
        return;
    }
    int fy = list_y + (allowed_count ? allowed_count : 1) * 34 + 16 - page_y;
    typing = y >= fy && y < fy + 28 && x >= 80 && x < 520;
    int dy = devices_y; static const char* const kinds[] = {"microphone", "camera"};   /* the switches of Microphone / Camera */
    for (int k = 0; k < 2; k++) {
        dy += 26; int shown = 0;
        for (int i = 0; i < device_count; i++) if (!strcmp(device_apps[i].kind, kinds[k])) {
            if (absolute >= dy && absolute < dy + 30 && x >= 520 && x < 620) {
                char line[160], reply[256]; snprintf(line, sizeof(line), "set-privacy kind=%s app=%s allow=%d\n", kinds[k], device_apps[i].app, !device_apps[i].allow);
                bool ok = settings_request(line, reply, sizeof(reply)); if (ok) device_apps[i].allow = !device_apps[i].allow;
                printf("[64] AURORA PRIVACY settings %s %s allow=%d ok=%d\n", kinds[k], device_apps[i].app, device_apps[i].allow, ok); fflush(stdout);
                settings_message(ok ? (device_apps[i].allow ? "Allowed." : "Turned off: the program can no longer use it.") : "Could not change the setting."); return; }
            dy += 34; shown++; }
        if (!shown) dy += 26;
        dy += 10;
    }
}
static void key(char k) {
    if (!typing) return;
    size_t n = strlen(typed);
    if (k == '\b') { if (n) typed[n - 1] = 0; return; }
    if (k == 27) { typing = false; typed[0] = 0; return; }
    if (k == '\n') {
        char real[PATH_MAX]; struct stat st;
        if (typed[0] != '/' || !realpath(typed, real) || stat(real, &st) || !S_ISREG(st.st_mode) || access(real, X_OK)) { settings_message("Type the absolute path of an installed program."); return; }
        for (int i = 0; i < allowed_count; i++) if (!strcmp(allowed[i], real)) { settings_message("That program is already allowed."); return; }
        if (allowed_count == MAX_ALLOWED) { settings_message("Too many programs."); return; }
        snprintf(allowed[allowed_count++], PATH_MAX, "%s", real);
        printf("[64] AURORA PRIVACY screen recording allowed %s\n", real); fflush(stdout);
        settings_message(save() ? "Allowed from the program's next start." : "Could not save the setting.");
        typed[0] = 0; typing = false; return;
    }
    if ((unsigned char)k >= 32 && (unsigned char)k < 127 && n + 1 < sizeof(typed)) { typed[n] = k; typed[n + 1] = 0; }
}
const struct settings_page settings_privacy = {"privacy", "Privacy & Security", ICON_SETTINGS, enter, draw, click, NULL, key, NULL};
