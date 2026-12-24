/* "About NexusOS": this computer at a glance. "Help": the shortcuts of the desktop and of every application, searchable. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_filekit.h"
#include "aurora_host.h"
#include "aurora_launch.h"
#include "aurora_monitor.h"
#include "aurora_ui.h"
#include "../../kernel/macui.h"
#include "aurora_update.h"
#include "../../kernel/version.h"
#include "../../kernel/window.h"

enum { TOPIC = 1, SEARCH, SEARCH_CLEAR, SETTINGS, HELP, COPY, BAR };
static int win_w, win_h; static char facts[6][2][160], version[120]; static int fact_count; static uint64_t read_at;

/* ---- about ---- */
static void fact(const char* name, const char* value) { if (fact_count < 6) { snprintf(facts[fact_count][0], sizeof(facts[0][0]), "%s", name); snprintf(facts[fact_count++][1], sizeof(facts[0][1]), "%s", value); } }
static void read_facts(void) {
    char data[8192], text[160], release[72]; aurora_release(release, sizeof(release)); snprintf(version, sizeof(version), "%s%s%s", release, release[0] ? ", " : "", "Aurora " NEXUS_VERSION); fact_count = 0; read_at = app_ms(); struct utsname u; long cores = sysconf(_SC_NPROCESSORS_ONLN);
    if (mon_read("/proc/cpuinfo", data, sizeof(data))) { char* p = strstr(data, "model name"); p = p ? strchr(p, ':') : NULL; if (p) { p++; while (*p == ' ') p++; p[strcspn(p, "\n")] = 0; size_t n = strlen(p); while (n && p[n - 1] == ' ') p[--n] = 0; char* tail = strstr(p, "-Core Processor"); if (tail) { while (tail > p && tail[-1] != ' ') tail--; while (tail > p && tail[-1] == ' ') tail--; *tail = 0; } snprintf(text, sizeof(text), "%.120s, %ld core%s", p, cores, cores == 1 ? "" : "s"); fact("Processor", text); } } uint64_t used, total; if (mon_read("/proc/meminfo", data, sizeof(data)) && mon_parse_memory(data, &used, &total)) { snprintf(text, sizeof(text), "%.1f GB, %.1f GB in use", (double)total / 1048576, (double)used / 1048576); fact("Memory", text); }
    fact("Graphics", !access("/dev/dri/renderD128", F_OK) ? "Accelerated by the graphics card" : "Drawn by the processor"); struct statvfs fs; if (!statvfs("/", &fs) && fs.f_blocks) { char a[32], b[32]; file_size_text(a, sizeof(a), (int64_t)fs.f_bavail * (int64_t)fs.f_frsize); file_size_text(b, sizeof(b), (int64_t)fs.f_blocks * (int64_t)fs.f_frsize); snprintf(text, sizeof(text), "%s free of %s", a, b); fact("Storage", text); }
    if (!uname(&u)) { snprintf(text, sizeof(text), "NexusOS kernel, %.40s", u.machine); fact("Kernel", text); } if (mon_read("/proc/uptime", data, sizeof(data))) { int s = atoi(data); snprintf(text, sizeof(text), s >= 3600 ? "%d h %d min" : "%.0d%d min", s / 3600, s / 60 % 60); fact("On for", text); }
}
static void draw_about(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); int w = win_w, h = win_h, y = 60; ui_grad(0, 0, w, 220, 0, 0x2A2C52, UI_BG); ui_logo(w / 2 - 34, y, 84, 0xFFFFFF); ui_txt_c(w / 2, y + 114, "NexusOS", 28, 1, UI_TEXT); ui_txt_c(w / 2, y + 142, version, 14, 0, UI_SUB); y += 172; int cw = w - 48;
    ui_card(24, y, cw, fact_count * 38 + 8); for (int i = 0; i < fact_count; i++) { int cy = y + 23 + i * 38; if (i) ui_hair(40, cy - 19, cw - 32); ui_txt(40, cy, facts[i][0], 13, 0, UI_SUB); int room = cw - 130; if (ui_txt_w(facts[i][1], 13, 0) > room) ui_txt_fit(24 + 114, cy, room, facts[i][1], 13, 0, UI_TEXT); else ui_txt_r(24 + cw - 16, cy, facts[i][1], 13, 0, UI_TEXT); }
    int by = h - 54, bw = (w - 48 - 12) / 2; ui_button(UI_ID(HELP, 0), 24, by, bw, 34, "Shortcuts and help", G_HELP, 0); ui_button(UI_ID(SETTINGS, 0), 36 + bw, by, bw, 34, "System Settings", G_GEAR, 0);
}
static void click_about(int id, int x, int y) { (void)id; int hit = ui_at(x, y); if (UI_KIND(hit) == HELP) app_start_aurora("help", NULL); if (UI_KIND(hit) == SETTINGS) app_start_aurora("settings", NULL); }
static bool key_about(uint32_t sym, unsigned mods, const char* utf8) { (void)mods; (void)utf8; if (sym == XKB_KEY_Escape || sym == XKB_KEY_Return) { app_quit(); return true; } return false; }
static bool tick_about(void) { if (app_ms() - read_at < 5000) return false; read_facts(); return true; }
int about_app_open(void) { static const struct app_hooks hooks = {.key = key_about, .tick = tick_about, .tick_ms = 1000}; int id = window_create("About NexusOS", 0, 0, 60, 34, draw_about, NULL); if (id < 0) return id; app_size(480, 540, 400, 500); app_unified(220); app_hooks(&hooks); window_set_on_click(id, click_about); read_facts(); return id; }

