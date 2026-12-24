/* aurora-app screenshare: the consent dialog of screen sharing (xdg-desktop-portal-aurora's ScreenCast, nexus_screencast.c).
 * Environment (the portal backend starts it in the requesting user's session):
 *   AURORA_DIALOG_FD        descriptor the choice is written to: the chosen items' keys, one per line ("output NAME",
 *                           "window IDENTIFIER")
 *   AURORA_DIALOG_ITEMS     the choices: lines "KEY\tLABEL" (KEY "output NAME" or "window IDENTIFIER")
 *   AURORA_DIALOG_APP       who asks (application id); AURORA_DIALOG_MULTIPLE 1: several may be chosen; AURORA_DIALOG_TITLE
 *   AURORA_DIALOG_REMOTE    RemoteDesktop (desk3 round 2): what the application will control ("your keyboard and pointer");
 *                           the dialog then asks to allow that (and to share the chosen screen, if it lists any); an item
 *                           "input KEY" stands for the remote control alone
 * Keyboard: Up/Down select, Space marks (multiple), Tab or Left/Right moves between "Cancel", which has the focus first, and
 * "Share"; Enter presses the one with the focus, Esc cancels. A double click on a screen or window shares it, but only the
 * button allows remote control. A program can open this dialog while the user types in another window, so nothing counts
 * before the window has had the keyboard for a moment (app_calm). Nothing is shared unless the user chooses: closing the
 * window cancels. Exit 0 with a choice, 1 cancelled, 2 bad parameters. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "aurora_sharepicker.h"
#include <xkbcommon/xkbcommon.h>
#include "aurora_host.h"
#include "aurora_mime.h"
#include "aurora_ui.h"
#include "../../kernel/window.h"

#define MAX_ITEMS 64
struct item { char key[80], label[160]; bool window, marked, input; };
enum { ITEM = 1, SHARE, CANCEL, BAR };
static struct item items[MAX_ITEMS]; static int count, selected, screens; static struct ui_scroll scroll;
static bool multiple, cancel_focus = true; static int result_fd = -1;
static char app[128], heading[256], remote[96], title[96];

static void finish(bool share) {
    char out[MAX_ITEMS * 82] = ""; size_t used = 0; int n = 0;
    for (int i = 0; share && i < count; i++) if (multiple ? items[i].marked : i == selected) {
        int k = snprintf(out + used, sizeof(out) - used, "%s\n", items[i].key); if (k > 0 && (size_t)k < sizeof(out) - used) { used += (size_t)k; n++; } }
    if (share && multiple && !n && selected < count) { snprintf(out, sizeof(out), "%s\n", items[selected].key); used = strlen(out); n = 1; }   /* nothing marked: the highlighted one */
    bool ok = share && n && result_fd >= 0 && write(result_fd, out, used) == (ssize_t)used;
    if (result_fd >= 0) close(result_fd);
    printf("[64] AURORA SHARE PICKER %s %s", ok ? "SHARE" : "CANCEL", ok ? out : "\n"); fflush(stdout);
    exit(ok ? 0 : 1);
}
static bool chosen(void) { if (!multiple) return true; for (int i = 0; i < count; i++) if (items[i].marked) return true; return false; }
enum { ROW = 52, HEAD = 30, LIST_TOP = UI_HEADER + 92, FOOT = 72 };
static int item_y(int index) { return (index >= screens && screens ? HEAD : 0) + HEAD + index * ROW; }   /* in the list */
static void show(int index) { selected = index < 0 ? 0 : index >= count ? count - 1 : index; ui_scroll_show(&scroll, item_y(selected) - HEAD, item_y(selected) + ROW); }
static bool picker_key(uint32_t sym, unsigned mods, const char* utf8) {
    (void)mods; (void)utf8; if (!app_calm(true)) return true;
    if (sym == XKB_KEY_Escape) finish(false);
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) finish(!cancel_focus);
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Left || sym == XKB_KEY_Right) { cancel_focus = !cancel_focus; return true; }
    if (sym == XKB_KEY_Up) { show(selected - 1); return true; }
    if (sym == XKB_KEY_Down) { show(selected + 1); return true; }
    if (sym == XKB_KEY_space && multiple) { items[selected].marked = !items[selected].marked; return true; }
    return false;
}
static void picker_click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit); if (!app_calm(true)) return;
    if (UI_KIND(hit) == CANCEL) finish(false);
    if (UI_KIND(hit) == SHARE && chosen()) finish(true);
    if (UI_KIND(hit) != ITEM || i >= count) return;
    selected = i; if (multiple) items[i].marked = !items[i].marked; else if (app_clicks() == 2 && !remote[0]) finish(true);
}
static bool picker_tick(void) { static bool shown; bool calm = app_calm(false); if (calm == shown) return false; shown = calm; return true; }   /* the buttons go on */
static void picker_wheel(int x, int y, int dx, int dy) { (void)x; (void)y; (void)dx; ui_scroll_by(&scroll, dy); }
static void picker_draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int w, h; window_content_px(id, NULL, NULL, &w, &h); bool input_only = items[0].input;
    const int head = UI_HEADER + 8; ui_txt_c(w / 2, 27, title, 15, 1, UI_TEXT);
    ui_grad(24, head + 4, 46, 46, 12, ui_shade(UI_PURPLE, 14), ui_shade(UI_PURPLE, -14)); ui_glyph(remote[0] ? G_MOUSE : G_DISPLAY, 35, head + 15, 24, 0xFFFFFF);
    int y = ui_para(84, head, w - 108, heading, 16, 22, UI_TEXT, 2);
    ui_para(84, y + 2, w - 108, input_only ? "It can type and click as you until it ends the session." : multiple ? "Choose what to share. You can take several." : "Choose a screen or a window.", 13, 18, UI_SUB, 1);
    int view = h - LIST_TOP - FOOT, total = item_y(count - 1) + ROW + 8; ui_scroll_range(&scroll, view, total); ui_hair(0, LIST_TOP - 1, w); ui_clip(0, LIST_TOP, w, view);
    int top = LIST_TOP - (int)scroll.pos;
    if (screens) ui_txt(24, top + 18, input_only ? "Remote control" : screens > 1 ? "Screens" : "Whole screen", 12, 1, UI_FAINT);
    if (screens < count) ui_txt(24, top + item_y(screens) - 12, "Windows", 12, 1, UI_FAINT);
    for (int i = 0; i < count; i++) {
        int ry = top + item_y(i), hot = UI_ID(ITEM, i); if (ry + ROW < LIST_TOP || ry > LIST_TOP + view) continue;
        bool on = multiple ? items[i].marked : i == selected; ui_row(hot, 16, ry, w - 32, ROW - 4, i == selected); ui_note_button(16, ry, w - 32, ROW - 4, items[i].label);
        ui_box(28, ry + 9, 40, 30, 6, items[i].window ? UI_CARD2 : 0x3A3470); ui_glyph(items[i].input ? G_KEYBOARD : items[i].window ? G_LAYERS : G_DISPLAY, 38, ry + 14, 20, items[i].window ? UI_SUB : 0xD5CCFF);
        ui_txt_fit(82, ry + 24, w - 150, items[i].label, 14, 0, UI_TEXT);
        if (on) ui_glyph(G_CHECK_CIRCLE, w - 52, ry + 14, 20, ui_shade(ui_accent, 20)); else if (multiple) ui_glyph(G_CIRCLE, w - 52, ry + 14, 20, UI_FAINT);
    }
    ui_unclip(); ui_scrollbar(UI_ID(BAR, 0), w - 12, LIST_TOP, view, &scroll); ui_hair(0, h - FOOT, w);
    ui_glyph(G_SHIELD, 24, h - FOOT + 28, 16, UI_FAINT); ui_txt_fit(48, h - FOOT + 36, w - 290, remote[0] ? "Allow only programs you trust." : "Stop it any time from the menu bar.", 12, 0, UI_SUB);
    int wait = app_calm(false) ? 0 : UI_OFF; ui_button(UI_ID(CANCEL, 0), w - 228, h - FOOT + 19, 100, 34, "Cancel", 0, wait | (cancel_focus ? UI_PRIMARY : 0));
    ui_button(UI_ID(SHARE, 0), w - 120, h - FOOT + 19, 100, 34, remote[0] ? "Allow" : "Share", 0, wait | (cancel_focus ? 0 : UI_PRIMARY) | (chosen() ? 0 : UI_OFF));
}
static void copy_env(char* out, size_t size, const char* key, const char* fallback) {
    const char* v = getenv(key); snprintf(out, size, "%s", v ? v : fallback);
    for (char* p = out; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
}
int aurora_sharepicker_open(void) {
    const char* fd = getenv("AURORA_DIALOG_FD"); char* end; long n = fd ? strtol(fd, &end, 10) : -1;
    if (!fd || *end || n < 3 || n > 1024 || fcntl((int)n, F_GETFD) < 0) { fprintf(stderr, "aurora-app screenshare: AURORA_DIALOG_FD missing or invalid\n"); exit(2); }
    result_fd = (int)n;
    const char* list = getenv("AURORA_DIALOG_ITEMS"); if (!list || !*list) { fprintf(stderr, "aurora-app screenshare: nothing to choose from\n"); exit(2); }
    char* copy = strdup(list); if (!copy) exit(2);
    for (char* save = NULL, *line = strtok_r(copy, "\n", &save); line && count < MAX_ITEMS; line = strtok_r(NULL, "\n", &save)) {
        char* tab = strchr(line, '\t'); if (!tab) continue; *tab = 0;
        bool window = !strncmp(line, "window ", 7), input = !strncmp(line, "input ", 6); if (!window && !input && strncmp(line, "output ", 7)) continue;
        if (input && count) continue;   /* the remote control alone: one item */
        struct item* it = &items[count]; snprintf(it->key, sizeof(it->key), "%s", line); snprintf(it->label, sizeof(it->label), "%s", tab + 1); it->window = window; it->input = input;
        for (char* p = it->label; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
        count++;
    }
    free(copy);
    if (!count) exit(2);
    for (int i = 0; i < count; i++) if (!items[i].window) {   /* screens first */
        if (i != screens) { struct item t = items[i]; memmove(&items[screens + 1], &items[screens], (size_t)(i - screens) * sizeof(*items)); items[screens] = t; }
        screens++;
    }
    copy_env(app, sizeof(app), "AURORA_DIALOG_APP", "An application");
    const char* m = getenv("AURORA_DIALOG_MULTIPLE"); multiple = m && !strcmp(m, "1");
    copy_env(remote, sizeof(remote), "AURORA_DIALOG_REMOTE", "");
    if (items[0].input && count > 1) count = 1;   /* "input" never mixes with screens */
    if (!remote[0] && items[0].input) exit(2);
    static struct aurora_mime_app known; char id_file[140], who[128]; snprintf(id_file, sizeof(id_file), "%s.desktop", app); snprintf(who, sizeof(who), "%s", !strchr(app, '/') && aurora_mime_find(id_file, &known) && known.name[0] ? known.name : app);   /* "Google Chrome", not "google-chrome" */
    if (remote[0]) snprintf(heading, sizeof(heading), "%.100s wants to control %.80s%s", who, remote, items[0].input ? "." : " and see your screen.");
    else snprintf(heading, sizeof(heading), "%.120s wants to share your screen.", who);
    copy_env(title, sizeof(title), "AURORA_DIALOG_TITLE", "Share Your Screen");
    printf("[64] AURORA SHARE PICKER items=%d screens=%d app=%s%s\n", count, screens, app, remote[0] ? " remote=1" : ""); fflush(stdout);
    static const struct app_hooks hooks = {.key = picker_key, .wheel = picker_wheel, .tick = picker_tick, .tick_ms = 100};
    int id = window_create(title, 0, 0, 70, 24, picker_draw, NULL); if (id < 0) return id;
    app_size(560, LIST_TOP + FOOT + (count > 7 ? 7 * ROW + 2 * HEAD : item_y(count - 1) + ROW + 12), 440, 360); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, picker_click); return id;
}
