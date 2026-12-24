/* Notification cards and the desktop's own short messages (aurora_banner.h). */
#include <stdio.h>
#include <string.h>
#include "aurora_banner.h"
#include "../../kernel/macui.h"
#include "../../kernel/menubar.h"

#define CARDS 3
#define SHOWN_MS 6000
enum { CARD_W = 372, GAP = 10, EDGE = 14, PAD = 14, ICON = 36, SHADOW = 24, LINE = 18, MESSAGE_H = 40 };
struct card { char app[48], title[128], body[320]; int icon, lines; uint32_t until; };
static struct card cards[CARDS]; static int count;

static int step(const char* s) { int n = 1; while ((s[n] & 0xC0) == 0x80) n++; return n; }   /* bytes of one character */
/* The bytes of text that fit in width; whole words when a space allows it. */
static int fits(const char* text, int width, int font, bool words) {
    char part[320]; int used = 0, space = 0;
    while (text[used]) {
        int next = used + step(text + used); if (next >= (int)sizeof(part)) break;
        memcpy(part, text, (size_t)next); part[next] = 0;
        if (ui_text_width(part, font) > width) return words && space ? space : used;
        if (text[used] == ' ') space = used;
        used = next;
    }
    return used;
}
static void line(int x, int y, const char* text, int width, int font, uint32_t color) {   /* one line, cut with an ellipsis */
    char part[330]; int all = (int)strlen(text), n = fits(text, width, font, false);
    if (n < all) { n = fits(text, width - 12, font, false); while (n && text[n - 1] == ' ') n--; }
    snprintf(part, sizeof(part), "%.*s%s", n, text, n < all ? "..." : ""); ui_text(x, y, part, font, color);
}
static int text_width(void) { return CARD_W - 2 * PAD - ICON - 12; }
static int body_lines(const char* body) {
    int n = 0; for (const char* p = body; *p && n < 3; n++) { int k = fits(p, text_width(), UF_UI, true); if (!k) break; p += k; while (*p == ' ') p++; }
    return n;
}
static int card_h(const struct card* c) { int h = PAD + 16 + 20 + c->lines * LINE + PAD - 2; return h < 64 ? 64 : h; }
static int card_y(int index) { int y = MENUBAR_H + EDGE; for (int i = 0; i < index; i++) y += card_h(&cards[i]) + GAP; return y; }
static int card_w(int screen_w) { return screen_w - 2 * EDGE < CARD_W ? screen_w - 2 * EDGE : CARD_W; }

