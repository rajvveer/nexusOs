/* Settings > Accessibility: larger text, increased contrast, inverted colours, the magnifier (and its zoom), reduced
 * motion and sticky keys (aurora_a11y.h: "a11y", "set-a11y key=value"), and the screen reader (Orca with
 * aurora-a11y-bridge for the session's user, aurora_reader.h: "screen-reader", "set-screen-reader 0|1"). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "aurora_settings.h"
#include "aurora_ui.h"

enum { TOGGLE = 1, ZOOM, READER };
enum { LARGER, CONTRAST, INVERT, MAGNIFIER, MOTION, STICKY, OPTIONS };
static const struct { const char *key, *label, *detail; int glyph; uint32_t tint; } OPTION[OPTIONS] = {
    {"larger_text", "Larger text", "Applications show it when they are opened again", G_TYPE, 0x5E5CE6},
    {"contrast", "More contrast", "Stronger borders and text", G_SUN, 0xFF9F0A},
    {"invert", "Invert colours", "Dark becomes light", G_MOON, 0x64697A},
    {"magnifier", "Magnifier", "Super and + or \xE2\x88\x92 change it at any time", G_ZOOM_IN, 0x0A84FF},
    {"reduce_motion", "Reduce motion", "Windows and menus appear at once", G_LAYERS, 0x30B0C7},
    {"sticky_keys", "Sticky keys", "Press Shift, Ctrl, Alt and Super one after the other", G_KEYBOARD, 0x34C759},
};
static const int ORDER[3][3] = {{LARGER, CONTRAST, INVERT}, {MAGNIFIER, -1, -1}, {STICKY, MOTION, -1}};
static int values[OPTIONS], zoom = 200, reader;
static const int ZOOMS[4] = {150, 200, 300, 400};

static void load(void) {
    char reply[512];
    if (!settings_request("a11y\n", reply, sizeof(reply))) { settings_message(reply); return; }
    for (int i = 0; i < OPTIONS; i++) { char key[40]; snprintf(key, sizeof(key), "%s=", OPTION[i].key); char* p = strstr(reply, key); values[i] = p ? atoi(p + strlen(key)) : 0; }
    char* z = strstr(reply, "zoom="); if (z) zoom = atoi(z + 5);
    printf("[64] SETTINGS A11Y %s", reply); fflush(stdout);
    char state[128]; if (settings_request("screen-reader\n", state, sizeof(state))) { char* r = strstr(state, "screen_reader="); reader = r ? atoi(r + 14) : 0; }
    settings_redraw();
}
static void change(const char* request) {
    char reply[256], text[320]; if (!settings_request(request, reply, sizeof(reply))) { snprintf(text, sizeof(text), "This could not be changed: %s", reply); settings_message(text); }
    load();
}
static void set(const char* key, int value) { char request[96]; snprintf(request, sizeof(request), "set-a11y %s=%d\n", key, value); change(request); }
static void option(int x, int y, int w, int glyph, uint32_t tint, const char* label, const char* detail, int id, bool on) {
    set_badge(x + 16, y + 11, 28, glyph, tint); set_row(x + 40, y, w - 40, SET_ROW, label, detail, 44); ui_switch(id, x + w - 54, y + 14, on, 0);
}
static int draw(int x, int y, int w) {
    static const char* const heads[3] = {"Seeing", NULL, "Typing and moving"};
    for (int g = 0; g < 3; g++) {
        int rows = 0; while (rows < 3 && ORDER[g][rows] >= 0) rows++;
        int extra = g == 1 && values[MAGNIFIER]; if (heads[g]) y = set_head(x, y, w, heads[g], NULL); ui_card(x, y, w, (rows + extra) * SET_ROW);
        for (int i = 0; i < rows; i++) { int o = ORDER[g][i]; if (i) set_line(x + 40, y, w - 40); option(x, y, w, OPTION[o].glyph, OPTION[o].tint, OPTION[o].label, OPTION[o].detail, UI_ID(TOGGLE, o), values[o] != 0); y += SET_ROW; }
        if (extra) { static const char* const labels[4] = {"150%", "200%", "300%", "400%"}; int now = 1; for (int i = 0; i < 4; i++) if (ZOOMS[i] == zoom) now = i; set_line(x + 40, y, w - 40); set_row(x + 40, y, w - 40, SET_ROW, "Size", NULL, 270); ui_segments(UI_ID(ZOOM, 0), x + w - 276, y + 10, 260, 30, labels, 4, now); y += SET_ROW; }
        y += g ? SET_GAP : 14;
    }
    y = set_head(x, y, w, "Listening", NULL); ui_card(x, y, w, SET_ROW); option(x, y, w, G_VOLUME, 0xFF375F, "Screen reader", "Orca reads the screen aloud. Super, Alt and S switch it.", UI_ID(READER, 0), reader != 0); y += SET_ROW;
    return set_note(x, y + 12, w, G_INFO, UI_FAINT, "Everything works without a mouse: Ctrl+F2 goes to the menu bar, Ctrl+F3 to the Dock and Ctrl+Space opens Spotlight. The screen reader needs the package \"orca\" from Software.");
}
static void click(int id, int x, int y) {
    (void)x; (void)y; int i = UI_INDEX(id);
    if (UI_KIND(id) == TOGGLE && i < OPTIONS) set(OPTION[i].key, !values[i]);
    if (UI_KIND(id) == ZOOM && i < 4) set("zoom", ZOOMS[i]);
    if (UI_KIND(id) == READER) { char request[48]; int on = !reader; snprintf(request, sizeof(request), "set-screen-reader %d\n", on); printf("[64] SETTINGS A11Y READER set=%d\n", on); fflush(stdout); change(request); }
}
const struct settings_page settings_a11y = {"accessibility", "Accessibility", G_ACCESS, 0x4FC3F7, "larger text contrast invert colours magnifier zoom motion sticky keys screen reader orca", load, NULL, draw, NULL, click, NULL, NULL, NULL};
