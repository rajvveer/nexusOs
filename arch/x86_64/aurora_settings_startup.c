/* Settings > Login Items: what starts with the session (XDG autostart, run by Aurora: aurora_autostart.c).
 * Lists ~/.config/autostart and /etc/xdg/autostart; the switch writes the user's copy with Hidden=true/false (a system
 * item is turned off by a user copy), Remove deletes the user's file, and "Add" offers Aurora's applications and the
 * installed ones (/usr/share/applications) one after another. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "aurora_settings.h"
#include "../../kernel/macui.h"
#include "../../kernel/appui.h"

struct item { char file[NAME_MAX + 1], name[96], exec[512]; bool enabled, user, system; };
static struct item items[32]; static int item_count, page_y;
static const struct { const char* name; const char* exec; } BUILTIN[] = {
    {"Notes", "/bin/aurora-app notes"}, {"Text Editor", "/bin/aurora-app textedit"}, {"Terminal", "/bin/aurora-app terminal"}, {"Files", "/bin/aurora-app files"},
    {"Calculator", "/bin/aurora-app calculator"}, {"Activity Monitor", "/bin/aurora-app activity"}, {"Media Player", "/bin/aurora-app player"},
};
static struct item offers[48]; static int offer_count, offer_at;
static const char* home(void) { const char* h = getenv("HOME"); return h && h[0] == '/' ? h : "/home/nexus"; }
static bool parse(const char* path, struct item* it) {
    FILE* f = fopen(path, "re"); if (!f) return false; char line[1024]; bool entry = false; it->enabled = true; it->name[0] = it->exec[0] = 0;
    while (fgets(line, sizeof(line), f)) { line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '[') { entry = !strcmp(line, "[Desktop Entry]"); continue; } if (!entry) continue;
        if (!strncmp(line, "Name=", 5) && !it->name[0]) snprintf(it->name, sizeof(it->name), "%s", line + 5);
        else if (!strncmp(line, "Exec=", 5)) snprintf(it->exec, sizeof(it->exec), "%s", line + 5);
        else if (!strcmp(line, "Hidden=true") || !strcmp(line, "X-GNOME-Autostart-enabled=false")) it->enabled = false; }
    fclose(f); return it->exec[0] != 0;
}
static void load(void) {
    item_count = 0; char user_dir[PATH_MAX]; snprintf(user_dir, sizeof(user_dir), "%s/.config/autostart", home());
    const char* dirs[2] = {user_dir, "/etc/xdg/autostart"};
    for (int d = 0; d < 2; d++) {
        DIR* dir = opendir(dirs[d]); if (!dir) continue; struct dirent* e;
        while ((e = readdir(dir)) && item_count < 32) {
            size_t n = strlen(e->d_name); if (n < 9 || strcmp(e->d_name + n - 8, ".desktop")) continue;
            int found = -1; for (int i = 0; i < item_count; i++) if (!strcmp(items[i].file, e->d_name)) found = i;
            if (found >= 0) { items[found].system = true; continue; }
            struct item it = {0}; char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/%s", dirs[d], e->d_name);
            if (!parse(path, &it)) continue;
            snprintf(it.file, sizeof(it.file), "%s", e->d_name); it.user = d == 0; it.system = d == 1; items[item_count++] = it;
        }
        closedir(dir);
    }
}
static void load_offers(void) {
    offer_count = 0;
    for (unsigned i = 0; i < sizeof(BUILTIN) / sizeof(*BUILTIN); i++) { struct item* o = &offers[offer_count++]; memset(o, 0, sizeof(*o)); snprintf(o->name, sizeof(o->name), "%s", BUILTIN[i].name); snprintf(o->exec, sizeof(o->exec), "%s", BUILTIN[i].exec);
        snprintf(o->file, sizeof(o->file), "nexus-%s.desktop", strrchr(BUILTIN[i].exec, ' ') + 1); }
    DIR* dir = opendir("/usr/share/applications"); struct dirent* e;
    while (dir && (e = readdir(dir)) && offer_count < 48) {
        size_t n = strlen(e->d_name); if (n < 9 || strcmp(e->d_name + n - 8, ".desktop") || !strncmp(e->d_name, "nexus-", 6)) continue;
        struct item o = {0}; char path[PATH_MAX]; snprintf(path, sizeof(path), "/usr/share/applications/%s", e->d_name);
        if (parse(path, &o)) { snprintf(o.file, sizeof(o.file), "%s", e->d_name); offers[offer_count++] = o; }
    }
    if (dir) closedir(dir); if (offer_at >= offer_count) offer_at = 0;
}
static bool write_item(const struct item* it) {
    char dir[PATH_MAX], path[PATH_MAX], tmp[PATH_MAX + 8]; snprintf(dir, sizeof(dir), "%s/.config", home()); mkdir(dir, 0700);
    snprintf(dir, sizeof(dir), "%s/.config/autostart", home()); mkdir(dir, 0700);
    snprintf(path, sizeof(path), "%s/%s", dir, it->file); snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE* f = fopen(tmp, "we"); if (!f) return false;
    fprintf(f, "[Desktop Entry]\nType=Application\nName=%s\nExec=%s\nHidden=%s\nX-GNOME-Autostart-enabled=%s\n", it->name, it->exec, it->enabled ? "false" : "true", it->enabled ? "true" : "false");
    if (fclose(f) || rename(tmp, path)) { unlink(tmp); return false; } return true;
}
static void enter(void) { load(); load_offers(); }
static void draw(int x, int y, int w, int h) {
    (void)h; page_y = y; int cw = w - 32 < 620 ? w - 32 : 620;
    appui_px_text(x + 20, y + 14, "Login Items", APPUI_F_TITLE, APPUI_TEXT);
    appui_px_text(x + 20, y + 50, "These open when you log in.", APPUI_F_SMALL, APPUI_SUBTLE);
    if (!item_count) appui_px_text(x + 30, y + 86, "Nothing opens at login.", APPUI_F_BODY, APPUI_SUBTLE);
    for (int i = 0; i < item_count; i++) {
        int ry = y + 76 + i * 40; appui_px_card(x + 16, ry, cw, 34, 8, APPUI_PANEL);
        appui_px_text(x + 30, ry + 8, items[i].name[0] ? items[i].name : items[i].file, APPUI_F_BODY, APPUI_TEXT);
        if (items[i].user && !items[i].system) appui_px_text_r(x + 16 + cw - 80, ry + 9, "Remove", APPUI_F_SMALL, APPUI_ACCENT);
        appui_px_toggle(x + 16 + cw - 64, ry + 4, items[i].enabled);
    }
    int ay = y + 76 + (item_count ? item_count : 1) * 40 + 16;
    if (offer_count) { char text[160]; snprintf(text, sizeof(text), "Add: %s", offers[offer_at].name); appui_px_card(x + 16, ay, 340, 32, 8, APPUI_PANEL); appui_px_text(x + 28, ay + 7, text, APPUI_F_BODY, APPUI_TEXT);
        appui_px_button(x + 366, ay + 1, 60, 30, "Next", false); appui_px_button(x + 432, ay + 1, 60, 30, "Add", true); }
}
static void click(int x, int y) {
    int ay = page_y + y, cw = 620;
    for (int i = 0; i < item_count; i++) {
        int ry = page_y + 76 + i * 40; if (ay < ry || ay >= ry + 34) continue;
        if (x >= 16 + cw - 64) { items[i].enabled = !items[i].enabled; bool ok = write_item(&items[i]); settings_message(ok ? "Saved." : "Could not save."); printf("[64] AURORA SETTINGS LOGIN %s %s ok=%d\n", items[i].enabled ? "enabled" : "disabled", items[i].file, ok); fflush(stdout); load(); return; }
        if (x >= 16 + cw - 140 && items[i].user && !items[i].system) { char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/.config/autostart/%s", home(), items[i].file); bool ok = !unlink(path);
            printf("[64] AURORA SETTINGS LOGIN removed %s ok=%d\n", items[i].file, ok); fflush(stdout); settings_message(ok ? "Removed." : strerror(errno)); load(); return; }
        return;
    }
    int oy = page_y + 76 + (item_count ? item_count : 1) * 40 + 16;
    if (ay >= oy && ay < oy + 32 && offer_count) {
        if (x >= 366 && x < 426) { offer_at = (offer_at + 1) % offer_count; return; }
        if (x >= 432 && x < 492) { struct item it = offers[offer_at]; it.enabled = true; bool ok = write_item(&it); printf("[64] AURORA SETTINGS LOGIN added %s exec=%s ok=%d\n", it.file, it.exec, ok); fflush(stdout); settings_message(ok ? "Added: it opens at your next login." : "Could not save."); load(); }
    }
}
const struct settings_page settings_startup = {"startup", "Login Items", ICON_TASKS, enter, draw, click, NULL, NULL, NULL};