/* ---- help ---- */
struct tip { const char *keys, *text; };
static const struct topic { const char* name; int glyph; const char* about; struct tip tips[16]; } TOPICS[] = {
    {"Desktop", G_DISPLAY, "The Dock at the bottom holds your apps, the bar at the top the clock, network, sound and power.", {{"Super", "Launchpad: all apps"}, {"Ctrl+Space", "Spotlight: find an app, a file, or work something out"}, {"Super+W", "All windows and workspaces"}, {"Ctrl+W", "Close the window"}, {"Super+D", "Show the desktop, and back"}, {"Super+1", "Workspace 1 (2, 3 and 4 as well)"}, {"Ctrl+Super+Right", "Next workspace"}, {"Super+V", "Clipboard history"}, {"Super+Space", "Next keyboard layout"}, {"Super+L", "Lock the screen"}, {"Ctrl+Alt+T", "Terminal"}, {"Ctrl+Alt+Del", "Sleep, restart, shut down"}}},
    {"Windows", G_LAYERS, "Drag the header to move a window, an edge to resize it. A double click on the header maximizes.", {{"Alt+Tab", "Switch between windows"}, {"Alt+F4", "Close the window"}, {"Super+Up", "Maximize"}, {"Super+Down", "Restore, then minimize"}, {"Super+Left", "Left half of the screen"}, {"Super+Right", "Right half of the screen"}, {"Super+Shift+Right", "To the next display"}, {"Super+Shift+1", "To workspace 1 (2, 3 and 4 as well)"}}},
    {"Files", G_FOLDER, "Drag files onto a folder to move them, with Ctrl to copy. A right click shows what can be done.", {{"Ctrl+L", "Type a location"}, {"Ctrl+F", "Search in this folder"}, {"Alt+Left", "Back"}, {"Alt+Up", "Folder above"}, {"Ctrl+N", "New folder"}, {"F2", "Rename"}, {"Space", "Details of the file"}, {"Ctrl+1", "List (Ctrl+2: icons)"}, {"Ctrl+H", "Hidden files"}, {"Ctrl+Z", "Undo the last change"}, {"Del", "Move to the Trash"}, {"Ctrl+B", "Open the Trash"}}},
    {"Notes", G_NOTE, "Notes are saved by themselves in Documents/Notes. The first line is the title.", {{"Ctrl+N", "New note"}, {"Ctrl+F", "Find in the note"}, {"Ctrl+H", "Find and replace"}, {"Ctrl+Shift+F", "Search all notes"}, {"Ctrl+S", "Save now"}, {"Ctrl+Z", "Undo"}, {"Alt+Up", "Move the line up"}, {"Ctrl+Plus", "Larger text"}}},
    {"Terminal", G_TERMINAL, "Every tab is a shell. A click with Ctrl opens a link.", {{"Ctrl+Shift+T", "New tab"}, {"Ctrl+Tab", "Next tab"}, {"Ctrl+Shift+W", "Close the tab"}, {"Ctrl+Shift+C", "Copy the selection"}, {"Ctrl+Shift+V", "Paste"}, {"Ctrl+Shift+F", "Find in the output"}, {"Shift+PgUp", "Look back"}, {"Ctrl+Shift+K", "Clear"}, {"Ctrl+Plus", "Larger text"}}},
    {"Photos", G_IMAGE, "Turn the wheel to zoom, drag to move the picture.", {{"Right", "Next picture"}, {"Space", "Slide show"}, {"R", "Turn right"}, {"0", "Fit into the window"}, {"1", "100 %"}, {"I", "Details"}, {"Del", "Move to the Trash"}, {"Esc", "All pictures"}}},
    {"Paint", G_BRUSH, "Pick a tool at the left, a colour below.", {{"Ctrl+Z", "Undo"}, {"Ctrl+Shift+Z", "Redo"}, {"Ctrl+S", "Save"}}},
    {"Programs", G_PACKAGE, "Software Center installs programs. A .deb, .AppImage or Windows .exe opens from Files.", {{"Ctrl+J", "Downloads in Chrome"}, {"Ctrl+Alt+G", "Give the mouse back from a game"}}},
    {"Access", G_ACCESS, "Larger text, contrast, magnifier and more are in System Settings, Accessibility.", {{"Super+Alt+S", "Screen reader on or off"}, {"Super+Plus", "Magnify"}, {"Super+Minus", "Magnify less"}, {"Super+Esc", "Is this password dialog real?"}}}};
