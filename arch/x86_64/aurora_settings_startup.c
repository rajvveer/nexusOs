/* System Settings > Login Items: what starts with the session (XDG autostart, run by Aurora: aurora_autostart.c).
 * Lists ~/.config/autostart and /etc/xdg/autostart; the switch writes the user's copy with Hidden=true/false (a system
 * item is turned off by a user copy), the cross deletes the user's file, and "Add a program" lists Aurora's applications
 * and the installed ones (/usr/share/applications). */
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
#include "aurora_ui.h"

struct item { char file[NAME_MAX + 1], name[96], exec[512]; bool enabled, user, system; };
enum { TOGGLE = 1, REMOVE, ADD_OPEN, ADD };
static struct item items[32]; static int item_count; static bool adding;
static const struct { const char* name; const char* exec; } BUILTIN[] = {
    {"Notes", "/bin/aurora-app notes"}, {"Terminal", "/bin/aurora-app terminal"}, {"Files", "/bin/aurora-app files"},
    {"Calculator", "/bin/aurora-app calculator"}, {"Activity Monitor", "/bin/aurora-app monitor"}, {"Media Player", "/bin/aurora-app player"},
};
static struct item offers[48]; static int offer_count;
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
    if (dir) closedir(dir);
}
static bool write_item(const struct item* it) {
    char dir[PATH_MAX], path[PATH_MAX], tmp[PATH_MAX + 8]; snprintf(dir, sizeof(dir), "%s/.config", home()); mkdir(dir, 0700);
    snprintf(dir, sizeof(dir), "%s/.config/autostart", home()); mkdir(dir, 0700);
    snprintf(path, sizeof(path), "%s/%s", dir, it->file); snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE* f = fopen(tmp, "we"); if (!f) return false;
    fprintf(f, "[Desktop Entry]\nType=Application\nName=%s\nExec=%s\nHidden=%s\nX-GNOME-Autostart-enabled=%s\n", it->name, it->exec, it->enabled ? "false" : "true", it->enabled ? "true" : "false");
    if (fclose(f) || rename(tmp, path)) { unlink(tmp); return false; } return true;
}
static void enter(void) { load(); load_offers(); adding = false; }
static bool listed(const struct item* o) { for (int i = 0; i < item_count; i++) if (!strcmp(items[i].file, o->file)) return true; return false; }
static const char* program_of(const char* exec) { static char text[200]; snprintf(text, sizeof(text), "%.199s", exec); char* cut = strstr(text, " %"); if (cut) *cut = 0; return text; }
static int draw(int x, int y, int w) {
    y = set_head(x, y, w, "Opens when you log in", NULL); if (!item_count) { ui_card(x, y, w, SET_ROW); ui_txt(x + 16, y + SET_ROW / 2, "Nothing yet", 14, 0, UI_FAINT); y += SET_ROW; } else ui_card(x, y, w, item_count * SET_ROW);
    for (int i = 0; i < item_count; i++, y += SET_ROW) { const struct item* it = &items[i]; bool own = it->user && !it->system; if (i) set_line(x, y, w); set_row(x, y, w, SET_ROW, it->name[0] ? it->name : it->file, program_of(it->exec), own ? 100 : 60); if (own) ui_icon_button(UI_ID(REMOVE, i), x + w - 96, y + 10, 30, G_CLOSE, 0, "Take it off the list"); ui_switch(UI_ID(TOGGLE, i), x + w - 54, y + 14, it->enabled, 0); }
    y += 14; int bw = ui_button_w("Add a program", G_PLUS); ui_button(UI_ID(ADD_OPEN, 0), x, y, bw, 32, adding ? "Close" : "Add a program", adding ? G_CLOSE : G_PLUS, 0); y += 32; if (!adding) return y;
    int rows = 0; for (int i = 0; i < offer_count; i++) rows += !listed(&offers[i]); y += 14; ui_card(x, y, w, rows * 44); int row = 0; char name[120];
    for (int i = 0; i < offer_count; i++) { if (listed(&offers[i])) continue; if (row++) set_line(x, y, w); ui_txt_fit(x + 16, y + 22, w - 110, offers[i].name, 14, 0, UI_TEXT); snprintf(name, sizeof(name), "Add %.100s", offers[i].name); ui_say(name); ui_button(UI_ID(ADD, i), x + w - 16 - 64, y + 8, 64, 28, "Add", G_NONE, UI_SMALL); y += 44; }
    return y;
}
static void click(int id, int x, int y) {
    (void)x; (void)y; int i = UI_INDEX(id);
    switch (UI_KIND(id)) {
    case TOGGLE: { if (i >= item_count) break; items[i].enabled = !items[i].enabled; bool ok = write_item(&items[i]); if (!ok) settings_message("This could not be saved"); printf("[64] AURORA SETTINGS LOGIN %s %s ok=%d\n", items[i].enabled ? "enabled" : "disabled", items[i].file, ok); fflush(stdout); load(); break; }
    case REMOVE: { if (i >= item_count) break; char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/.config/autostart/%s", home(), items[i].file); bool ok = !unlink(path); printf("[64] AURORA SETTINGS LOGIN removed %s ok=%d\n", items[i].file, ok); fflush(stdout); if (!ok) settings_message(strerror(errno)); load(); break; }
    case ADD_OPEN: adding = !adding; break;
    case ADD: { if (i >= offer_count) break; struct item it = offers[i]; it.enabled = true; bool ok = write_item(&it); printf("[64] AURORA SETTINGS LOGIN added %s exec=%s ok=%d\n", it.file, it.exec, ok); fflush(stdout); settings_message(ok ? "It opens the next time you log in" : "This could not be saved"); load(); break; }
    default: break;
    }
}
const struct settings_page settings_startup = {"startup", "Login Items", G_POWER, 0x30D158, "autostart start session open at login", enter, NULL, draw, NULL, click, NULL, NULL, NULL};
