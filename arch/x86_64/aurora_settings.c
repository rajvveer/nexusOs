/* System Settings host (aurora_settings.h): the window, its sidebar, page dispatch and the control-socket client. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_auth.h"
#include "aurora_control.h"
#include "aurora_host.h"
#include "aurora_settings.h"
#include "aurora_ui.h"
#include "../../kernel/window.h"

/* ---- the pages in the order of the sidebar; NULL: a gap ---- */
static const struct settings_page* const all_pages[] = {
    &settings_wifi, &settings_network, &settings_bluetooth, NULL,
    &settings_displays, &settings_sound, &settings_appearance, NULL,
    &settings_a11y, &settings_keyboard, &settings_datetime, NULL,
    &settings_defaults, &settings_startup, &settings_privacy, &settings_storage, NULL,
    &settings_users, &settings_upgrade, &settings_health,          /* System Upgrade: FAT32 disk -> the full system (migrate_disk.py) */
};
static const struct settings_page* const network_pages[] = {&settings_wifi, &settings_network, &settings_bluetooth};
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
enum { PAGE = 64, SEARCH, SEARCH_CLEAR, PROFILE, BAR, SIDE_BAR };
enum { SIDE = 224, COLUMN = 640 };
static const struct settings_page* const* pages = all_pages; static int page_count = COUNT(all_pages);
static int current, win_w, win_h, content; static struct ui_scroll scroll, side_scroll; static int side_top; static bool reveal; static struct ui_edit search; static bool searching, everything;
static struct aurora_user me;

void settings_message(const char* text) { ui_toast(text); }
void settings_redraw(void) { app_redraw(); }
void settings_show_row(int y, int height) {
    int top = (int)scroll.pos + y - UI_HEADER;
    ui_scroll_show(&scroll, top, top + height);
}
bool settings_request(const char* request, char* reply, size_t size) {
    if (size) reply[0] = 0;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX}; const char* runtime = getenv("XDG_RUNTIME_DIR");   /* the session's own socket (aurora_session.h) */
    if (runtime && runtime[0] == '/' && strlen(runtime) < 80) snprintf(address.sun_path, sizeof(address.sun_path), "%s/aurora-control", runtime);
    else snprintf(address.sun_path, sizeof(address.sun_path), "%s", AURORA_CONTROL_SOCKET);
    if (fd < 0 || connect(fd, (struct sockaddr*)&address, sizeof(address))) {
        snprintf(reply, size, "cannot reach the desktop: %s", strerror(errno)); if (fd >= 0) close(fd); return false;
    }
    size_t length = strlen(request), sent = 0;
    while (sent < length) {
        ssize_t n = send(fd, request + sent, length - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { snprintf(reply, size, "send: %s", strerror(errno)); close(fd); return false; }
        sent += (size_t)n;
    }
    char* text = malloc(65536); size_t used = 0; bool ok = false, done = false;
    if (!text) { close(fd); snprintf(reply, size, "out of memory"); return false; }
    while (!done && used < 65535) {
        struct pollfd p = {fd, POLLIN, 0};
        int ready = poll(&p, 1, 10000);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) { snprintf(reply, size, "the desktop did not answer"); break; }
        ssize_t n = recv(fd, text + used, 65535 - used, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { snprintf(reply, size, "the desktop closed the connection"); break; }
        used += (size_t)n; text[used] = 0;
        /* the reply ends with a line "OK" or "ERROR ..." */
        char* last = used > 1 ? text + used - 2 : text; while (last > text && last[-1] != '\n') last--;
        if (used && text[used - 1] == '\n') {
            if (!strcmp(last, "OK\n")) { ok = done = true; *last = 0; snprintf(reply, size, "%s", text);
                if (last - text >= 10 && !strcmp(last - 10, "not-saved\n")) settings_message("This is kept until the computer is switched off"); }   /* another user's session, or the disk refused it */
            else if (!strncmp(last, "ERROR ", 6)) { done = true; last[strlen(last) - 1] = 0; snprintf(reply, size, "%s", last + 6); }
        }
    }
    free(text); close(fd);
    return ok;
}

