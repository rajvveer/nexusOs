/* aurora-app notifications: the Notification Centre (the menu-bar bell). Lists the user's notifications, newest first
 * (aurora_notices.c over the control socket), switches Do Not Disturb and clears the list. Keyboard: D toggles Do Not
 * Disturb, C clears, Up/Down scroll; opening it marks everything read. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_host.h"
#include "aurora_launch.h"
#include "aurora_notifications.h"
#include "aurora_settings.h"
#include "aurora_ui.h"
#include "../../kernel/macui.h"
#include "../../kernel/window.h"

#define ROWS 100
enum { QUIET = 1, CLEAR, BAR };
static char apps[ROWS][64], texts[ROWS][384]; static long long times[ROWS];
static int count, dnd, win_h, content; static char fault[200]; static uint64_t last_load; static struct ui_scroll scroll;
static void load(void) {
    static char reply[65536]; count = 0; fault[0] = 0; last_load = app_ms();
    if (!settings_request("notices\n", reply, sizeof(reply))) { snprintf(fault, sizeof(fault), "%.190s", reply); return; }
    for (char* save = NULL, *line = strtok_r(reply, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        long long when; char* app = strstr(line, " app="); char* text = strstr(line, " text=");
        if (!strncmp(line, "notice time=", 12) && app && text && count < ROWS && sscanf(line + 12, "%lld", &when) == 1) {
            *text = 0; times[count] = when; snprintf(apps[count], sizeof(apps[count]), "%s", app + 5); snprintf(texts[count], sizeof(texts[count]), "%s", text + 6); count++;
        } else if (!strncmp(line, "count=", 6)) { char* d = strstr(line, "dnd="); if (d) dnd = atoi(d + 4); }
    }
}
static void set_dnd(int on) {
    char request[32], reply[256]; snprintf(request, sizeof(request), "set-dnd %d\n", on);
    if (!settings_request(request, reply, sizeof(reply))) ui_toast(reply);
    printf("[64] AURORA NOTIFICATIONS dnd=%d\n", on); fflush(stdout); load();
}
static void clear_all(void) { char reply[256]; settings_request("notices-clear\n", reply, sizeof(reply)); printf("[64] AURORA NOTIFICATIONS cleared\n"); fflush(stdout); load(); }
static const char* day_of(time_t t, char* out, size_t size) {
    time_t now = time(NULL); struct tm a, b; localtime_r(&now, &a); localtime_r(&t, &b); if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) return "Today";
    now -= 86400; localtime_r(&now, &a); if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) return "Yesterday";
    strftime(out, size, "%A, %e %B", &b); return out;
}
static const char* when_of(time_t t, char* out, size_t size) {
    long age = (long)(time(NULL) - t); struct tm b; localtime_r(&t, &b);
    if (age >= 0 && age < 60) return "Now";
    if (age >= 0 && age < 3600) snprintf(out, size, "%ld min ago", age / 60); else strftime(out, size, "%H:%M", &b);
    return out;
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w; window_content_px(id, NULL, NULL, &w, &win_h); int h = win_h; char line[64], day[64] = "";
    ui_txt_fit(UI_LIGHTS + 6, 26, w - UI_LIGHTS - 110, "Notifications", 16, 1, UI_TEXT); int bw = ui_button_w("Clear", 0); if (count) ui_button(UI_ID(CLEAR, 0), w - 14 - bw, 11, bw, 30, "Clear", 0, 0); ui_hair(0, UI_HEADER - 1, w);
    int y = UI_HEADER, foot = 58, view = h - UI_HEADER - foot; ui_scroll_range(&scroll, view, content); ui_clip(0, y, w, view); int top = y + 8 - (int)scroll.pos, at = top;
    for (int i = 0; i < count; i++) {
        const char* name = day_of((time_t)times[i], line, sizeof(line)); if (strcmp(name, day)) { snprintf(day, sizeof(day), "%s", name); ui_txt(20, at + 14, day, 12, 1, UI_FAINT); at += 28; }
        /* "title - text", as the desktop keeps them */
        const char *cut = strstr(texts[i], " - "), *text = cut ? cut + 3 : ""; char title[200]; snprintf(title, sizeof(title), "%.*s", cut ? (int)(cut - texts[i]) : (int)strlen(texts[i]), texts[i]);
        int tw = w - 92, used = text[0] ? ui_txt_w(text, 13, 0) : 0, lines = !used ? 0 : used <= tw ? 1 : used / (tw - 30) + 1; if (lines > 4) lines = 4;
        int most = !cut && ui_txt_w(title, 14, 1) > tw ? 3 : 1, head = most == 1 ? 1 : ui_txt_w(title, 14, 1) / (tw - 30) + 1; if (head > most) head = most;
        int ch = 34 + head * 20 + lines * 19 + 8; const char* app = apps[i][0] ? apps[i] : "NexusOS"; if (ch < 58) ch = 58;
        if (at + ch > y && at < y + view) {
            ui_card(12, at, w - 24, ch); int icon = app_icon_named(app); if (icon >= 0) ui_icon(icon, 24, at + 13, 32); else ui_avatar_letter(24, at + 13, 32, app);
            char when[32]; const char* t = when_of((time_t)times[i], when, sizeof(when)); int ww = ui_txt_w(t, 12, 0); ui_txt_fit(68, at + 19, w - 98 - ww, app, 12, 0, UI_FAINT); ui_txt_r(w - 26, at + 19, t, 12, 0, UI_FAINT);
            if (most == 1) ui_txt_fit(68, at + 38, tw, title, 14, 1, UI_TEXT); else ui_para(68, at + 29, tw, texts[i], 14, 20, UI_TEXT, 3);
            if (lines) ui_para(68, at + 49, tw, text, 13, 19, UI_SUB, 4);
        }
        at += ch + 8;
    }
    ui_unclip(); int total = at - top + 12; if (total != content) { content = total; app_redraw(); } ui_scrollbar(UI_ID(BAR, 0), w - 11, y, view, &scroll);
    if (!count) ui_empty(w / 2, y + view / 2, dnd ? G_BELL_OFF : G_BELL, fault[0] ? "The desktop did not answer" : "All caught up", fault[0] ? fault : "New notifications appear here.");
    ui_fill(0, h - foot, w, foot, UI_SIDE); ui_hair(0, h - foot, w); ui_glyph(G_MOON, 20, h - foot + 20, 18, dnd ? ui_shade(ui_accent, 20) : UI_SUB); ui_txt(48, h - foot + 21, "Do not disturb", 14, 0, UI_TEXT); ui_txt_fit(48, h - foot + 39, w - 110, dnd ? "Notifications are kept here without a sound" : "Notifications appear at the top right", 12, 0, UI_SUB); ui_switch(UI_ID(QUIET, 0), w - 56, h - foot + 18, dnd != 0, 0);
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)utf8; if (mods & (APP_CTRL | APP_ALT)) return false;
    if (sym == XKB_KEY_d || sym == XKB_KEY_D) set_dnd(!dnd); else if (sym == XKB_KEY_c || sym == XKB_KEY_C) clear_all(); else if (sym == XKB_KEY_Escape) app_quit();
    else if (sym == XKB_KEY_Up || sym == XKB_KEY_Down) ui_scroll_by(&scroll, sym == XKB_KEY_Down ? 70 : -70); else if (sym == XKB_KEY_Page_Up || sym == XKB_KEY_Page_Down) ui_scroll_by(&scroll, sym == XKB_KEY_Page_Down ? 400 : -400); else return false;
    return true;
}
static void click(int id, int x, int y) { (void)id; int kind = UI_KIND(ui_at(x, y)); if (kind == QUIET) set_dnd(!dnd); else if (kind == CLEAR) clear_all(); }
static void wheel(int x, int y, int dx, int dy) { (void)x; (void)y; (void)dx; ui_scroll_by(&scroll, dy); }
static void drag(int x, int y, int phase) { static bool held; if (!phase) held = UI_KIND(ui_at(x, y)) == BAR; if (held) ui_scroll_drag(&scroll, y, UI_HEADER, win_h - UI_HEADER - 58, phase); }
static bool tick(void) { load(); return true; }
int aurora_notifications_open(void) {
    static const struct app_hooks hooks = {.key = key, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 2000};
    load(); char reply[256]; settings_request("notices-seen\n", reply, sizeof(reply));
    printf("[64] AURORA NOTIFICATIONS open count=%d dnd=%d\n", count, dnd); fflush(stdout);
    int id = window_create("Notifications", 0, 0, 52, 36, draw, NULL); if (id < 0) return id;
    app_size(430, 600, 340, 320); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click); return id;
}
