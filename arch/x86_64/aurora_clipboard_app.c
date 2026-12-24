/* aurora-app clipboard: the clipboard history (aurora_clipboard.h) over the control socket. Up/Down choose, Enter or a
 * click puts the text back on the clipboard and closes (paste it with Ctrl+V), Delete removes it, C or "Clear" forgets
 * everything, Esc closes. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_clipboard_app.h"
#include "aurora_filekit.h"
#include "aurora_host.h"
#include "aurora_settings.h"
#include "aurora_ui.h"
#include "../../kernel/window.h"

#define ROWS 25
enum { ROW = 1, REMOVE, CLEAR, BAR };
enum { ROW_H = 58, FOOT = 34 };
static char previews[ROWS][128]; static long sizes[ROWS], ages[ROWS];
static int count, selected, win_h; static char fault[200]; static uint64_t last_load; static struct ui_scroll scroll;
static void load(void) {
    static char reply[65536]; count = 0; fault[0] = 0; last_load = app_ms();
    if (!settings_request("clipboard-history\n", reply, sizeof(reply))) { snprintf(fault, sizeof(fault), "%.190s", reply); return; }
    for (char* save = NULL, *line = strtok_r(reply, "\n", &save); line && count < ROWS; line = strtok_r(NULL, "\n", &save)) {
        int index; long bytes, age; int used = 0;
        if (sscanf(line, "entry\t%d\t%ld\t%ld\t%n", &index, &bytes, &age, &used) < 3 || !used) continue;
        sizes[count] = bytes; ages[count] = age; snprintf(previews[count], sizeof(previews[count]), "%s", line + used); count++;
    }
    if (selected >= count) selected = count ? count - 1 : 0;
}
static void request(const char* line, const char* what) {
    char reply[256]; if (!settings_request(line, reply, sizeof(reply))) ui_toast(reply);
    printf("[64] AURORA CLIPBOARD APP %s\n", what); fflush(stdout);
}
static void use(int i) {
    if (i < 0 || i >= count) return;
    char line[32]; snprintf(line, sizeof(line), "clipboard-use %d\n", i); request(line, "use"); app_quit();
}
static void remove_entry(int i) { if (i < 0 || i >= count) return; char line[40]; snprintf(line, sizeof(line), "clipboard-remove %d\n", i); request(line, "remove"); load(); }
static void clear_all(void) { request("clipboard-clear\n", "clear"); load(); }
static void choose(int i) { if (i < 0 || i >= count) return; selected = i; ui_scroll_show(&scroll, i * ROW_H, (i + 1) * ROW_H + 12); }
static bool is_link(const char* s) { return !strncmp(s, "http://", 7) || !strncmp(s, "https://", 8); }
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h); win_h = h; int view = h - UI_HEADER - FOOT, bw = ui_button_w("Clear", 0); char meta[96], size[32];
    ui_txt_fit(UI_LIGHTS + 6, 26, w - UI_LIGHTS - 110, "Clipboard", 16, 1, UI_TEXT); if (count) ui_button(UI_ID(CLEAR, 0), w - 14 - bw, 11, bw, 30, "Clear", 0, 0); ui_hair(0, UI_HEADER - 1, w);
    ui_scroll_range(&scroll, view, count * ROW_H + 12); ui_clip(0, UI_HEADER, w, view);
    for (int i = 0; i < count; i++) {
        int y = UI_HEADER + 6 + i * ROW_H - (int)scroll.pos; if (y + ROW_H < UI_HEADER || y > h) continue;
        bool on = i == selected; int row = UI_ID(ROW, i), del = UI_ID(REMOVE, i); ui_row(row, 8, y, w - 16, ROW_H - 2, on); ui_hand(UI_CURSOR_HAND); bool over = ui_over(row) || ui_over(del); uint32_t ink = on ? 0xFFFFFF : UI_TEXT, sub = on ? 0xDCE6FF : UI_SUB;
        ui_glyph(is_link(previews[i]) ? G_LINK : G_TEXT, 22, y + 19, 18, on ? 0xFFFFFF : UI_SUB); ui_txt_fit(52, y + 19, w - 72 - (over ? 34 : 0), previews[i], 14, 0, ink);
        file_size_text(size, sizeof(size), sizes[i]); if (ages[i] < 60) snprintf(meta, sizeof(meta), "Just now, %s", size); else if (ages[i] < 3600) snprintf(meta, sizeof(meta), "%ld min ago, %s", ages[i] / 60, size); else snprintf(meta, sizeof(meta), "%ld h ago, %s", ages[i] / 3600, size);
        ui_txt_fit(52, y + 38, w - 110, meta, 12, 0, sub); if (over) ui_icon_button(del, w - 48, y + 13, 30, G_TRASH, 0, "Remove");
    }
    ui_unclip(); ui_scrollbar(UI_ID(BAR, 0), w - 11, UI_HEADER, view, &scroll);
    if (!count) ui_empty(w / 2, UI_HEADER + view / 2, G_PASTE, fault[0] ? "The desktop did not answer" : "Nothing copied yet", fault[0] ? fault : "Copied text appears here, except from password fields.");
    ui_hair(0, h - FOOT, w); ui_txt_fit_c(w / 2, h - FOOT / 2, w - 24, count ? "Choose a text, then paste it with Ctrl+V" : "Super+V opens this window", 12, 0, UI_FAINT);
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)utf8; if (mods & (APP_CTRL | APP_ALT)) return false;
    if (sym == XKB_KEY_Up) choose(selected - 1); else if (sym == XKB_KEY_Down) choose(selected + 1); else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) use(selected);
    else if (sym == XKB_KEY_Delete || sym == XKB_KEY_BackSpace) remove_entry(selected); else if (sym == XKB_KEY_c || sym == XKB_KEY_C) clear_all(); else if (sym == XKB_KEY_Escape) app_quit(); else return false;
    return true;
}
static void click(int id, int x, int y) { (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit); if (UI_KIND(hit) == ROW) use(i); else if (UI_KIND(hit) == REMOVE) remove_entry(i); else if (UI_KIND(hit) == CLEAR) clear_all(); }
static void wheel(int x, int y, int dx, int dy) { (void)x; (void)y; (void)dx; ui_scroll_by(&scroll, dy); }
static void drag(int x, int y, int phase) { static bool held; if (!phase) held = UI_KIND(ui_at(x, y)) == BAR; if (held) ui_scroll_drag(&scroll, y, UI_HEADER, win_h - UI_HEADER - FOOT, phase); }
static bool tick(void) { load(); return true; }
int aurora_clipboard_open(void) {
    static const struct app_hooks hooks = {.key = key, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 2000};
    load(); printf("[64] AURORA CLIPBOARD APP open entries=%d\n", count); fflush(stdout);
    int id = window_create("Clipboard History", 0, 0, 52, 32, draw, NULL); if (id < 0) return id;
    app_size(440, 520, 340, 280); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click); return id;
}
