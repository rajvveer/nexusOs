/* System Settings > Default Apps: which application opens each kind of file (and web links), the freedesktop.org MIME
 * associations of ~/.config/mimeapps.list (aurora_mime.h) that Files, `aurora-app open`, xdg-open and the desktop portal
 * use. Every type of a kind changes together. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include "aurora_mime.h"
#include "aurora_settings.h"
#include "aurora_ui.h"

enum { CHOOSE = 1 }; enum { APPS = 16 };
static const struct { const char* label; int glyph; uint32_t tint; const char* types[7]; } KINDS[] = {
    {"Web pages and links", G_GLOBE, 0x0A84FF, {"x-scheme-handler/https", "x-scheme-handler/http", "text/html"}},
    {"Pictures", G_IMAGE, 0x30D158, {"image/png", "image/jpeg", "image/gif", "image/bmp", "image/webp"}},
    {"PDF documents", G_BOOK, 0xFF453A, {"application/pdf"}},
    {"Music", G_MUSIC, 0xFF375F, {"audio/mpeg", "audio/ogg", "audio/flac", "audio/x-wav", "audio/mp4"}},
    {"Films", G_VIDEO, 0xBF5AF2, {"video/mp4", "video/x-matroska", "video/webm", "video/quicktime", "video/x-msvideo", "video/mpeg"}},
    {"Text", G_TEXT, 0xFF9F0A, {"text/plain", "text/markdown"}},
};
#define KIND_COUNT ((int)(sizeof(KINDS) / sizeof(*KINDS)))
static char current[KIND_COUNT][96], current_id[KIND_COUNT][96]; static int counts[KIND_COUNT], choosing, choices; static struct aurora_mime_app apps[APPS];
static void enter(void) {
    for (int k = 0; k < KIND_COUNT; k++) {
        struct aurora_mime_app app, list[APPS]; counts[k] = aurora_mime_candidates(KINDS[k].types[0], list, APPS); bool any = aurora_mime_default(KINDS[k].types[0], &app);
        snprintf(current[k], sizeof(current[k]), "%s", any ? app.name : "None"); snprintf(current_id[k], sizeof(current_id[k]), "%s", any ? app.id : "");
    }
}
static int draw(int x, int y, int w) {
    y = set_head(x, y, w, NULL, "What a double click in Files opens, and where links in other programs lead."); ui_card(x, y, w, KIND_COUNT * SET_ROW);
    for (int k = 0; k < KIND_COUNT; k++, y += SET_ROW) {
        if (k) set_line(x + 40, y, w - 40); set_badge(x + 16, y + 11, 28, KINDS[k].glyph, KINDS[k].tint); int bw = 190; set_row(x + 40, y, w - 40, SET_ROW, KINDS[k].label, NULL, bw);
        int bx = x + w - 16 - bw; ui_button(UI_ID(CHOOSE, k), bx, y + 9, bw, 32, "", G_NONE, counts[k] ? 0 : UI_OFF); ui_txt_fit(bx + 12, y + 25, bw - 40, current[k], 13, 0, counts[k] ? UI_TEXT : UI_FAINT); ui_glyph(G_DOWN, bx + bw - 24, y + 18, 14, UI_SUB); ui_note_button(bx, y + 9, bw, 32, current[k]);
    }
    return y;
}
static void pick(int id) {
    if (id < 1 || id > choices) return; const struct aurora_mime_app* app = &apps[id - 1]; bool ok = true; for (int t = 0; t < 7 && KINDS[choosing].types[t]; t++) ok &= aurora_mime_set_default(KINDS[choosing].types[t], app->id);
    if (!ok) settings_message("The choice could not be saved"); printf("[64] AURORA SETTINGS DEFAULT kind=%s app=%s ok=%d\n", KINDS[choosing].types[0], app->id, ok); fflush(stdout); enter();
}
static void click(int id, int x, int y) {
    int k = UI_INDEX(id); if (UI_KIND(id) != CHOOSE || k >= KIND_COUNT) return; choosing = k; choices = aurora_mime_candidates(KINDS[k].types[0], apps, APPS); struct ui_item items[APPS];
    for (int i = 0; i < choices; i++) items[i] = (struct ui_item){i + 1, apps[i].name, strcmp(apps[i].id, current_id[k]) ? G_NONE : G_CHECK, 0, NULL}; if (choices) ui_menu(x, y, items, choices, pick);
}
const struct settings_page settings_defaults = {"defaults", "Default Apps", G_OPEN, 0x64D2FF, "open with browser file type program association", enter, NULL, draw, NULL, click, NULL, NULL, NULL};
