/* aurora-app screenshare: the consent dialog of screen sharing (xdg-desktop-portal-aurora's ScreenCast, nexus_screencast.c).
 * Environment (the portal backend starts it in the requesting user's session):
 *   AURORA_DIALOG_FD        descriptor the choice is written to: the chosen items' keys, one per line ("output NAME",
 *                           "window IDENTIFIER")
 *   AURORA_DIALOG_ITEMS     the choices: lines "KEY\tLABEL" (KEY "output NAME" or "window IDENTIFIER")
 *   AURORA_DIALOG_APP       who asks (application id); AURORA_DIALOG_MULTIPLE 1: several may be chosen; AURORA_DIALOG_TITLE
 *   AURORA_DIALOG_REMOTE    RemoteDesktop (desk3 round 2): what the application will control ("your keyboard and pointer");
 *                           the dialog then asks to allow that (and to share the chosen screen, if it lists any); an item
 *                           "input KEY" stands for the remote control alone
 * Keyboard: Up/Down select, Space marks (multiple), Enter or "Share" shares, Esc or "Cancel" cancels. Nothing is shared
 * unless the user chooses: closing the window cancels. Exit 0 with a choice, 1 cancelled, 2 bad parameters. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "aurora_sharepicker.h"
#include "../../kernel/window.h"
#include "../../kernel/appui.h"
#include "../../kernel/macui.h"

#define MAX_ITEMS 64
struct item { char key[80], label[160]; bool window, marked, input; };
static struct item items[MAX_ITEMS]; static int count, selected, scroll, rows = 1, screens;
static bool multiple, cancel_focus; static int result_fd = -1;
static char app[128], heading[256], remote[96];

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
static void picker_key(int id, char key) {
    (void)id; unsigned char k = (unsigned char)key;
    if (key == 27) finish(false);
    if (key == '\t') { cancel_focus = !cancel_focus; return; }
    if (k == 0x80 && selected > 0) selected--;
    if (k == 0x81 && selected + 1 < count) selected++;
    if (key == ' ' && multiple && selected < count) items[selected].marked = !items[selected].marked;
    if (key == '\n') finish(!cancel_focus);
}
static int list_top(void) { return 76; }
static int row_y(int index) { return list_top() + (index - scroll) * 30 + (index >= screens && screens > 0 && scroll <= screens ? 26 : 0) + 26; }
static void picker_click(int id, int x, int y) {
    int cx, cy, w, h; window_content_px(id, &cx, &cy, &w, &h); (void)cx; (void)cy;
    if (y >= h - 52 && y < h - 16) { if (x >= w - 250 && x < w - 140) finish(false); if (x >= w - 130 && x < w - 20) finish(true); return; }
    for (int i = scroll; i < count && i < scroll + rows; i++) {
        int ry = row_y(i); if (y >= ry && y < ry + 28) {
            if (multiple) items[i].marked = !items[i].marked;
            if (i == selected && !multiple) finish(true);
            selected = i; cancel_focus = false; return;
        }
    }
}
static void picker_draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int x, y, w, h; window_content_px(id, &x, &y, &w, &h); appui_px_fill(x, y, w, h, APPUI_BG);
    appui_px_text(x + 20, y + 14, heading, APPUI_F_BOLD, APPUI_TEXT);
    bool input_only = count && items[0].input;
    appui_px_text(x + 20, y + 40, input_only ? "It can type and click as you until it ends the session." : multiple ? "Choose what to share (Space marks several):" : "Choose a screen or a window to share:", APPUI_F_BODY, APPUI_SUBTLE);
    rows = (h - list_top() - 120) / 30; if (rows < 1) rows = 1;
    if (selected < scroll) scroll = selected; if (selected >= scroll + rows) scroll = selected - rows + 1;
    int top = list_top();
    if (scroll < screens || !screens) appui_px_text(x + 20, y + top + 4, input_only ? "Remote control" : screens ? "Entire screen" : "Windows", APPUI_F_SMALL, APPUI_FAINT);
    for (int i = scroll; i < count && i < scroll + rows; i++) {
        if (i == screens && screens > 0 && i > scroll) appui_px_text(x + 20, y + row_y(i) - 22, "Windows", APPUI_F_SMALL, APPUI_FAINT);
        int ry = y + row_y(i); appui_px_row(x + 12, ry, w - 24, 28, i == selected && !cancel_focus);
        ui_icon(items[i].window ? ICON_GENERIC : ICON_MONITOR, x + 20, ry + 4, 20);
        char label[200]; snprintf(label, sizeof(label), "%s%s", multiple ? (items[i].marked ? "[x] " : "[ ] ") : "", items[i].label);
        appui_px_text(x + 50, ry + 4, label, APPUI_F_BODY, APPUI_TEXT);
    }
    appui_px_sep(x, y + h - 66, w);
    appui_px_text(x + 20, y + h - 46, remote[0] ? "Allow only apps you trust." : "Stop it from the menu bar.", APPUI_F_SMALL, APPUI_SUBTLE);
    appui_px_button(x + w - 250, y + h - 52, 110, 34, "Cancel", cancel_focus); appui_px_button(x + w - 130, y + h - 52, 110, 34, remote[0] ? "Allow" : "Share", !cancel_focus);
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
    if (remote[0]) snprintf(heading, sizeof(heading), "%.100s wants to control %.80s%s", app, remote, items[0].input ? "." : " and see your screen.");
    else snprintf(heading, sizeof(heading), "%.120s wants to share your screen.", app);
    char title[96]; copy_env(title, sizeof(title), "AURORA_DIALOG_TITLE", "Share Your Screen");
    printf("[64] AURORA SHARE PICKER items=%d screens=%d app=%s%s\n", count, screens, app, remote[0] ? " remote=1" : ""); fflush(stdout);
    int id = window_create(title, 0, 0, 70, 24, picker_draw, picker_key); window_set_on_click(id, picker_click); return id;
}
