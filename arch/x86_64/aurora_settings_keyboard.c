/* Settings > Keyboard: the input sources (xkb layouts, up to 4) of the session, in their order, and the layouts that
 * can be added; the desktop compiles the keymap, sends it to every application and saves it
 * (aurora_keyboard.h: "keyboard", "set-keyboard"). Super+Space or the menu bar's input menu switch between them. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_launch.h"
#include "aurora_settings.h"
#include "aurora_ui.h"

#define LAYOUTS 32
static struct { char code[16], variant[24], label[8], name[48]; } catalog[LAYOUTS]; static int catalog_count;
static int active[4], active_count;   /* catalog indices, in order */
enum { RAISE = 1, REMOVE, ADD, FIND, FIND_CLEAR, KEYS };
static struct ui_edit find; static bool finding;

static void load(void) {
    char* text = malloc(16384); if (!text) return;
    if (!settings_request("keyboard\n", text, 16384)) { settings_message(text); free(text); return; }
    char layouts[128] = "", variants[128] = ""; catalog_count = active_count = 0;
    for (char* line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (!strncmp(line, "layouts=", 8)) sscanf(line, "layouts=%127s variants=%127s", layouts, variants);
        else if (!strncmp(line, "layout ", 7) && catalog_count < LAYOUTS) {
            int used = 0; char* c = catalog[catalog_count].code; char* v = catalog[catalog_count].variant;
            if (sscanf(line, "layout %15s %23s %7s %n", c, v, catalog[catalog_count].label, &used) >= 3 && used) {
                if (!strcmp(v, "-")) v[0] = 0; snprintf(catalog[catalog_count].name, sizeof(catalog[0].name), "%s", line + used); catalog_count++; }
        }
    }
    free(text);
    if (!strncmp(variants, "variants=", 9)) variants[0] = 0;   /* no variants field value */
    char* ls = NULL, *vs = variants;
    for (char* code = strtok_r(layouts, ",", &ls); code && active_count < 4; code = strtok_r(NULL, ",", &ls)) {
        char variant[24] = ""; char* comma = vs ? strchr(vs, ',') : NULL;
        if (vs) { snprintf(variant, sizeof(variant), "%.*s", comma ? (int)(comma - vs) : (int)strlen(vs), vs); vs = comma ? comma + 1 : NULL; }
        for (int i = 0; i < catalog_count; i++) if (!strcmp(catalog[i].code, code) && !strcmp(catalog[i].variant, variant)) active[active_count++] = i;
    }
    for (int i = 0; i < catalog_count && !active_count; i++) if (!strcmp(catalog[i].code, "us") && !catalog[i].variant[0]) active[active_count++] = i;   /* the session's default */
    printf("[64] SETTINGS KEYBOARD active=%d catalog=%d\n", active_count, catalog_count); fflush(stdout);
    settings_redraw();
}
static void apply(void) {
    char request[400] = "set-keyboard layouts=", variants[160] = "";
    for (int i = 0; i < active_count; i++) {
        snprintf(request + strlen(request), sizeof(request) - strlen(request), "%s%s", i ? "," : "", catalog[active[i]].code);
        snprintf(variants + strlen(variants), sizeof(variants) - strlen(variants), "%s%s", i ? "," : "", catalog[active[i]].variant);
    }
    snprintf(request + strlen(request), sizeof(request) - strlen(request), " variants=%s\n", variants);
    char reply[256];
    if (!settings_request(request, reply, sizeof(reply))) { char text[300]; snprintf(text, sizeof(text), "The layouts could not be changed: %s", reply); settings_message(text); }
    else settings_message("Keyboard layouts saved");
    load();
}
static void enter(void) { ui_edit_set(&find, ""); finding = false; load(); }
static int position(int i) { for (int k = 0; k < active_count; k++) if (active[k] == i) return k; return -1; }
static void badge(int x, int cy, const char* label, bool on) { ui_box(x, cy - 13, 40, 26, 7, on ? ui_mix_colors(UI_CARD, ui_accent, 70) : UI_FIELD); ui_txt_fit_c(x + 20, cy, 36, label, 12, 1, on ? ui_shade(ui_accent, 40) : UI_SUB); }
static int draw(int x, int y, int w) {
    y = set_head(x, y, w, "Input sources", active_count > 1 ? "Super and Space switch between them. The first one is used after starting." : "Add another one below to switch with Super and Space.");
    ui_card(x, y, w, (active_count ? active_count : 1) * SET_ROW); if (!active_count) { set_row(x, y, w, SET_ROW, "English (US)", NULL, 0); y += SET_ROW; }
    for (int k = 0; k < active_count; k++) {
        int i = active[k]; if (k) set_line(x + 40, y, w - 40);
        badge(x + 16, y + 25, catalog[i].label, true); set_row(x + 52, y, w - 52, SET_ROW, catalog[i].name, NULL, 72);
        if (k) ui_icon_button(UI_ID(RAISE, k), x + w - 78, y + 10, 30, G_ARROW_UP, 0, "Move up"); if (active_count > 1) ui_icon_button(UI_ID(REMOVE, k), x + w - 44, y + 10, 30, G_MINUS, 0, "Remove"); y += SET_ROW;
    }
    y += SET_GAP; int head = y; y = set_head(x, y, w, "Add a layout", NULL); int fw = w > 460 ? 220 : 160; ui_entry(UI_ID(FIND, 0), x + w - fw, head - 6, fw, 28, &find, finding, "Find a language", G_SEARCH, 0); y += 4;
    if (find.text[0]) ui_icon_button(UI_ID(FIND_CLEAR, 0), x + w - 27, head - 4, 24, G_CLOSE, 0, "Clear");
    int shown = 0; for (int i = 0; i < catalog_count; i++) shown += position(i) < 0 && (!find.text[0] || strcasestr(catalog[i].name, find.text) || strcasestr(catalog[i].code, find.text));
    int columns = w > 480 ? 2 : 1, rows = (shown + columns - 1) / columns, cw = (w - 12) / columns, at = 0, rh = 42; ui_card(x, y, w, rows ? rows * rh + 12 : 60); if (!rows) ui_txt_c(x + w / 2, y + 30, "No layout with this name", 13, 0, UI_FAINT);
    for (int i = 0; i < catalog_count; i++) {
        if (position(i) >= 0 || (find.text[0] && !strcasestr(catalog[i].name, find.text) && !strcasestr(catalog[i].code, find.text))) continue;
        int cx = x + 6 + at % columns * cw, cy = y + 6 + at / columns * rh, id = UI_ID(ADD, i); ui_row(id, cx, cy, cw, rh, false); badge(cx + 10, cy + rh / 2, catalog[i].label, false); ui_txt_fit(cx + 62, cy + rh / 2, cw - 100, catalog[i].name, 13, 0, UI_TEXT);
        ui_glyph(G_PLUS, cx + cw - 30, cy + 13, 16, ui_over(id) ? ui_shade(ui_accent, 25) : UI_FAINT); at++;
    }
    y += rows ? rows * rh + 12 : 60; y += SET_GAP; ui_card(x, y, w, SET_ROW); int bw = ui_button_w("Show", 0); set_row(x, y, w, SET_ROW, "Keyboard shortcuts", "Everything the desktop and the applications do with keys", bw); ui_button(UI_ID(KEYS, 0), x + w - 16 - bw, y + 10, bw, 30, "Show", 0, 0);
    return y + SET_ROW;
}
static void click(int id, int x, int y) {
    (void)y; int k = UI_INDEX(id); finding = UI_KIND(id) == FIND;
    switch (UI_KIND(id)) {
    case FIND: ui_edit_click(&find, id, x); break;
    case FIND_CLEAR: ui_edit_set(&find, ""); break;
    case RAISE: if (k > 0 && k < active_count) { int t = active[k]; active[k] = active[k - 1]; active[k - 1] = t; apply(); } break;
    case REMOVE: if (active_count > 1 && k < active_count) { for (; k + 1 < active_count; k++) active[k] = active[k + 1]; active_count--; apply(); } break;
    case ADD: if (active_count == 4) settings_message("Four input sources are the most. Remove one first."); else if (k < catalog_count) { active[active_count++] = k; apply(); } break;
    case KEYS: app_start_aurora("help", NULL); break;
    }
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) { if (!finding) return false; if (sym == XKB_KEY_Escape) { ui_edit_set(&find, ""); finding = false; return true; } return sym != XKB_KEY_Up && sym != XKB_KEY_Down && ui_edit_key(&find, sym, mods, utf8); }
const struct settings_page settings_keyboard = {"keyboard", "Keyboard", G_KEYBOARD, 0xB0B4C0, "layout language input source shortcuts typing", enter, NULL, draw, NULL, click, NULL, key, NULL};
