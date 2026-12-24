/* Settings > Appearance: the user's colour scheme (Default / Light / Dark) and accent colour. Saved per user in
 * ~/.config/aurora/appearance.conf (color_scheme=default|light|dark, accent=#RRGGBB), which the desktop portal
 * (xdg-desktop-portal-aurora: org.freedesktop.appearance color-scheme / accent-color) hands to Chrome, Firefox, GTK
 * and libadwaita applications; GTK 3 applications also get gtk-application-prefer-dark-theme in
 * ~/.config/gtk-3.0/settings.ini. Keyboard: Left/Right change the scheme, 1-7 pick an accent. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_settings.h"
#include "aurora_ui.h"

static const char* const SCHEMES[3] = {"default", "light", "dark"};
static const char* const SCHEME_LABELS[3] = {"Default", "Light", "Dark"};
static const uint32_t ACCENTS[7] = {0x3584E4, 0x9141AC, 0xD56199, 0xE01B24, 0xFF7800, 0x2EC27E, 0x6F8396};
static const char* const ACCENT_NAMES[7] = {"Blue", "Purple", "Pink", "Red", "Orange", "Green", "Graphite"};
enum { SCHEME = 1, ACCENT };
static int scheme, accent = -1;

static bool config_path(char* out, size_t size, const char* tail) {
    const char* home = getenv("HOME"); if (!home || home[0] != '/') return false;
    return (size_t)snprintf(out, size, "%s/.config/%s", home, tail) < size;
}
static void load(void) {
    char path[512]; scheme = 0; accent = -1; if (!config_path(path, sizeof(path), "aurora/appearance.conf")) return;
    FILE* f = fopen(path, "re"); if (!f) return;
    char line[128]; unsigned rgb;
    while (fgets(line, sizeof(line), f)) {
        for (int i = 0; i < 3; i++) { char key[40]; snprintf(key, sizeof(key), "color_scheme=%s\n", SCHEMES[i]); if (!strcmp(line, key)) scheme = i; }
        if (sscanf(line, "accent=#%06x", &rgb) == 1) for (int i = 0; i < 7; i++) if (ACCENTS[i] == rgb) accent = i;
    }
    fclose(f);
}
static bool write_file(const char* path, const char* text) {
    char tmp[600]; snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = fopen(tmp, "we"); if (!f) return false;
    bool ok = fputs(text, f) >= 0; ok = !fflush(f) && !fsync(fileno(f)) && ok; fclose(f);
    if (!ok || rename(tmp, path)) { unlink(tmp); return false; }
    return true;
}
static void gtk3_prefer_dark(bool dark) {   /* keep the file's other keys */
    char dir[512], path[600]; if (!config_path(dir, sizeof(dir), "gtk-3.0")) return;
    mkdir(dir, 0755); snprintf(path, sizeof(path), "%s/settings.ini", dir);
    char text[8192] = ""; size_t used = 0; bool section = false, done = false; FILE* f = fopen(path, "re");
    if (f) { char line[512];
        while (fgets(line, sizeof(line), f) && used + strlen(line) + 64 < sizeof(text)) {
            if (!strncmp(line, "gtk-application-prefer-dark-theme", 33)) continue;
            used += (size_t)snprintf(text + used, sizeof(text) - used, "%s", line);
            if (!strcmp(line, "[Settings]\n")) { section = true; used += (size_t)snprintf(text + used, sizeof(text) - used, "gtk-application-prefer-dark-theme=%d\n", dark); done = true; }
        }
        fclose(f); }
    if (!section) used += (size_t)snprintf(text + used, sizeof(text) - used, "[Settings]\n");
    if (!done) snprintf(text + used, sizeof(text) - used, "gtk-application-prefer-dark-theme=%d\n", dark);
    write_file(path, text);
}
static void save(void) {
    char dir[512], path[600], text[160];
    if (!config_path(dir, sizeof(dir), "aurora")) { settings_message("There is no home folder to save this in."); return; }
    char parent[512]; config_path(parent, sizeof(parent), ""); mkdir(parent, 0700); mkdir(dir, 0755);
    snprintf(path, sizeof(path), "%s/appearance.conf", dir);
    int n = snprintf(text, sizeof(text), "# Aurora appearance (System Settings > Appearance)\ncolor_scheme=%s\n", SCHEMES[scheme]);
    if (accent >= 0) snprintf(text + n, sizeof(text) - (size_t)n, "accent=#%06X\n", ACCENTS[accent]);
    if (!write_file(path, text)) { char m[200]; snprintf(m, sizeof(m), "Could not save: %s", strerror(errno)); settings_message(m); return; }
    gtk3_prefer_dark(scheme == 2);
    printf("[64] SETTINGS APPEARANCE scheme=%s accent=%s\n", SCHEMES[scheme], accent >= 0 ? ACCENT_NAMES[accent] : "none"); fflush(stdout);
    ui_theme_load(); settings_redraw();
}
static void preview(int x, int y, int w, int h, bool dark) {   /* a small window */
    uint32_t bg = dark ? 0x25262B : 0xF6F6F8, side = dark ? 0x32333A : 0xE4E5EA, ink = dark ? 0x74777F : 0xB4B7BF, tone = accent >= 0 ? ACCENTS[accent] : ACCENTS[0];
    ui_tint(x + 1, y + 3, w, h, 7, 0x000000, 60); ui_box(x, y, w, h, 7, bg); ui_box(x, y, w / 3, h, 7, side); ui_fill(x + w / 3 - 7, y, 7, h, side);
    for (int i = 0; i < 3; i++) ui_dot(x + 9 + i * 8, y + 9, 2, i == 0 ? 0xFF5F57 : i == 1 ? 0xFEBC2E : 0x28C840);
    ui_box(x + 7, y + 20, w / 3 - 14, 7, 3, tone); ui_box(x + 7, y + 32, w / 3 - 20, 5, 2, ink); ui_box(x + 7, y + 42, w / 3 - 24, 5, 2, ink);
    ui_box(x + w / 3 + 10, y + 12, w / 3, 6, 3, dark ? 0xD8DAE0 : 0x3C3E45); ui_box(x + w / 3 + 10, y + 26, w * 2 / 3 - 22, 5, 2, ink); ui_box(x + w / 3 + 10, y + 36, w / 2 - 16, 5, 2, ink); ui_box(x + w - 42, y + h - 19, 32, 11, 5, tone);
}
static int draw(int x, int y, int w) {
    y = set_head(x, y, w, "Style", "Chrome, Firefox and GTK applications follow it at once. The applications of Aurora itself are dark."); int gap = 14, tw = (w - gap * 2) / 3, th = 136;
    for (int i = 0; i < 3; i++) {
        int tx = x + i * (tw + gap), id = UI_ID(SCHEME, i), pw = tw - 44, ph = 74; bool on = i == scheme; ui_hot(id, tx, y, tw, th); ui_box(tx, y, tw, th, 12, ui_over(id) ? UI_CARD2 : UI_CARD);
        if (on) { ui_stroke_color(tx, y, tw, th, 12, ui_accent, 255); ui_stroke_color(tx + 1, y + 1, tw - 2, th - 2, 11, ui_accent, 255); } else ui_stroke(tx, y, tw, th, 12, 14);
        if (i) preview(tx + 22, y + 18, pw, ph, i == 2); else { preview(tx + 22, y + 18, pw - 14, ph - 8, false); preview(tx + 36, y + 26, pw - 14, ph - 8, true); }
        int lw = ui_txt_w(SCHEME_LABELS[i], 13, on), lx = tx + (tw - lw - (on ? 20 : 0)) / 2; if (on) { ui_glyph(G_CHECK_CIRCLE, lx, y + th - 28, 15, ui_shade(ui_accent, 20)); lx += 20; } ui_txt(lx, y + th - 20, SCHEME_LABELS[i], 13, on, UI_TEXT); ui_note_button(tx, y, tw, th, SCHEME_LABELS[i]);
    }
    y += th + SET_GAP; y = set_head(x, y, w, "Accent colour", NULL); ui_card(x, y, w, 84); int step = (w - 24) / 7;
    for (int i = 0; i < 7; i++) {
        int cx = x + 12 + step * i + step / 2, id = UI_ID(ACCENT, i); bool on = i == accent; ui_hot(id, cx - step / 2, y + 6, step, 72);
        if (on) { ui_dot(cx, y + 34, 19, ACCENTS[i]); ui_dot(cx, y + 34, 17, UI_CARD); } ui_dot(cx, y + 34, ui_over(id) && !on ? 16 : 14, ACCENTS[i]); if (on) ui_glyph(G_CHECK, cx - 8, y + 26, 16, 0xFFFFFF);
        ui_note_button(cx - 14, y + 20, 28, 28, ACCENT_NAMES[i]); ui_txt_c(cx, y + 67, ACCENT_NAMES[i], 12, 0, on ? UI_TEXT : UI_SUB);
    }
    y += 84; static char reported[160]; char grid[160];   /* window-local (tests) */
    snprintf(grid, sizeof(grid), "[64] SETTINGS APPEARANCE GRID scheme_x=%d scheme_y=%d scheme_w=%d accent_x=%d accent_y=%d accent_step=%d\n", x, y - 84 - 28 - SET_GAP - th / 2, w, x + 12 + step / 2, y - 50, step);
    if (strcmp(grid, reported)) { strcpy(reported, grid); fputs(grid, stdout); fflush(stdout); }
    return y;
}
static void click(int id, int x, int y) {
    (void)x; (void)y; int i = UI_INDEX(id);
    if (UI_KIND(id) == SCHEME && i < 3 && i != scheme) { scheme = i; save(); }
    if (UI_KIND(id) == ACCENT && i < 7 && i != accent) { accent = i; save(); }
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)mods;
    if (sym == XKB_KEY_Left || sym == XKB_KEY_Right) { int to = scheme + (sym == XKB_KEY_Right ? 1 : -1); if (to >= 0 && to < 3) { scheme = to; save(); } return true; }
    if (utf8[0] >= '1' && utf8[0] <= '7' && !utf8[1]) { accent = utf8[0] - '1'; save(); return true; }
    return false;
}
const struct settings_page settings_appearance = {"appearance", "Appearance", G_PALETTE, 0xFF7EB6, "dark light theme style accent colour", load, NULL, draw, NULL, click, NULL, key, NULL};
