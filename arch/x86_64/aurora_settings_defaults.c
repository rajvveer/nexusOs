/* Settings > Default Apps: which application opens each kind of file (and web links), the freedesktop.org MIME
 * associations of ~/.config/mimeapps.list (aurora_mime.h) that Files, `aurora-app open`, xdg-open and the desktop portal
 * use. Click a row to switch to the next application that can open that kind; every type of the kind changes together. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include "aurora_settings.h"
#include "aurora_mime.h"
#include "../../kernel/macui.h"
#include "../../kernel/appui.h"

static const struct { const char* label; const char* types[7]; } KINDS[] = {
    {"Web browser", {"x-scheme-handler/https", "x-scheme-handler/http", "text/html"}},
    {"Pictures", {"image/png", "image/jpeg", "image/gif", "image/bmp", "image/webp"}},
    {"PDF documents", {"application/pdf"}},
    {"Music", {"audio/mpeg", "audio/ogg", "audio/flac", "audio/x-wav", "audio/mp4"}},
    {"Videos", {"video/mp4", "video/x-matroska", "video/webm", "video/quicktime", "video/x-msvideo", "video/mpeg"}},
    {"Text", {"text/plain", "text/markdown"}},
    {"Archives", {"application/zip", "application/x-tar", "application/x-compressed-tar", "application/x-xz-compressed-tar", "application/x-zstd-compressed-tar", "application/gzip"}},
};
#define KIND_COUNT ((int)(sizeof(KINDS) / sizeof(*KINDS)))
static char current[KIND_COUNT][96]; static int counts[KIND_COUNT], page_y;
static void enter(void) {
    for (int k = 0; k < KIND_COUNT; k++) {
        struct aurora_mime_app app, list[16]; counts[k] = aurora_mime_candidates(KINDS[k].types[0], list, 16);
        snprintf(current[k], sizeof(current[k]), "%s", aurora_mime_default(KINDS[k].types[0], &app) ? app.name : "None");
    }
}
static void draw(int x, int y, int w, int h) {
    (void)h; page_y = y;
    appui_px_text(x + 20, y + 14, "Default Apps", APPUI_F_TITLE, APPUI_TEXT);
    appui_px_text(x + 20, y + 50, "Click a kind to open it with the next application that can. Files and links use these.", APPUI_F_SMALL, APPUI_SUBTLE);
    int cw = w - 32 < 620 ? w - 32 : 620;
    for (int k = 0; k < KIND_COUNT; k++) {
        int ry = y + 80 + k * 40; appui_px_card(x + 16, ry, cw, 34, 8, APPUI_PANEL);
        appui_px_text(x + 30, ry + 8, KINDS[k].label, APPUI_F_BODY, APPUI_TEXT);
        char right[140]; snprintf(right, sizeof(right), "%s%s", current[k], counts[k] > 1 ? "  >" : "");
        appui_px_text_r(x + 16 + cw - 14, ry + 8, right, APPUI_F_BODY, counts[k] ? APPUI_ACCENT : APPUI_FAINT);
    }
}
static void click(int x, int y) {
    (void)x; int ay = page_y + y; int k = (ay - (page_y + 80)) / 40; if (ay < page_y + 80 || k < 0 || k >= KIND_COUNT) return;
    struct aurora_mime_app list[16], now; int n = aurora_mime_candidates(KINDS[k].types[0], list, 16);
    if (!n) { settings_message("No installed application opens this kind."); return; }
    int at = 0; if (aurora_mime_default(KINDS[k].types[0], &now)) for (int i = 0; i < n; i++) if (!strcmp(list[i].id, now.id)) at = i;
    const struct aurora_mime_app* next = &list[(at + 1) % n]; bool ok = true;
    for (int t = 0; t < 7 && KINDS[k].types[t]; t++) ok &= aurora_mime_set_default(KINDS[k].types[t], next->id);
    settings_message(ok ? "Saved." : "Could not save ~/.config/mimeapps.list.");
    printf("[64] AURORA SETTINGS DEFAULT kind=%s app=%s ok=%d\n", KINDS[k].label, next->id, ok); fflush(stdout);
    enter();
}
const struct settings_page settings_defaults = {"defaults", "Default Apps", ICON_TASKS, enter, draw, click, NULL, NULL, NULL};
