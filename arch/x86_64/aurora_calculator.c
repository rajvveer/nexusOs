/* Calculator: decimals, precedence, percent, parentheses, a live result and a history panel. */
#define _GNU_SOURCE
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_apps.h"
#include "aurora_host.h"
#include "aurora_ui.h"
#include "../../kernel/window.h"

enum { KEY = 1, HISTORY, PAST, WIPE };
static char line[200] = "", past_line[200] = ""; static bool finished;   /* finished: line is a result; a digit starts anew */
static struct { char line[200], result[64]; } past[60]; static int past_count; static bool show_past; static struct ui_scroll past_scroll;
static int flash = -1; static uint64_t flash_until;
#define PANEL 230

/* ---- arithmetic: sum := product (+- product)*, product := power (*%/ power)*, power := sign [^ power], % after a value ---- */
static const char* at; static bool bad;
static double sum(void);
static double value(bool* percent) {
    double v = 0; *percent = false;
    if (*at == '-') { at++; bool p; v = -value(&p); *percent = p; return v; }
    if (*at == '+') { at++; return value(percent); }
    if (*at == '(') { at++; v = sum(); if (*at == ')') at++; }   /* a missing ) at the end is fine while typing */
    else if (*at == 'r') { at++; bool p; v = sqrt(value(&p)); }
    else if (isdigit((unsigned char)*at) || *at == '.') { char* end; v = strtod(at, &end); at = end; }
    else { bad = true; return 0; }
    while (*at == '%') { at++; v /= 100; *percent = true; }
    if (*at == '^') { at++; bool p; v = pow(v, value(&p)); *percent = false; }
    return v;
}
static double product(bool* percent) {
    double v = value(percent);
    while (!bad && (*at == '*' || *at == '/' || *at == '(')) { char op = *at == '(' ? '*' : *at++; bool p; double r = value(&p); v = op == '*' ? v * r : v / r; *percent = false; }
    return v;
}
static double sum(void) {
    bool p; double v = product(&p);
    while (!bad && (*at == '+' || *at == '-')) { char op = *at++; double r = product(&p); if (p) r *= v; v = op == '+' ? v + r : v - r; }   /* 200 + 10 % = 220 */
    return v;
}
static bool evaluate(const char* text, double* out) {
    char trimmed[200]; snprintf(trimmed, sizeof(trimmed), "%s", text); size_t n = strlen(trimmed); while (n && strchr("+-*/^.(r", trimmed[n - 1])) trimmed[--n] = 0;
    if (!n) return false;
    at = trimmed; bad = false; *out = sum(); return !bad && !*at;
}
static void show_number(double v, char* out, size_t size) {
    if (isnan(v)) snprintf(out, size, "Not a number"); else if (isinf(v)) snprintf(out, size, "Cannot divide by zero"); else { if (fabs(v) < 1e-300) v = 0; snprintf(out, size, "%.12g", v); }
}
static void pretty(const char* in, char* out, size_t size) {   /* digit groups and typographic operators */
    size_t used = 0; *out = 0;
    while (*in && used + 40 < size) {
        if (isdigit((unsigned char)*in)) {
            int n = 0; while (isdigit((unsigned char)in[n])) n++;
            for (int i = 0; i < n && used + 8 < size; i++) { out[used++] = in[i]; if (n - i > 1 && (n - i - 1) % 3 == 0) out[used++] = ','; }
            in += n; if (*in == '.') { out[used++] = *in++; while (isdigit((unsigned char)*in) && used + 8 < size) out[used++] = *in++; }
            if (*in == 'e' && (in[1] == '+' || in[1] == '-')) { out[used++] = 'e'; out[used++] = in[1]; in += 2; }
            out[used] = 0; continue;
        }
        const char* sign = *in == '*' ? " \xC3\x97 " : *in == '/' ? " \xC3\xB7 " : *in == '-' ? (used ? " \xE2\x88\x92 " : "\xE2\x88\x92") : *in == '+' ? " + " : *in == 'r' ? "\xE2\x88\x9A" : NULL;
        if (sign && *in == '-' && used && (in[-1] == '(' || strchr("+-*/^", in[-1]))) sign = "\xE2\x88\x92";
        if (sign) used += (size_t)snprintf(out + used, size - used, "%s", sign); else { out[used++] = *in; out[used] = 0; }
        in++;
    }
}
/* ---- editing ---- */
static void put(char c) {
    size_t n = strlen(line); char last = n ? line[n - 1] : 0; bool op = strchr("+-*/^", c) != NULL;
    if (finished && !op && c != '%') { line[0] = 0; n = 0; last = 0; } finished = false; past_line[0] = 0; if (isalpha((unsigned char)line[0]) && line[0] != 'r') { line[0] = 0; n = 0; last = 0; }
    if (op && !n) { if (c == '-') { strcpy(line, "-"); } else if (c != '-') { snprintf(line, sizeof(line), "0%c", c); } return; }
    if (op && last && strchr("+-*/^", last)) { if (c == '-' && last != '-') { if (n + 1 < sizeof(line)) { line[n] = c; line[n + 1] = 0; } return; } line[n - 1] = c; return; }
    if (c == '%' && (!n || !(isdigit((unsigned char)last) || last == ')' || last == '.'))) return;
    if (c == '.') { size_t i = n; while (i && isdigit((unsigned char)line[i - 1])) i--; if (i && line[i - 1] == '.') return; if (i == n) { if (n + 2 < sizeof(line)) strcat(line, "0"); n++; } }
    if (c == ')') { int open = 0; for (size_t i = 0; i < n; i++) open += line[i] == '(' ? 1 : line[i] == ')' ? -1 : 0; if (open <= 0) return; }
    if (isdigit((unsigned char)c) && (last == ')' || last == '%')) { if (n + 1 < sizeof(line)) { line[n++] = '*'; line[n] = 0; } }
    if (isdigit((unsigned char)c) && last == '0' && (n == 1 || strchr("+-*/^(", line[n - 2]))) n--;   /* 05 -> 5 */
    if (n + 1 < sizeof(line)) { line[n] = c; line[n + 1] = 0; }
}
static void negate(void) {   /* the last number changes its sign */
    size_t n = strlen(line), i = n; finished = false; while (i && (isdigit((unsigned char)line[i - 1]) || line[i - 1] == '.')) i--;
    if (i == n) return;
    if (i && line[i - 1] == '-' && (i == 1 || strchr("+-*/^(", line[i - 2]))) memmove(line + i - 1, line + i, n - i + 1);
    else if (n + 1 < sizeof(line)) { memmove(line + i + 1, line + i, n - i + 1); line[i] = '-'; }
}
static void equals(void) {
    double v; char result[64]; if (!line[0] || finished || !evaluate(line, &v)) return;
    show_number(v, result, sizeof(result)); if (past_count == 60) { memmove(past, past + 1, sizeof(past[0]) * 59); past_count--; }
    snprintf(past[past_count].line, sizeof(past[0].line), "%s", line); snprintf(past[past_count++].result, sizeof(past[0].result), "%s", result);
    snprintf(past_line, sizeof(past_line), "%s", line); snprintf(line, sizeof(line), "%s", result); finished = true; past_scroll.target = 0;
    printf("[64] AURORA CALCULATOR %s = %s\n", past_line, result); fflush(stdout);
}
static void erase(void) { size_t n = strlen(line); if (finished || (n && isalpha((unsigned char)line[0]))) { line[0] = past_line[0] = 0; finished = false; } else if (n) line[n - 1] = 0; }
static const struct { char act; const char* label; int glyph; } KEYS[20] = {
    {'C', "AC", 0}, {'(', "( )", 0}, {'%', "%", 0}, {'/', "\xC3\xB7", 0}, {'7', "7", 0}, {'8', "8", 0}, {'9', "9", 0}, {'*', "\xC3\x97", 0}, {'4', "4", 0}, {'5', "5", 0}, {'6', "6", 0}, {'-', "\xE2\x88\x92", G_MINUS},
    {'1', "1", 0}, {'2', "2", 0}, {'3', "3", 0}, {'+', "+", G_PLUS}, {'s', "+/\xE2\x88\x92", 0}, {'0', "0", 0}, {'.', ".", 0}, {'=', "=", 0}};
