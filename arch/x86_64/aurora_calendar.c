/* Calendar: a month at a glance, the events of the selected day, events kept in ~/.local/share/aurora/calendar
 * (one per line: YYYY-MM-DD, a tab, HH:MM or -, a tab, the title). */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_host.h"
#include "aurora_ui.h"
#include "../../kernel/window.h"

enum { DAY = 1, STEP, TODAY, ADD, EVENT, REMOVE, MONTH };
static const char* const MONTHS[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
static const char* const DAYS[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
struct event { int date; char time[6], title[160]; };   /* date: yyyymmdd */
static struct event* events; static int event_count, event_room; static struct ui_scroll day_scroll;
static int year, month, selected, renaming = -1;   /* month 0..11 */

static int days_in(int y, int m) { static const int n[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31}; return m == 1 && ((y % 4 == 0 && y % 100) || y % 400 == 0) ? 29 : n[m]; }
static int weekday(int y, int m, int d) { static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4}; if (m < 2) y--; return (y + y / 4 - y / 100 + y / 400 + t[m] + d) % 7; }
static int stamp(int y, int m, int d) { return y * 10000 + (m + 1) * 100 + d; }
static struct tm now(void) { time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm); return tm; }
static int today(void) { struct tm t = now(); return stamp(t.tm_year + 1900, t.tm_mon, t.tm_mday); }
static void choose(int date) { selected = date; year = date / 10000; month = date / 100 % 100 - 1; day_scroll.target = day_scroll.pos = 0; }
static void shift_month(int by) { int m = year * 12 + month + by; if (m < 1900 * 12 || m > 2199 * 12 + 11) return; year = m / 12; month = m % 12; int d = selected % 100, last = days_in(year, month); selected = stamp(year, month, d > last ? last : d); }
static void shift_day(int by) { struct tm t = {.tm_year = selected / 10000 - 1900, .tm_mon = selected / 100 % 100 - 1, .tm_mday = selected % 100 + by, .tm_hour = 12, .tm_isdst = -1}; if (mktime(&t) != -1) choose(stamp(t.tm_year + 1900, t.tm_mon, t.tm_mday)); }