void aurora_banner_post(const char* app, const char* title, const char* body, int icon, uint32_t now) {
    if (count == CARDS) count--;
    memmove(&cards[1], &cards[0], sizeof(cards[0]) * (size_t)count); count++;
    struct card* c = &cards[0]; snprintf(c->app, sizeof(c->app), "%s", app && app[0] ? app : "NexusOS");
    if (!title || !title[0]) { title = body ? body : ""; body = ""; }
    snprintf(c->title, sizeof(c->title), "%s", title); snprintf(c->body, sizeof(c->body), "%s", body ? body : "");
    c->icon = icon; c->lines = body_lines(c->body); c->until = now + SHOWN_MS;
}
void aurora_banner_dismiss(int index) {
    if (index < 0) { count = 0; return; }
    if (index < count) { memmove(&cards[index], &cards[index + 1], sizeof(cards[0]) * (size_t)(count - index - 1)); count--; }
}
bool aurora_banner_expire(uint32_t now) {
    bool gone = false; for (int i = count; i-- > 0;) if ((int32_t)(now - cards[i].until) >= 0) { aurora_banner_dismiss(i); gone = true; }
    return gone;
}
int aurora_banner_timeout(uint32_t now) {
    int left = -1; for (int i = 0; i < count; i++) { int32_t t = (int32_t)(cards[i].until - now); if (t < 0) t = 0; if (left < 0 || t < left) left = t; }
    return left;
}
bool aurora_banner_bounds(int screen_w, int* x, int* y, int* w, int* h) {
    if (!count) return false;
    *x = screen_w - EDGE - card_w(screen_w) - SHADOW; *y = MENUBAR_H; *w = screen_w - *x; *h = card_y(count) - GAP + SHADOW + 8 - *y; return true;
}
int aurora_banner_at(int screen_w, int x, int y) {
    int left = screen_w - EDGE - card_w(screen_w); if (x < left || x >= screen_w - EDGE) return -1;
    for (int i = 0; i < count; i++) if (y >= card_y(i) && y < card_y(i) + card_h(&cards[i])) return i;
    return -1;
}
void aurora_banner_draw(int screen_w) {
    for (int i = count; i-- > 0;) {
        const struct card* c = &cards[i]; int w = card_w(screen_w), h = card_h(c), x = screen_w - EDGE - w, y = card_y(i), tx = x + PAD + ICON + 12, tw = w - 2 * PAD - ICON - 12;
        ui_shadow(x, y, w, h, 16, 20, 90, 5); ui_rrect(x, y, w, h, 16, 0x24252B, 248); ui_rrect_stroke(x, y, w, h, 16, 0xFFFFFF, 26);
        if (c->icon >= 0) ui_icon(c->icon, x + PAD, y + PAD, ICON);
        else {
            char letter[8]; int n = step(c->app); if (n > 6) n = 6; memcpy(letter, c->app, (size_t)n); letter[n] = 0; if (letter[0] >= 'a' && letter[0] <= 'z') letter[0] -= 32;
            ui_rrect_vgrad(x + PAD, y + PAD, ICON, ICON, ICON * 23 / 100, 0x6B8CFF, 0x4A5BD8, 255); ui_text_center(x + PAD + ICON / 2, y + PAD + ICON / 2 - ui_font_height(UF_TITLE) / 2, letter, UF_TITLE, 0xFFFFFF);
        }
        line(tx, y + PAD - 2, c->app, tw, UF_SMALL, 0x9A9CA6); line(tx, y + PAD + 14, c->title, tw, UF_UIB, 0xFFFFFF);
        const char* p = c->body;
        for (int k = 0; k < c->lines && *p; k++) {
            int n = fits(p, tw, UF_UI, true); if (k == c->lines - 1) { line(tx, y + PAD + 35 + k * LINE, p, tw, UF_UI, 0xC9CAD1); break; }
            ui_text_n(tx, y + PAD + 35 + k * LINE, p, n, UF_UI, 0xC9CAD1); p += n; while (*p == ' ') p++;
        }
    }
}

/* ---- the desktop's own messages ---- */
static int message_box(const char* text, int screen_w, int* x) {
    int w = ui_text_width(text, UF_UI) + 40, most = screen_w - 40 < 900 ? screen_w - 40 : 900; if (w > most) w = most;
    *x = (screen_w - w) / 2; return w;
}
bool aurora_message_bounds(const char* text, int screen_w, int* x, int* y, int* w, int* h) {
    int box = message_box(text, screen_w, x); *x -= SHADOW; *w = box + 2 * SHADOW; *y = MENUBAR_H; *h = EDGE + MESSAGE_H + SHADOW + 6; return true;
}
void aurora_message_draw(const char* text, int screen_w) {
    int x, w = message_box(text, screen_w, &x), y = MENUBAR_H + EDGE; ui_shadow(x, y, w, MESSAGE_H, MESSAGE_H / 2, 18, 80, 4);
    ui_rrect(x, y, w, MESSAGE_H, MESSAGE_H / 2, 0x24252B, 248); ui_rrect_stroke(x, y, w, MESSAGE_H, MESSAGE_H / 2, 0xFFFFFF, 26);
    line(x + 20, y + MESSAGE_H / 2 - ui_font_height(UF_UI) / 2, text, w - 36, UF_UI, 0xF2F2F5);
}