#define TOPIC_COUNT ((int)(sizeof(TOPICS) / sizeof(*TOPICS)))
static int topic; static struct ui_edit search; static bool searching; static struct ui_scroll scroll;
static void caps(int right, int cy, const char* keys) { const char* end = keys + strlen(keys); while (end > keys) { const char* s = end; while (s > keys && s[-1] != '+') s--; char cap[24]; snprintf(cap, sizeof(cap), "%.*s", (int)(end - s), s); if (!strcmp(cap, "Plus")) strcpy(cap, "+"); if (!strcmp(cap, "Minus")) strcpy(cap, "-"); int cw = ui_txt_w(cap, 12, 0) + 16; if (cw < 26) cw = 26; right -= cw; ui_box(right, cy - 12, cw, 25, 6, 0x17181B); ui_box(right, cy - 12, cw, 23, 6, 0x3A3B42); ui_stroke(right, cy - 12, cw, 23, 6, 22); ui_txt_c(right + cw / 2, cy - 1, cap, 12, 0, UI_TEXT); right -= 5; end = s > keys ? s - 1 : keys; } }
static bool fits(const struct tip* t, const struct topic* p) { return !search.text[0] || strcasestr(t->text, search.text) || strcasestr(t->keys, search.text) || strcasestr(p->name, search.text); }
static void draw_help(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); int w = win_w, h = win_h, side = w > 560 ? 220 : 0, y; if (side) { ui_fill(0, 0, side, h, UI_SIDE); ui_vhair(side - 1, 0, h); ui_entry(UI_ID(SEARCH, 0), 12, UI_HEADER + 4, side - 24, 30, &search, searching, "Search", G_SEARCH, 0); if (search.text[0]) ui_icon_button(UI_ID(SEARCH_CLEAR, 0), side - 40, UI_HEADER + 7, 24, G_CLOSE, 0, "Clear"); y = UI_HEADER + 46; for (int i = 0; i < TOPIC_COUNT; i++, y += 34) ui_side_item(UI_ID(TOPIC, i), 8, y, side - 16, TOPICS[i].glyph, 0, TOPICS[i].name, NULL, !search.text[0] && i == topic); }
    bool all = search.text[0] != 0; ui_txt_fit(side ? side + 24 : UI_LIGHTS + 8, 27, w - side - 40, all ? "Search" : TOPICS[topic].name, 16, 1, UI_TEXT); ui_hair(side, UI_HEADER - 1, w - side); int x = side + 24, cw = w - side - 48, top = UI_HEADER; ui_clip(side, top, w - side, h - top); y = top + 20 - (int)scroll.pos; int begin = y, found = 0;
    for (int i = all ? 0 : topic; i < (all ? TOPIC_COUNT : topic + 1); i++) { const struct topic* t = &TOPICS[i]; int n = 0; for (int k = 0; k < 16 && t->tips[k].keys; k++) n += fits(&t->tips[k], t); if (!n) continue; if (all) { ui_txt(x, y + 8, t->name, 15, 1, UI_TEXT); y += 28; } else y = ui_para(x, y, cw, t->about, 14, 21, UI_SUB, 4) + 18; ui_card(x, y, cw, n * 44 + 6); y += 3; int at = 0; for (int k = 0; k < 16 && t->tips[k].keys; k++) if (fits(&t->tips[k], t)) { if (at++) ui_hair(x + 16, y, cw - 32); ui_txt_fit(x + 16, y + 22, cw - 190, t->tips[k].text, 14, 0, UI_TEXT); caps(x + cw - 14, y + 22, t->tips[k].keys); y += 44; } y += 25; found += n; }
    ui_unclip(); ui_scroll_range(&scroll, h - top, y - begin + 20); ui_scrollbar(UI_ID(BAR, 0), w - 9, top, h - top, &scroll); if (!found) ui_empty(side + (w - side) / 2, h / 2, G_SEARCH, "Nothing found", "Try another word, for example \"window\".");
}
static void turn_to(int i) { if (i >= 0 && i < TOPIC_COUNT) { topic = i; scroll.pos = scroll.target = 0; } }
static void click_help(int id, int x, int y) { (void)id; int hit = ui_at(x, y); searching = UI_KIND(hit) == SEARCH; switch (UI_KIND(hit)) { case TOPIC: ui_edit_set(&search, ""); turn_to(UI_INDEX(hit)); break; case SEARCH: ui_edit_click(&search, hit, x); break; case SEARCH_CLEAR: ui_edit_set(&search, ""); break; } }
static void wheel(int x, int y, int dx, int dy) { (void)x; (void)y; (void)dx; ui_scroll_by(&scroll, dy); }
static void drag(int x, int y, int phase) { static bool bar; if (!phase) bar = UI_KIND(ui_at(x, y)) == BAR; if (bar) ui_scroll_drag(&scroll, y, UI_HEADER, win_h - UI_HEADER, phase); }
static bool key_help(uint32_t sym, unsigned mods, const char* utf8) { if (sym == XKB_KEY_Escape) { ui_edit_set(&search, ""); searching = false; return true; } if (sym == XKB_KEY_Up || sym == XKB_KEY_Down) { ui_edit_set(&search, ""); turn_to(topic + (sym == XKB_KEY_Up ? -1 : 1)); return true; } if (sym == XKB_KEY_Page_Up || sym == XKB_KEY_Page_Down) { ui_scroll_by(&scroll, sym == XKB_KEY_Page_Up ? -300 : 300); return true; } if (!searching && ((mods & APP_CTRL) ? sym == XKB_KEY_f : (unsigned char)utf8[0] > 32)) { searching = true; if (mods & APP_CTRL) return true; } if (searching && ui_edit_key(&search, sym, mods, utf8)) { scroll.pos = scroll.target = 0; return true; } return false; }
int help_app_open(void) { static const struct app_hooks hooks = {.key = key_help, .wheel = wheel, .drag = drag}; int id = window_create("Help", 0, 0, 100, 34, draw_help, NULL); if (id < 0) return id; app_size(820, 620, 380, 320); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click_help); return id; }