static void file_path(char* out, size_t size, bool make) {
    const char* home = getenv("HOME"); snprintf(out, size, "%s/.local", home && home[0] == '/' ? home : "/home/nexus"); size_t n = strlen(out);
    if (make) mkdir(out, 0755); snprintf(out + n, size - n, "/share"); if (make) mkdir(out, 0755); snprintf(out + n, size - n, "/share/aurora"); if (make) mkdir(out, 0755); snprintf(out + n, size - n, "/share/aurora/calendar");
}
static int order(const void* a, const void* b) { const struct event *x = a, *y = b; return x->date != y->date ? (x->date > y->date) - (x->date < y->date) : strcmp(x->time, y->time) ? strcmp(x->time, y->time) : strcmp(x->title, y->title); }
static bool insert(int date, const char* when, const char* title) {
    if (event_count == event_room) { int room = event_room ? event_room * 2 : 64; struct event* p = realloc(events, (size_t)room * sizeof(*p)); if (!p) return false; events = p; event_room = room; }
    struct event* e = &events[event_count++]; memset(e, 0, sizeof(*e)); e->date = date; snprintf(e->time, sizeof(e->time), "%s", when); snprintf(e->title, sizeof(e->title), "%s", title); return true;
}
static void load(void) {
    char path[512], line[400]; file_path(path, sizeof(path), false); FILE* f = fopen(path, "re"); if (!f) return;
    while (fgets(line, sizeof(line), f)) { int y, m, d; line[strcspn(line, "\n")] = 0; char* a = strchr(line, '\t'); char* b = a ? strchr(a + 1, '\t') : NULL; if (!b || sscanf(line, "%d-%d-%d", &y, &m, &d) != 3 || m < 1 || m > 12 || d < 1 || d > 31) continue; *b = 0; insert(stamp(y, m - 1, d), strcmp(a + 1, "-") ? a + 1 : "", b + 1); }
    fclose(f); if (event_count) qsort(events, (size_t)event_count, sizeof(*events), order);
}
static void save(void) {
    char path[512], temporary[540]; file_path(path, sizeof(path), true); snprintf(temporary, sizeof(temporary), "%s.new", path); if (event_count) qsort(events, (size_t)event_count, sizeof(*events), order);
    FILE* f = fopen(temporary, "we"); bool ok = f != NULL;
    if (f) { for (int i = 0; i < event_count; i++) fprintf(f, "%04d-%02d-%02d\t%s\t%s\n", events[i].date / 10000, events[i].date / 100 % 100, events[i].date % 100, events[i].time[0] ? events[i].time : "-", events[i].title); ok = !fflush(f) && !fsync(fileno(f)); if (fclose(f)) ok = false; }
    if (!ok || rename(temporary, path)) { unlink(temporary); ui_toastf("Could not save the calendar: %s", strerror(errno)); } else { printf("[64] AURORA CALENDAR SAVED events=%d\n", event_count); fflush(stdout); }
}
/* "Dentist 14:30", "9am call", "Lunch": a time in the text becomes the event's time. */
static void parse(const char* text, char when[6], char* title, size_t size) {
    when[0] = 0; const char *from = NULL, *to = NULL;
    for (const char* p = text; *p && !from; p++) {
        if (!isdigit((unsigned char)*p) || (p > text && !isspace((unsigned char)p[-1]))) continue;
        int hour = 0, minute = 0, n = 0; const char* q = p; while (isdigit((unsigned char)*q) && n < 2) { hour = hour * 10 + *q++ - '0'; n++; }
        bool clock = false; if (*q == ':' && isdigit((unsigned char)q[1]) && isdigit((unsigned char)q[2])) { minute = (q[1] - '0') * 10 + q[2] - '0'; q += 3; clock = true; }
        const char* r = q; while (*r == ' ') r++; if ((tolower((unsigned char)*r) == 'a' || tolower((unsigned char)*r) == 'p') && tolower((unsigned char)r[1]) == 'm' && !isalpha((unsigned char)r[2])) { if (hour >= 1 && hour <= 12) { hour = hour % 12 + (tolower((unsigned char)*r) == 'p' ? 12 : 0); clock = true; q = r + 2; } }
        if (!clock || hour > 23 || minute > 59 || (*q && !isspace((unsigned char)*q))) continue;
        snprintf(when, 6, "%02d:%02d", hour % 24, minute % 60); from = p; to = q;
    }
    if (from) { while (from > text && isspace((unsigned char)from[-1])) from--; if (from - text >= 3 && !strncasecmp(from - 2, "at", 2) && from[-3] == ' ') from -= 3; while (isspace((unsigned char)*to)) to++; snprintf(title, size, "%.*s%s%s", (int)(from - text), text, from > text && *to ? " " : "", to); } else snprintf(title, size, "%s", text);
    for (char* p = title; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
    if (!title[0]) snprintf(title, size, "Event");
}
static void added(const char* text) {
    if (!text) { renaming = -1; return; }
    char when[6], title[160]; parse(text, when, title, sizeof(title));
    if (renaming >= 0 && renaming < event_count) { snprintf(events[renaming].time, 6, "%s", when); snprintf(events[renaming].title, sizeof(events[0].title), "%s", title); } else insert(selected, when, title);
    renaming = -1; save();
}
static void day_name(int date, char* out, size_t size) { snprintf(out, size, "%s, %d %s", DAYS[weekday(date / 10000, date / 100 % 100 - 1, date % 100)], date % 100, MONTHS[date / 100 % 100 - 1]); }
static void add(void) { char name[80]; day_name(selected, name, sizeof(name)); renaming = -1; ui_ask_text("New event", name, "", "Add", 0, added); }
static void edit(int i) { char text[200], name[80]; snprintf(text, sizeof(text), "%s%s%s", events[i].title, events[i].time[0] ? " " : "", events[i].time); day_name(events[i].date, name, sizeof(name)); renaming = i; ui_ask_text("Edit event", name, text, "Save", 0, added); }
static void drop(int i) { memmove(events + i, events + i + 1, (size_t)(event_count - i - 1) * sizeof(*events)); event_count--; save(); }

static uint32_t tone(const char* title) { static const uint32_t tones[] = {0x0A84FF, 0x30D158, 0xFF9F0A, 0xFF375F, 0xBF5AF2, 0x40C8E0, 0xFFD60A}; unsigned h = 5381; while (*title) h = h * 33 + (unsigned char)*title++; return tones[h % 7]; }
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h); int side = w >= 680 ? 250 : 0, gw = w - side, now_date = today(); char text[120];
    /* header */
    int x = ui_txt(UI_LIGHTS + 8, 27, MONTHS[month], 21, 1, UI_TEXT); snprintf(text, sizeof(text), "%d", year); ui_txt(x + 8, 27, text, 21, 0, UI_SUB);
    int right = gw - 14; ui_icon_button(UI_ID(ADD, 0), right - 32, 11, 32, G_PLUS, 0, "New event (N)"); right -= 40; ui_icon_button(UI_ID(STEP, 1), right - 30, 12, 30, G_RIGHT, 0, "Next month"); ui_button(UI_ID(TODAY, 0), right - 30 - 64, 12, 62, 30, "Today", 0, 0); ui_icon_button(UI_ID(STEP, 0), right - 30 - 96, 12, 30, G_LEFT, 0, "Previous month");
    /* grid */
    int gx = 14, gy = 80, cw = (gw - 28) / 7, first = weekday(year, month, 1), count = days_in(year, month), weeks = (first + count + 6) / 7, ch = (h - gy - 14) / weeks;
    for (int i = 0; i < 7; i++) { snprintf(text, sizeof(text), "%.3s", DAYS[i]); ui_txt_c(gx + i * cw + cw / 2, 66, text, 12, 1, i == 0 || i == 6 ? UI_FAINT : UI_SUB); }
    int prev = days_in(month ? year : year - 1, (month + 11) % 12);
    for (int i = 0; i < weeks * 7; i++) {
        int n = i - first + 1, cx = gx + i % 7 * cw, cy = gy + i / 7 * ch; bool other = n < 1 || n > count; int date = other ? (n < 1 ? stamp(month ? year : year - 1, (month + 11) % 12, prev + n) : stamp(month == 11 ? year + 1 : year, (month + 1) % 12, n - count)) : stamp(year, month, n); int cid = UI_ID(DAY, i);
        ui_hot(cid, cx, cy, cw, ch); bool on = date == selected;
        ui_box(cx + 2, cy + 2, cw - 4, ch - 4, 9, on ? 0x303A4C : ui_over(cid) ? 0x2B2C32 : other ? 0x1E1F22 : 0x242529); if (on) ui_stroke_color(cx + 2, cy + 2, cw - 4, ch - 4, 9, ui_accent, 220);
        snprintf(text, sizeof(text), "%d", date % 100); int nx = cx + 17, ny = cy + 17;
        if (date == now_date) { ui_dot(nx, ny, 11, ui_accent); ui_txt_c(nx, ny, text, 13, 1, 0xFFFFFF); } else ui_txt_c(nx, ny, text, 13, !other, other ? 0x55575F : i % 7 == 0 ? 0xFF7A72 : UI_TEXT);
        int row = 0, room = (ch - 34) / 19, all = 0; for (int e = 0; e < event_count; e++) all += events[e].date == date;
        for (int e = 0; e < event_count && row < room; e++) if (events[e].date == date) {
            int ey = cy + 30 + row * 19; if (row == room - 1 && all > room) { snprintf(text, sizeof(text), "+%d more", all - row); ui_txt_fit(cx + 10, ey + 8, cw - 18, text, 11, 0, UI_SUB); row++; break; }
            uint32_t t = tone(events[e].title); ui_tint(cx + 7, ey, cw - 14, 17, 5, t, other ? 30 : 60); ui_txt_fit(cx + 13, ey + 8, cw - 26, events[e].title, 11, 0, ui_shade(t, 55)); row++;
        }
        if (room < 1 && all) ui_dot(cx + cw - 14, cy + 14, 3, ui_accent);
    }
    if (!side) return;
    /* the selected day */
    int sx = gw; ui_fill(sx, 0, side, h, UI_SIDE); ui_vhair(sx, 0, h); snprintf(text, sizeof(text), "%d", selected % 100); ui_txt(sx + 20, 52, text, 44, 0, selected == now_date ? ui_shade(ui_accent, 15) : UI_TEXT); int nw = ui_txt_w(text, 44, 0);
    ui_txt(sx + 32 + nw, 42, DAYS[weekday(selected / 10000, selected / 100 % 100 - 1, selected % 100)], 15, 1, UI_TEXT); snprintf(text, sizeof(text), "%s %d", MONTHS[selected / 100 % 100 - 1], selected / 10000); ui_txt(sx + 32 + nw, 62, text, 13, 0, UI_SUB); ui_hair(sx + 16, 88, side - 32);
    int total = 0; for (int e = 0; e < event_count; e++) total += events[e].date == selected;
    if (!total) { ui_glyph(G_CALENDAR, sx + side / 2 - 16, 150, 32, UI_FAINT); ui_txt_c(sx + side / 2, 204, "Nothing planned", 14, 1, UI_SUB); ui_txt_c(sx + side / 2, 226, "Double-click a day to add", 12, 0, UI_FAINT); }
    ui_scroll_range(&day_scroll, h - 96 - 62, total * 62 + 8); ui_clip(sx, 96, side, h - 96 - 62); int at = 0;
    for (int e = 0; e < event_count; e++) if (events[e].date == selected) {
        int ey = 100 + at++ * 62 - (int)day_scroll.pos, eid = UI_ID(EVENT, e); if (ey > h || ey < -70) continue; bool over = ui_over(eid) || ui_over(UI_ID(REMOVE, e)); uint32_t t = tone(events[e].title);
        ui_hot(eid, sx + 14, ey, side - 28, 54); ui_box(sx + 14, ey, side - 28, 54, 9, over ? 0x33353C : 0x2B2C32); ui_box(sx + 22, ey + 11, 4, 32, 2, t); ui_txt_fit(sx + 36, ey + 19, side - (over ? 92 : 62), events[e].title, 14, 1, UI_TEXT); ui_txt(sx + 36, ey + 37, events[e].time[0] ? events[e].time : "All day", 12, 0, UI_SUB);
        if (over) ui_icon_button(UI_ID(REMOVE, e), sx + side - 48, ey + 13, 28, G_TRASH, UI_DANGER, "Delete event");
    }
    ui_unclip(); ui_button(UI_ID(ADD, 1), sx + 16, h - 48, side - 32, 34, "Add event", G_PLUS, UI_PRIMARY);
}
static int date_of(int cell) { int first = weekday(year, month, 1), n = cell - first + 1, count = days_in(year, month); if (n < 1) { int m = (month + 11) % 12, y = month ? year : year - 1; return stamp(y, m, days_in(y, m) + n); } if (n > count) return stamp(month == 11 ? year + 1 : year, (month + 1) % 12, n - count); return stamp(year, month, n); }
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit);
    switch (UI_KIND(hit)) {
    case DAY: { int date = date_of(i); if (app_clicks() == 2 && date == selected) add(); else choose(date); break; }
    case STEP: shift_month(i ? 1 : -1); break;
    case TODAY: choose(today()); break;
    case ADD: add(); break;
    case EVENT: if (app_clicks() == 2) edit(i); break;
    case REMOVE: drop(i); break;
    }
}
static int menu_event;
static void picked(int id) { if (id == 1) add(); else if (id == 2) edit(menu_event); else if (id == 3) drop(menu_event); else if (id == 4) choose(today()); }
static void context(int x, int y) {
    int hit = ui_at(x, y); menu_event = UI_INDEX(hit);
    if (UI_KIND(hit) == EVENT) { struct ui_item items[] = {{2, "Edit...", G_PENCIL, 0, NULL}, {0, NULL, 0, 0, NULL}, {3, "Delete", G_TRASH, UI_DANGER, NULL}}; ui_menu(x, y, items, 3, picked); }
    else { if (UI_KIND(hit) == DAY) choose(date_of(UI_INDEX(hit))); struct ui_item items[] = {{1, "New event...", G_PLUS, 0, "N"}, {4, "Go to today", G_CALENDAR, 0, "T"}}; ui_menu(x, y, items, 2, picked); }
}
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (sym == XKB_KEY_Left) shift_day(-1); else if (sym == XKB_KEY_Right) shift_day(1); else if (sym == XKB_KEY_Up) shift_day(-7); else if (sym == XKB_KEY_Down) shift_day(7);
    else if (sym == XKB_KEY_Page_Up) shift_month(mods & APP_SHIFT ? -12 : -1); else if (sym == XKB_KEY_Page_Down) shift_month(mods & APP_SHIFT ? 12 : 1); else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || utf8[0] == 'n' || (utf8[0] == 14)) add(); else if (sym == XKB_KEY_Home || utf8[0] == 't') choose(today());
    return true;
}
static void wheel(int x, int y, int dx, int dy) {
    (void)y; (void)dx; int w; window_content_px(0, NULL, NULL, &w, NULL); if (w >= 680 && x >= w - 250) { ui_scroll_by(&day_scroll, dy); return; }
    static int saved; saved += dy; if (saved >= 60) { saved = 0; shift_month(1); } else if (saved <= -60) { saved = 0; shift_month(-1); }
}
static bool tick(void) { static int shown; int t = today(); bool changed = t != shown; shown = t; return changed; }
static void cleanup(void) { free(events); }
int calendar_app_open(void) {
    static const struct app_hooks hooks = {.key = key, .context = context, .wheel = wheel, .tick = tick, .tick_ms = 1000, .cleanup = cleanup}; load(); choose(today());
    int id = window_create("Calendar", 0, 0, 100, 38, draw, NULL); if (id < 0) return id;
    app_size(920, 620, 480, 420); app_unified(52); app_hooks(&hooks); window_set_on_click(id, click); return id;
}