/* ---- the look of a page ---- */
int set_head(int x, int y, int w, const char* title, const char* text) {
    if (title) { ui_txt_fit(x + 2, y + 10, w, title, 14, 1, UI_TEXT); y += 22; }
    if (text) y = ui_para(x + 2, y, w - 4, text, 12, 18, UI_SUB, 3) + 2;
    return y + 6;
}
void set_line(int x, int y, int w) { ui_hair(x + 16, y, w - 32); }
void set_row(int x, int y, int w, int h, const char* label, const char* detail, int room) {
    int space = w - 32 - room - (room ? 14 : 0);
    if (detail && detail[0]) { ui_txt_fit(x + 16, y + h / 2 - 9, space, label, 14, 0, UI_TEXT); ui_txt_fit(x + 16, y + h / 2 + 10, space, detail, 12, 0, UI_SUB); }
    else ui_txt_fit(x + 16, y + h / 2, space, label, 14, 0, UI_TEXT);
}
int set_note(int x, int y, int w, int glyph, uint32_t color, const char* text) {
    if (glyph) ui_glyph(glyph, x + 2, y + 1, 16, color);
    return ui_para(x + (glyph ? 26 : 2), y, w - (glyph ? 28 : 4), text, 12, 18, color == UI_FAINT ? UI_SUB : color, 6);
}
void set_badge(int x, int y, int size, int glyph, uint32_t color) {
    ui_grad(x, y, size, size, size / 4, ui_shade(color, 14), ui_shade(color, -12)); int g = size * 6 / 10; ui_glyph(glyph, x + (size - g) / 2, y + (size - g) / 2, g, 0xFFFFFF);
}
int set_sheet(int x, int y, int w, int h, int width, int height, const char* title, const char* text, int* left) {
    if (width > w - 24) width = w - 24;
    ui_hot(UI_ID(SET_BLANK, 1), 0, 0, win_w, win_h); ui_tint(0, 0, win_w, win_h, 12, 0x000000, 120);
    int sx = x + (w - width) / 2, sy = y + (h - height) / 2 - 10; if (sy < 12) sy = 12; *left = sx + 24;
    for (int i = 4; i > 0; i--) ui_tint(sx - i * 3, sy - i * 2, width + i * 6, height + i * 7, 14 + i * 2, 0x000000, 16);
    ui_box(sx, sy, width, height, 14, 0x2A2B31); ui_stroke(sx, sy, width, height, 14, 30); ui_txt_fit(sx + 24, sy + 30, width - 48, title, 17, 1, UI_TEXT);
    return text ? ui_para(sx + 24, sy + 48, width - 48, text, 13, 19, UI_SUB, 4) + 12 : sy + 56;
}

