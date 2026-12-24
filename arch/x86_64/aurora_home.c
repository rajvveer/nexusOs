/* Nexus Home: the start page. Time, the built-in applications, what was used last and how the computer does. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_filekit.h"
#include "aurora_host.h"
#include "aurora_launch.h"
#include "aurora_monitor.h"
#include "aurora_pictures.h"
#include "aurora_ui.h"
#include "../../kernel/macui.h"
#include "../../kernel/window.h"

enum { APP = 1, RECENT, STAT, BAR };
static const char* const APPS[8] = {"files", "notes", "photos", "shell", "monitor", "network", "settings", "help"};
#define RECENTS 6
static struct { char path[PATH_MAX]; int64_t when; } recent[RECENTS]; static int recents, focus = -1, win_w, win_h, values[3]; static struct ui_scroll scroll; static struct mon_cpu before; static uint64_t next, unlock, mem_total, mem_used, disk_free, looked; static char person[64];

static void offer(const char* path, int64_t when) { for (int i = 0; i < RECENTS; i++) if (i >= recents || when > recent[i].when) { if (recents < RECENTS) recents++; memmove(recent + i + 1, recent + i, (size_t)(recents - i - 1) * sizeof(*recent)); snprintf(recent[i].path, sizeof(recent[i].path), "%s", path); recent[i].when = when; return; } }
static void look(const char* dir, int depth, int* budget) { DIR* d = opendir(dir); struct dirent* e; if (!d) return; while (--*budget > 0 && (e = readdir(d))) { if (e->d_name[0] == '.') continue; char path[PATH_MAX]; struct stat st; snprintf(path, sizeof(path), "%s/%s", dir, e->d_name); if (lstat(path, &st)) continue; if (S_ISDIR(st.st_mode)) { if (depth) look(path, depth - 1, budget); } else if (S_ISREG(st.st_mode)) offer(path, st.st_mtime); } closedir(d); }
static void sample(void) {
    char buf[4096]; struct mon_cpu cpu; values[0] = values[1] = values[2] = -1; if (mon_read("/proc/stat", buf, sizeof(buf)) && mon_parse_cpu(buf, &cpu)) { if (before.total && cpu.total > before.total && cpu.busy >= before.busy) values[0] = mon_percent(cpu.busy - before.busy, cpu.total - before.total); before = cpu; }
    if (mon_read("/proc/meminfo", buf, sizeof(buf)) && mon_parse_memory(buf, &mem_used, &mem_total)) values[1] = mon_percent(mem_used, mem_total); struct statvfs fs; if (!statvfs(file_home(), &fs) && fs.f_blocks) { values[2] = mon_percent(fs.f_blocks - fs.f_bfree, fs.f_blocks); disk_free = (uint64_t)fs.f_bavail * (fs.f_frsize ? fs.f_frsize : fs.f_bsize); }
    uint64_t now = app_ms(); if (!looked || now - looked > 15000) { looked = now; recents = 0; int budget = 3000; static const char* const from[] = {"Documents", "Downloads", "Pictures", "Desktop", "Music", "Videos"}; for (unsigned i = 0; i < 6; i++) { char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/%s", file_home(), from[i]); look(path, 2, &budget); } } next = now + 3000;
}
static void launch(int i) { uint64_t now = app_ms(); if (now < unlock || i < 0 || i > 7) return; unlock = now + 450; focus = i; if (!app_start_aurora(APPS[i], NULL)) ui_toastf("%s: %s", builtin_app(APPS[i])->label, strerror(errno)); }
static void open_file(const char* path) { const char* leaf = strrchr(path, '/') + 1; enum file_kind k = file_kind(leaf, 0100644); bool ok = app_open_chosen(path) ? true : k == KIND_IMAGE ? app_start_aurora("photos", path) : k == KIND_TEXT || k == KIND_CODE ? app_start_aurora("notes", path) : k == KIND_PDF || k == KIND_WEB || k == KIND_AUDIO || k == KIND_VIDEO ? app_open_document(path) : app_start_aurora("files", path); if (!ok) app_start_aurora("files", path); }

/* Four ridge lines in normalized coordinates, rendered a column at a time. */
static void landscape(int x, int y, int w, int h) {
    static const int ridge[4][17] = {{125, 118, 123, 110, 103, 108, 90, 99, 59, 83, 57, 76, 38, 65, 50, 78, 66}, {133, 121, 120, 126, 119, 123, 110, 101, 94, 68, 90, 82, 71, 89, 64, 76, 79}, {145, 138, 131, 132, 140, 128, 123, 114, 103, 111, 90, 97, 119, 112, 90, 102, 90}, {141, 145, 137, 132, 138, 130, 137, 136, 130, 118, 125, 118, 110, 89, 100, 84, 81}}; static const uint32_t color[] = {0x967bc4, 0x705fb2, 0x49428a, 0x302c60};
    ui_grad(x, y, w, h, 0, 0x222956, 0x8c689f); int sun = x + w * 71 / 100, sy = y + h * 34 / 100; for (int r = 52; r > 22; r -= 5) ui_circle(sun, sy, r, 0xffb19e, 14); ui_circle(sun, sy, 23, 0xffd7a3, 255);
    for (int i = 1; i <= 43; i++) { int dx = 18 + (i * 173 + 11 * i * i) % (w - 36), dy = 11 + (i * 151 + 3 * i * i) % (h / 3); if (dx < w * 62 / 100 || dx > w * 80 / 100) ui_circle(x + dx, y + dy, i % 8 ? 1 : 2, 0xffecde, i % 8 ? 92 : 175); }
    for (int i = 0; i < w; i++) { int pos = i * 16, k = pos / w, f = pos % w; for (int j = 0; j < 4; j++) { int t = (int)(((int64_t)ridge[j][k] * (w - f) + (int64_t)ridge[j][k + 1] * f) * h * 256 / w / 152), top = t >> 8; if (top < h - 1) { ui_tint(x + i, y + top, 1, 1, 0, color[j], 255 - (t & 255)); ui_fill(x + i, y + top + 1, 1, h - top - 1, color[j]); } } } for (int i = 0; i < w * 65 / 100; i++) ui_tint(x + i, y, 1, h, 0, 0x191c42, 185 - i * 285 / w > 0 ? 185 - i * 285 / w : 0);
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); int w = win_w, h = win_h; char text[128]; time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm); int left = w > 1040 ? (w - 1000) / 2 : 24, cw = w - 2 * left, per = cw > 640 ? 4 : cw > 420 ? 3 : 2, rows = (8 + per - 1) / per, hero = 208; bool two = cw > 640; int list_h = 46 + (recents ? recents * 46 + 10 : 90), total = hero + 24 + 34 + rows * 92 + 12 + (two ? (list_h > 260 ? list_h : 260) : list_h + 14 + 260) + 20;
    ui_scroll_range(&scroll, h, total); int y = -(int)scroll.pos; if (y + hero > 0) { landscape(0, y, w, hero); strftime(text, sizeof(text), "%A, %d %B", &tm); ui_txt(left + 4, y + 82, text, 15, 0, 0xDAD6F5); strftime(text, sizeof(text), "%H:%M", &tm); ui_txt(left, y + 124, text, 54, 1, 0xFFFFFF); const char* part = tm.tm_hour < 5 ? "Good night" : tm.tm_hour < 12 ? "Good morning" : tm.tm_hour < 18 ? "Good afternoon" : "Good evening"; snprintf(text, sizeof(text), "%s, %.50s", part, person); ui_txt_fit(left + 4, y + 172, cw / 2 + 60, text, 18, 1, 0xF1EEFF); } y += hero + 24;
    ui_txt(left, y + 10, "Apps", 17, 1, UI_TEXT); y += 34; int gap = 12, tw = (cw - gap * (per - 1)) / per;
    for (int i = 0; i < 8; i++) { const struct builtin_app* app = builtin_app(APPS[i]); int tx = left + i % per * (tw + gap), ty = y + i / per * 92, bid = UI_ID(APP, i); ui_hot(bid, tx, ty, tw, 80); bool over = ui_over(bid); ui_box(tx, ty, tw, 80, 12, ui_held(bid) ? 0x33343B : over ? UI_CARD2 : UI_CARD); if (i == focus) ui_stroke_color(tx, ty, tw, 80, 12, ui_accent, 220); else ui_stroke(tx, ty, tw, 80, 12, 14); ui_icon(app->icon, tx + 14, ty + 20, 40); ui_txt_fit(tx + 66, ty + 31, tw - 76, app->label, 15, 1, UI_TEXT); ui_txt_fit(tx + 66, ty + 51, tw - 76, app->detail, 13, 0, UI_SUB); if (over || focus >= 0) { snprintf(text, sizeof(text), "%d", i + 1); ui_txt_r(tx + tw - 10, ty + 14, text, 11, 0, UI_FAINT); } } y += rows * 92 + 12;
    int lw = two ? (cw - gap) * 56 / 100 : cw; ui_txt(left, y + 10, "Recent files", 17, 1, UI_TEXT); int ly = y + 34; if (!recents) { ui_card(left, ly, lw, 90); ui_txt_c(left + lw / 2, ly + 45, "Files you save or download show up here.", 14, 0, UI_FAINT); } else { ui_card(left, ly, lw, recents * 46 + 8); for (int i = 0; i < recents; i++) { int ry = ly + 4 + i * 46, rid = UI_ID(RECENT, i); const char* leaf = strrchr(recent[i].path, '/') + 1; ui_hot(rid, left + 4, ry, lw - 8, 46); ui_tip(recent[i].path); if (ui_over(rid)) ui_tint(left + 4, ry + 1, lw - 8, 44, 8, 0xFFFFFF, 14); enum file_kind k = file_kind(leaf, 0100644); const struct picture* p = k == KIND_IMAGE ? picture_thumb(recent[i].path, recent[i].when, 256) : NULL; if (p) { double s = 28.0 / (p->w > p->h ? p->h : p->w), pw = 28 / s, ph = 28 / s; picture_draw(p, (p->w - pw) / 2, (p->h - ph) / 2, pw, ph, left + 16, ry + 9, 28, 28, 5); } else file_icon(k, leaf, left + 16, ry + 9, 28);
        char when[48]; file_date_text(when, sizeof(when), recent[i].when); int ww = ui_txt_w(when, 12, 0); ui_txt_fit(left + 56, ry + 15, lw - 76 - ww - 12, leaf, 14, 0, UI_TEXT); const char* up = leaf - 1; while (up > recent[i].path && up[-1] != '/') up--; ui_txt_n(left + 56, ry + 32, up, (int)(leaf - 1 - up), 12, 0, UI_FAINT); ui_txt_r(left + lw - 16, ry + 23, when, 12, 0, UI_FAINT); if (i) ui_hair(left + 56, ry, lw - 72); } }
    int sx = two ? left + lw + gap : left, sw = two ? cw - lw - gap : cw, sy = two ? y : ly + (recents ? recents * 46 + 8 : 90) + 18; ui_txt(sx, sy + 10, "This computer", 17, 1, UI_TEXT); sy += 34; static const char* const names[] = {"Processor", "Memory", "Storage"}; static const int glyphs[] = {G_CPU, G_MEMORY, G_DISK}; static const uint32_t colors[] = {0x5AA9FF, 0x5FD38D, 0xF2B45C}; ui_hot(UI_ID(STAT, 0), sx, sy, sw, 206); ui_tip("Open Activity Monitor"); ui_box(sx, sy, sw, 206, 12, ui_over(UI_ID(STAT, 0)) ? 0x2B2C32 : UI_CARD); ui_stroke(sx, sy, sw, 206, 12, 14);
    for (int i = 0; i < 3; i++) { int ry = sy + 16 + i * 62, v = values[i]; ui_glyph(glyphs[i], sx + 16, ry + 1, 18, colors[i]); ui_txt(sx + 44, ry + 10, names[i], 14, 0, UI_TEXT); if (v < 0) strcpy(text, "..."); else snprintf(text, sizeof(text), "%d%%", (v + 5) / 10); ui_txt_r(sx + sw - 16, ry + 10, text, 14, 1, UI_TEXT); int vw = ui_txt_w(text, 14, 1); if (i == 1 && mem_total) snprintf(text, sizeof(text), "%.1f of %.1f GB", (double)mem_used / 1048576, (double)mem_total / 1048576); else if (i == 2) { char s[32]; file_size_text(s, sizeof(s), (int64_t)disk_free); snprintf(text, sizeof(text), "%s free", s); } else text[0] = 0; int nw = 44 + ui_txt_w(names[i], 14, 0); if (sw - nw - vw - 40 > ui_txt_w(text, 12, 0)) ui_txt_r(sx + sw - 26 - vw, ry + 10, text, 12, 0, UI_FAINT); ui_progress(sx + 16, ry + 28, sw - 32, 6, v < 0 ? 0 : v, v > 920 ? UI_RED : colors[i]); }
    if (total > h) ui_scrollbar(UI_ID(BAR, 0), w - 9, 0, h, &scroll);
}
static void click(int id, int x, int y) { (void)id; int hit = ui_at(x, y); switch (UI_KIND(hit)) { case APP: launch(UI_INDEX(hit)); break; case RECENT: if (UI_INDEX(hit) < recents) open_file(recent[UI_INDEX(hit)].path); break; case STAT: launch(4); break; } }
static void wheel(int x, int y, int dx, int dy) { (void)x; (void)y; (void)dx; ui_scroll_by(&scroll, dy); }
static void drag(int x, int y, int phase) { static bool bar; if (!phase) bar = UI_KIND(ui_at(x, y)) == BAR; if (bar) ui_scroll_drag(&scroll, y, 0, win_h, phase); }
static bool key(uint32_t sym, unsigned mods, const char* utf8) { (void)utf8; if (mods & (APP_CTRL | APP_ALT | APP_SUPER)) return false; if (sym >= XKB_KEY_1 && sym <= XKB_KEY_8) { launch((int)(sym - XKB_KEY_1)); return true; } switch (sym) { case XKB_KEY_Right: case XKB_KEY_Tab: focus = (focus + 1) % 8; return true; case XKB_KEY_Left: case XKB_KEY_ISO_Left_Tab: focus = (focus + 7) % 8; return true; case XKB_KEY_Down: focus = focus < 0 ? 0 : (focus + 4) % 8; return true; case XKB_KEY_Up: focus = focus < 0 ? 0 : (focus + 4) % 8; return true; case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space: launch(focus); return true; case XKB_KEY_Page_Down: ui_scroll_by(&scroll, 400); return true; case XKB_KEY_Page_Up: ui_scroll_by(&scroll, -400); return true; case XKB_KEY_Escape: focus = -1; return true; } return false; }
static bool tick(void) { bool changed = thumbs_ready(); if (app_ms() >= next) { sample(); changed = true; } return changed; }
int home_app_open(void) {
    static const struct app_hooks hooks = {.key = key, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 100}; int id = window_create("Nexus Home", 0, 0, 112, 39, draw, NULL); if (id < 0) return id; app_size(960, 740, 420, 360); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click);
    struct passwd* p = getpwuid(getuid()); const char* n = p && p->pw_gecos && p->pw_gecos[0] && p->pw_gecos[0] != ',' ? p->pw_gecos : p ? p->pw_name : "there"; snprintf(person, sizeof(person), "%.*s", (int)strcspn(n, ","), n); if (person[0] >= 'a' && person[0] <= 'z') person[0] -= 32; file_user_folders(); sample(); next = app_ms() + 700; return id;
}