static void act(char c) {
    if (c == 'C') { line[0] = past_line[0] = 0; finished = false; } else if (c == 's') negate(); else if (c == '=') equals();
    else if (c == '(') { int open = 0; size_t n = strlen(line); for (size_t i = 0; i < n; i++) open += line[i] == '(' ? 1 : line[i] == ')' ? -1 : 0; char last = n ? line[n - 1] : 0; put(open > 0 && (isdigit((unsigned char)last) || last == ')' || last == '%') && !finished ? ')' : '('); }
    else put(c);
    for (int i = 0; i < 20; i++) if (KEYS[i].act == c || (c == ')' && KEYS[i].act == '(')) { flash = i; flash_until = app_ms() + 110; }
}
/* ---- window ---- */
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int x, y, w, h; window_content_px(id, &x, &y, &w, &h); int panel = show_past && w >= 300 + PANEL ? PANEL : 0, kw = w - panel;
    ui_icon_button(UI_ID(HISTORY, 0), kw - 42, 9, 32, G_CLOCK, show_past ? UI_ON : 0, "History");
    char text[420], big[420]; double v; int right = kw - 20;
    pretty(past_line, text, sizeof(text)); if (finished) { strcat(text, " ="); ui_txt_r(right, 66, ui_txt_w(text, 15, 0) > kw - 40 ? "..." : text, 15, 0, UI_FAINT); }
    pretty(line[0] ? line : "0", big, sizeof(big)); int px = 46; while (px > 20 && ui_txt_w(big, px, 0) > kw - 40) px -= 2;
    const char* tail = big; while (*tail && ui_txt_w(tail, px, 0) > kw - 40) { tail++; while (((unsigned char)*tail & 0xC0) == 0x80) tail++; }   /* a long line shows its end */
    ui_txt_r(right, 104, tail, px, 0, UI_TEXT);
    if (!finished && evaluate(line, &v) && strpbrk(line + 1, "+-*/^%(r")) { char number[64], shown[100]; show_number(v, number, sizeof(number)); pretty(number, shown, sizeof(shown)); snprintf(text, sizeof(text), "= %s", shown); ui_txt_r(right, 146, text, 18, 0, UI_SUB); }
    int gap = 9, top = 172, bw = (kw - 32 - 3 * gap) / 4, bh = (h - top - 16 - 4 * gap) / 5;
    for (int i = 0; i < 20; i++) {
        int kx = 16 + i % 4 * (bw + gap), ky = top + i / 4 * (bh + gap), kid = UI_ID(KEY, i); char k = KEYS[i].act; bool digit = isdigit((unsigned char)k) || k == '.' || k == 's', op = i % 4 == 3; ui_hot(kid, kx, ky, bw, bh);
        uint32_t fill = k == '=' ? ui_accent : op ? 0x3B4A63 : digit ? 0x2D2E34 : 0x3E4048; if (op && k != '=') fill = ui_mix_colors(0x2D2E34, ui_accent, 90);
        bool down = ui_held(kid) || (flash == i && app_ms() < flash_until); if (down) fill = ui_shade(fill, 22); else if (ui_over(kid)) fill = ui_shade(fill, 8);
        int radius = bh / 2 < 16 ? bh / 2 : 16; ui_box(kx, ky, bw, bh, radius, fill); ui_stroke(kx, ky, bw, bh, radius, 12);
        const char* label = k == 'C' && line[0] && !finished ? "C" : KEYS[i].label; uint32_t ink = k == '=' ? 0xFFFFFF : op ? ui_shade(ui_accent, 45) : digit ? UI_TEXT : 0xD8DAE0;
        if (KEYS[i].glyph) ui_glyph(KEYS[i].glyph, kx + bw / 2 - 12, ky + bh / 2 - 12, 24, ink); else ui_txt_c(kx + bw / 2, ky + bh / 2, label, op ? 28 : digit && k != 's' ? 23 : 18, 0, ink);
        ui_note_button(kx, ky, bw, bh, KEYS[i].label);
    }
    if (!panel) return;
    ui_fill(kw, 0, panel, h, UI_SIDE); ui_vhair(kw, 0, h); ui_txt(kw + 16, 26, "History", 14, 1, UI_TEXT);
    if (past_count) ui_icon_button(UI_ID(WIPE, 0), w - 42, 10, 32, G_TRASH, 0, "Clear history"); else ui_txt_c(kw + panel / 2, h / 2, "No calculations yet", 13, 0, UI_FAINT);
    ui_scroll_range(&past_scroll, h - 56, past_count * 58 + 8); ui_clip(kw, 52, panel, h - 52);
    for (int i = 0; i < past_count; i++) {
        int n = past_count - 1 - i, ry = 54 + i * 58 - (int)past_scroll.pos; if (ry > h || ry < -60) continue;
        ui_hot(UI_ID(PAST, n), kw + 8, ry, panel - 16, 54); if (ui_over(UI_ID(PAST, n))) ui_box(kw + 8, ry, panel - 16, 54, 8, UI_CARD2);
        pretty(past[n].line, text, sizeof(text)); ui_txt_fit(kw + 18, ry + 17, panel - 36, text, 12, 0, UI_SUB); pretty(past[n].result, text, sizeof(text)); ui_txt_fit(kw + 18, ry + 37, panel - 36, text, 17, 1, UI_TEXT);
    }
    ui_unclip(); ui_scrollbar(UI_ID(HISTORY, 1), w - 9, 54, h - 60, &past_scroll);
}
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), i = UI_INDEX(hit);
    switch (UI_KIND(hit)) {
    case KEY: act(KEYS[i].act); break;
    case HISTORY: if (i == 0) show_past = !show_past; if (show_past) { int w, h; window_content_px(0, NULL, NULL, &w, &h); if (w < 300 + PANEL) ui_toast("Make the window wider to see the history."); } break;
    case PAST: if (i < past_count) { snprintf(line, sizeof(line), "%s", past[i].result); past_line[0] = 0; finished = true; } break;
    case WIPE: past_count = 0; break;
    }
}
static void pasted(const char* text, size_t size) { for (size_t i = 0; i < size && i < 100; i++) if (isdigit((unsigned char)text[i]) || strchr(".+-*/()^%", text[i])) { finished = finished && i > 0; put(text[i]); } }
static void picked(int id) { if (id == 1) app_copy(line, strlen(line)); else if (id == 2) app_paste(pasted); }
static void context(int x, int y) { struct ui_item items[] = {{1, "Copy", G_COPY, line[0] ? 0 : UI_OFF, "Ctrl+C"}, {2, "Paste", G_PASTE, 0, "Ctrl+V"}}; ui_menu(x, y, items, 2, picked); }
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (mods & APP_CTRL) { if (sym == XKB_KEY_c) picked(1); else if (sym == XKB_KEY_v) picked(2); else if (sym == XKB_KEY_h) show_past = !show_past; return true; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) act('='); else if (sym == XKB_KEY_BackSpace) erase(); else if (sym == XKB_KEY_Escape || sym == XKB_KEY_Delete) act('C');
    else if (utf8[0] && !utf8[1]) { char c = utf8[0]; if (c == ',') c = '.'; if (c == 'x' || c == 'X') c = '*'; if (c == 'c' || c == 'C') c = 'C'; if (c == '(' || c == ')') { put(c); return true; } if (strchr("0123456789.+-*/%^=C", c)) act(c); }
    return true;
}
static void wheel(int x, int y, int dx, int dy) { (void)x; (void)y; (void)dx; if (show_past) ui_scroll_by(&past_scroll, dy); }
static void drag(int x, int y, int phase) { static bool bar; if (phase == 0) bar = ui_at(x, y) == UI_ID(HISTORY, 1); int h; window_content_px(0, NULL, NULL, NULL, &h); if (bar) ui_scroll_drag(&past_scroll, y, 54, h - 60, phase); }
static bool tick(void) { if (flash < 0 || app_ms() < flash_until) return false; flash = -1; return true; }
int calculator_app_open(void) {
    static const struct app_hooks hooks = {.key = key, .context = context, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 60};
    int id = window_create("Calculator", 0, 0, 40, 32, draw, NULL); if (id < 0) return id;
    app_size(330, 520, 280, 420); app_unified(50); app_hooks(&hooks); window_set_on_click(id, click); return id;
}