/* ---- window ---- */
static bool listed(const struct settings_page* p) { return p && (!search.text[0] || strcasestr(p->name, search.text) || strcasestr(p->words, search.text)); }
static void select_page(int index) {
    if (index < 0 || index >= page_count || !pages[index]) return;
    if (index != current && pages[current] && pages[current]->leave) pages[current]->leave();
    reveal = true; current = index; scroll.pos = scroll.target = 0; content = 0;
    if (pages[current]->enter) pages[current]->enter();
    printf("[64] SETTINGS PAGE %s\n", pages[current]->id); fflush(stdout); app_redraw();
}
static void sidebar(void) {
    static char reported[900]; char places[900]; size_t used = (size_t)snprintf(places, sizeof(places), "[64] SETTINGS SIDEBAR"); int y = UI_HEADER + 2; bool gap = false, any = false;
    ui_fill(0, 0, SIDE, win_h, UI_SIDE); ui_vhair(SIDE - 1, 0, win_h);
    if (everything) {
        ui_entry(UI_ID(SEARCH, 0), 12, y, SIDE - 24, 30, &search, searching, "Search", G_SEARCH, 0); if (search.text[0]) ui_icon_button(UI_ID(SEARCH_CLEAR, 0), SIDE - 40, y + 2, 26, G_CLOSE, 0, "Clear"); y += 42;
        if (!search.text[0] && me.name[0]) {
            const char* name = me.gecos[0] ? me.gecos : me.name; ui_hot(UI_ID(PROFILE, 0), 8, y, SIDE - 16, 50); if (ui_over(UI_ID(PROFILE, 0))) ui_tint(8, y, SIDE - 16, 50, 10, 0xFFFFFF, 14);
            ui_avatar_letter(16, y + 7, 36, name); ui_txt_fit(62, y + 16, SIDE - 78, name, 14, 1, UI_TEXT); ui_txt_fit(62, y + 34, SIDE - 78, me.admin ? "Administrator" : "Standard account", 12, 0, UI_SUB); y += 60;
        }
    }
    side_top = y;
    int height = 0, selected = -1;
    for (int i = 0; i < page_count; ++i) {
        if (!pages[i]) { gap = height != 0; continue; }
        if (!listed(pages[i])) continue;
        if (gap) height += 10;
        if (i == current) selected = height;
        height += 34; gap = false;
    }
    if (reveal && selected >= 0) {
        side_scroll.view = win_h - side_top;
        ui_scroll_show(&side_scroll, selected, selected + 34);
        reveal = false;
    }
    ui_scroll_range(&side_scroll, win_h - side_top, height + 4);
    ui_clip(0, side_top, SIDE, win_h - side_top);
    y -= (int)side_scroll.pos; gap = false;
    for (int i = 0; i < page_count; i++) {
        if (!pages[i]) { gap = any; continue; }
        if (!listed(pages[i])) continue;
        if (gap) y += 10;
        gap = false; any = true; ui_side_item(UI_ID(PAGE, i), 8, y, SIDE - 16, pages[i]->glyph, i == current ? 0xFFFFFF : pages[i]->tint, pages[i]->name, NULL, i == current);
        if (used < sizeof(places)) used += (size_t)snprintf(places + used, sizeof(places) - used, " %s=%d,%d", pages[i]->id, SIDE / 2, y + 16);
        y += 34;
    }
    if (!any) ui_txt_c(SIDE / 2, y + 24, "Nothing found", 13, 0, UI_FAINT);
    ui_unclip();
    if (side_scroll.max) ui_scrollbar(UI_ID(SIDE_BAR, 0), SIDE - 10, side_top, win_h - side_top, &side_scroll);
    if (used + 1 < sizeof(places) && !search.text[0]) { strcat(places, "\n"); if (strcmp(places, reported)) { strcpy(reported, places); fputs(places, stdout); fflush(stdout); } }   /* where the pages are (tests) */
}
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); const struct settings_page* p = pages[current]; sidebar();
    int area = win_w - SIDE, cw = area - 48 > COLUMN ? COLUMN : area - 48, cx = SIDE + (area - cw) / 2, view = win_h - UI_HEADER;
    ui_txt_fit(cx, 27, cw, p->name, 17, 1, UI_TEXT); ui_hair(SIDE, UI_HEADER - 1, area);
    ui_scroll_range(&scroll, view, content); ui_clip(SIDE, UI_HEADER, area, view); int top = UI_HEADER + 18 - (int)scroll.pos, total = p->draw(cx, top, cw) - top + 18 + 24; ui_unclip();
    if (total != content) { content = total; app_redraw(); }
    ui_scrollbar(UI_ID(BAR, 0), win_w - 12, UI_HEADER, view, &scroll);
    if (p->overlay) p->overlay(SIDE, UI_HEADER, area, view);
}
static void search_changed(void) { if (!search.text[0] || listed(pages[current])) return; for (int i = 0; i < page_count; i++) if (listed(pages[i])) { select_page(i); return; } }
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), kind = UI_KIND(hit); searching = kind == SEARCH;
    if (kind == SEARCH) ui_edit_click(&search, hit, x); else if (kind == SEARCH_CLEAR) { ui_edit_set(&search, ""); reveal = true; }
    else if (kind == PAGE) { if (UI_INDEX(hit) != current) select_page(UI_INDEX(hit)); }
    else if (kind == PROFILE) { for (int i = 0; i < page_count; i++) if (pages[i] == &settings_users) select_page(i); }
    else if (x >= SIDE || kind < PAGE) { if (kind != BAR && y >= UI_HEADER && pages[current]->click) pages[current]->click(kind < PAGE ? hit : 0, x, y); }
}
static int bar_held;
static void drag(int x, int y, int phase) {
    if (phase == 0) bar_held = UI_KIND(ui_at(x, y));
    if (bar_held == SIDE_BAR) { ui_scroll_drag(&side_scroll, y, side_top, win_h - side_top, phase); return; }
    if (bar_held == BAR) { ui_scroll_drag(&scroll, y, UI_HEADER, win_h - UI_HEADER, phase); return; }
    if (pages[current]->drag && (phase || (x >= SIDE && y >= UI_HEADER))) pages[current]->drag(x, y, phase);
}
static void wheel(int x, int y, int dx, int dy) { (void)y; (void)dx; ui_scroll_by(x >= SIDE ? &scroll : &side_scroll, dy); }
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (searching) {
        if (sym == XKB_KEY_Escape) { reveal = true; ui_edit_set(&search, ""); searching = false; return true; }
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { reveal = true; ui_edit_set(&search, ""); searching = false; return true; }
        if (sym != XKB_KEY_Up && sym != XKB_KEY_Down && ui_edit_key(&search, sym, mods, utf8)) { search_changed(); return true; }
    } else if (pages[current]->key && pages[current]->key(sym, mods, utf8)) return true;
    if (everything && (mods & APP_CTRL) && (sym == XKB_KEY_f || sym == XKB_KEY_F)) { searching = true; ui_edit_all(&search); return true; }
    int step = sym == XKB_KEY_Down ? 1 : sym == XKB_KEY_Up ? -1 : 0;
    if (step) { for (int i = current + step; i >= 0 && i < page_count; i += step) if (listed(pages[i])) { select_page(i); break; } return true; }
    if (sym == XKB_KEY_Page_Down || sym == XKB_KEY_Page_Up) { ui_scroll_by(&scroll, (sym == XKB_KEY_Page_Down ? 1 : -1) * (win_h - UI_HEADER - 60)); return true; }
    return false;
}
static bool tick(void) { return pages[current]->tick ? pages[current]->tick() : false; }
static void cleanup(void) { if (pages[current]->leave) pages[current]->leave(); }
static int open_window(const char* title, const char* page, int w, int h) {
    static const struct app_hooks hooks = {.key = key, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 50, .cleanup = cleanup};
    int id = window_create(title, 0, 0, 112, 40, draw, NULL); if (id < 0) return id;
    app_size(w, h, 660, 400); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click);
    if (!aurora_user_by_uid(getuid(), &me)) me.name[0] = 0;
    int start = 0; for (int i = 0; i < page_count; i++) if (pages[i] && !strcmp(pages[i]->id, page)) start = i;
    current = start; select_page(start); return id;
}
int aurora_settings_open(const char* page) {
    everything = true; bool known = false; for (int i = 0; page && i < page_count; i++) if (pages[i] && !strcmp(pages[i]->id, page)) known = true;
    return open_window("System Settings", known ? page : "displays", 900, 728);
}
int aurora_network_open(void) { pages = network_pages; page_count = COUNT(network_pages); return open_window("Network", settings_wifi_present() ? "wifi" : "network", 860, 620); }
