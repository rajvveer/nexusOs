#define _GNU_SOURCE
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <xkbcommon/xkbcommon.h>
#include "aurora_area.h"
#include "aurora_host.h"

#define UNDO 400
#define TAB 4
static size_t next(const struct text_area* a, size_t i) { if (i < a->len) i++; while (i < a->len && ((unsigned char)a->text[i] & 0xC0) == 0x80) i++; return i; }
static size_t prev(const struct text_area* a, size_t i) { if (i) i--; while (i && ((unsigned char)a->text[i] & 0xC0) == 0x80) i--; return i; }
static bool word(const struct text_area* a, size_t i) { unsigned char c = (unsigned char)a->text[i]; return isalnum(c) || c == '_' || c >= 0x80; }
static size_t para_start(const struct text_area* a, size_t i) { while (i && a->text[i - 1] != '\n') i--; return i; }
static size_t para_end(const struct text_area* a, size_t i) { const char* p = memchr(a->text + i, '\n', a->len - i); return p ? (size_t)(p - a->text) : a->len; }
static size_t lo(const struct text_area* a) { return a->cursor < a->anchor ? a->cursor : a->anchor; }
static size_t hi(const struct text_area* a) { return a->cursor > a->anchor ? a->cursor : a->anchor; }
static bool titled(const struct text_area* a, size_t start) { return a->title_px && para_start(a, start) == 0; }

/* ---- measuring: a part of one row, in logical pixels ---- */
static int columns(const char* s, int n, int from) { int c = from; for (int i = 0; i < n; i++) { if (s[i] == '\t') c += TAB - c % TAB; else if (((unsigned char)s[i] & 0xC0) != 0x80) c++; } return c - from; }
static int width_of(const struct text_area* a, size_t start, int n, bool title) {
    const char* s = a->text + start; if (n <= 0) return 0;
    if (a->mono) return columns(s, n, 0) * a->cell.w * 120 / a->laid_scale;
    int px = title ? a->title_px : a->px, w = 0, from = 0;
    for (int i = 0; i <= n; i++) if (i == n || s[i] == '\t') { if (i > from) w += ui_txt_wn(s + from, i - from, px, title); if (i < n) w += px * 2; from = i + 1; }
    return w;
}
static bool add_line(struct text_area* a, struct area_line** list, size_t* n, size_t* room, size_t start, int len, bool first) {
    if (*n == *room) { size_t r = *room ? *room * 2 : 64; struct area_line* p = realloc(*list, r * sizeof(*p)); if (!p) return false; *list = p; *room = r; }
    int px = titled(a, start) ? a->title_px : a->px; (*list)[(*n)++] = (struct area_line){start, len, 0, (short)(a->mono ? (a->cell.h * 120 + a->laid_scale - 1) / a->laid_scale + 1 : px * 155 / 100), first}; return true;
}
static void wrap(struct text_area* a, size_t from, size_t end, struct area_line** list, size_t* n, size_t* room) {      /* the paragraph from..end */
    int limit = a->laid_w; bool title = titled(a, from), first = true; int px = title ? a->title_px : a->px, widest = a->mono ? a->cell.w * 120 / a->laid_scale + 1 : px;
    for (size_t at = from;;) {
        size_t left = end - at; if (left > 100000000) return; int len = (int)left;
        if ((int64_t)len * widest > limit && width_of(a, at, len > limit ? limit : len, title) >= limit) {
            int good = 0, bad = len > limit ? limit : len; while (bad - good > 1) { int mid = (good + bad) / 2; while (mid > good && ((unsigned char)a->text[at + (size_t)mid] & 0xC0) == 0x80) mid--; if (mid == good) { mid = (good + bad) / 2; while (mid < bad && ((unsigned char)a->text[at + (size_t)mid] & 0xC0) == 0x80) mid++; if (mid >= bad) break; } if (width_of(a, at, mid, title) <= limit) good = mid; else bad = mid; }
            if (good < 1) { good = 1; while (good < len && ((unsigned char)a->text[at + (size_t)good] & 0xC0) == 0x80) good++; }
            int cut = good; while (cut > 0 && a->text[at + (size_t)cut - 1] != ' ' && a->text[at + (size_t)cut - 1] != '\t' && a->text[at + (size_t)cut - 1] != '-') cut--; if (cut > good / 3) good = cut; else if (a->text[at + (size_t)good] == ' ') good++;
            len = good;
        }
        if (!add_line(a, list, n, room, at, len, first)) return; first = false; at += (size_t)len; if (at >= end) return;
    }
}
static void place_rows(struct text_area* a, size_t from) { int y = from ? a->lines[from - 1].y + a->lines[from - 1].h : 0; for (size_t i = from; i < a->line_count; i++) { if (i && a->title_px && a->lines[i].first && titled(a, a->lines[i - 1].start)) y += 6; a->lines[i].y = y; y += a->lines[i].h; } a->total_h = y; }
static void lay_all(struct text_area* a) {
    a->line_count = 0; for (size_t at = 0;;) { size_t end = para_end(a, at); wrap(a, at, end, &a->lines, &a->line_count, &a->line_room); if (end >= a->len) break; at = end + 1; } place_rows(a, 0);
}
static size_t row_of(const struct text_area* a, size_t offset, bool end_side) {     /* the row that shows the offset; end_side: at a soft break the row before it */
    size_t l = 0, h = a->line_count; while (h - l > 1) { size_t m = (l + h) / 2; if (a->lines[m].start <= offset) l = m; else h = m; }
    if (end_side && l && !a->lines[l].first && a->lines[l].start == offset) l--; return l;
}
/* Rows again after text[from..old_to) became text[from..new_to): only the paragraphs it touches are measured. */
static void lay_part(struct text_area* a, size_t from, size_t old_to, size_t new_to) {
    if (!a->line_count || a->laid_w < 8) return; int64_t delta = (int64_t)new_to - (int64_t)old_to; size_t begin = para_start(a, from), end = para_end(a, new_to); size_t first = row_of(a, begin, false), last = first; while (first && !a->lines[first].first) first--;
    int64_t old_end = (int64_t)end - delta; while (last < a->line_count && (int64_t)a->lines[last].start <= old_end) last++;
    struct area_line* part = NULL; size_t n = 0, room = 0; for (size_t at = begin;;) { size_t e = para_end(a, at); wrap(a, at, e, &part, &n, &room); if (e >= end) break; at = e + 1; }
    size_t tail = a->line_count - last, total = first + n + tail; if (total > a->line_room) { struct area_line* p = realloc(a->lines, (total + 64) * sizeof(*p)); if (!p) { free(part); a->laid_w = 0; return; } a->lines = p; a->line_room = total + 64; }
    memmove(a->lines + first + n, a->lines + last, tail * sizeof(*a->lines)); if (n) memcpy(a->lines + first, part, n * sizeof(*part)); free(part); a->line_count = total;
    for (size_t i = first + n; i < total; i++) a->lines[i].start = (size_t)((int64_t)a->lines[i].start + delta); place_rows(a, first);
}

/* ---- changes ---- */
static bool room_for(struct text_area* a, size_t size) { if (size < a->room) return true; size_t r = a->room ? a->room : 256; while (r <= size) r *= 2; char* p = realloc(a->text, r); if (!p) return false; a->text = p; a->room = r; return true; }
static void change_free(struct area_change* c) { free(c->removed); free(c->added); memset(c, 0, sizeof(*c)); }
static void put(struct text_area* a, size_t from, size_t to, const char* s, size_t n) {
    if (!room_for(a, a->len - (to - from) + n + 1)) return; memmove(a->text + from + n, a->text + to, a->len - to); if (n) memcpy(a->text + from, s, n); a->len = a->len - (to - from) + n; a->text[a->len] = 0; a->version++; lay_part(a, from, to, from + n);
}
bool area_set(struct text_area* a, const char* text, size_t len) {
    for (int i = 0; i < a->undo_n; i++) change_free(&a->undo[i]); a->undo_n = a->undo_at = 0; if (!a->px) a->px = 15; a->len = 0; if (!room_for(a, len + 1)) return false; if (len) memcpy(a->text, text, len); a->text[len] = 0; a->len = len; a->cursor = a->anchor = 0; a->scroll.pos = a->scroll.target = 0; a->laid_w = 0; a->line_count = 0; a->wishing = false; a->version++; return true;
}
void area_free(struct text_area* a) { for (int i = 0; i < a->undo_n; i++) change_free(&a->undo[i]); free(a->undo); free(a->text); free(a->lines); memset(a, 0, sizeof(*a)); }
static char* copy_of(const char* s, size_t n) { char* p = malloc(n + 1); if (p) { if (n) memcpy(p, s, n); p[n] = 0; } return p; }
void area_replace(struct text_area* a, size_t from, size_t to, const char* s, size_t n, bool typing) {
    if (a->read_only || (from == to && !n)) return; uint64_t now = app_ms(); if (!a->undo && !(a->undo = calloc(UNDO, sizeof(*a->undo)))) return;
    for (int i = a->undo_at; i < a->undo_n; i++) change_free(&a->undo[i]); a->undo_n = a->undo_at; struct area_change* last = a->undo_n ? &a->undo[a->undo_n - 1] : NULL; bool joined = false;
    if (typing && last && last->typing && a->typed && now - a->typed < 1500) {       /* a few words are one step to undo; moving the caret or saving starts a new one */
        if (from == to && last->at + last->added_n == from && !last->removed_n && !(n == 1 && s[0] == '\n') && !(last->added_n > 20 && last->added[last->added_n - 1] == ' ' && s[0] != ' ')) { char* p = realloc(last->added, last->added_n + n + 1); if (p) { memcpy(p + last->added_n, s, n); last->added = p; last->added_n += n; last->added[last->added_n] = 0; joined = true; } }
        else if (!n && !last->added_n && to == last->at && last->removed_n < 40) { char* p = malloc(to - from + last->removed_n + 1); if (p) { memcpy(p, a->text + from, to - from); memcpy(p + (to - from), last->removed, last->removed_n + 1); free(last->removed); last->removed = p; last->removed_n += to - from; last->at = from; joined = true; } }
    }
    if (!joined) { if (a->undo_n == UNDO) { change_free(&a->undo[0]); memmove(a->undo, a->undo + 1, (UNDO - 1) * sizeof(*a->undo)); a->undo_n--; } a->undo[a->undo_n++] = (struct area_change){from, copy_of(a->text + from, to - from), copy_of(s, n), to - from, n, a->cursor, a->anchor, typing}; }
    a->undo_at = a->undo_n; a->typed = now; put(a, from, to, s, n); a->cursor = a->anchor = from + n; a->wishing = false; area_reveal(a);
}
void area_undo(struct text_area* a, bool redo) {
    if (redo ? a->undo_at >= a->undo_n : !a->undo_at) return; struct area_change* c = &a->undo[redo ? a->undo_at++ : --a->undo_at];
    if (redo) { put(a, c->at, c->at + c->removed_n, c->added, c->added_n); a->cursor = a->anchor = c->at + c->added_n; } else { put(a, c->at, c->at + c->added_n, c->removed, c->removed_n); a->cursor = c->cursor; a->anchor = c->anchor; }
    if (a->cursor > a->len) a->cursor = a->len; if (a->anchor > a->len) a->anchor = a->len; a->typed = 0; area_reveal(a);
}
void area_copy(const struct text_area* a) { if (hi(a) > lo(a)) app_copy(a->text + lo(a), hi(a) - lo(a)); }
void area_cut(struct text_area* a) { if (hi(a) > lo(a)) { area_copy(a); area_replace(a, lo(a), hi(a), "", 0, false); } }
static struct text_area* pasting;
static void pasted(const char* text, size_t size) {
    if (!pasting || !size) return; char* clean = malloc(size + 1); if (!clean) return; size_t n = 0; for (size_t i = 0; i < size; i++) { if (text[i] == '\r') { if (i + 1 < size && text[i + 1] == '\n') continue; clean[n++] = '\n'; } else if (text[i] && ((unsigned char)text[i] >= 32 || text[i] == '\n' || text[i] == '\t')) clean[n++] = text[i]; }
    area_replace(pasting, lo(pasting), hi(pasting), clean, n, false); free(clean); app_redraw();
}
void area_paste(struct text_area* a) { if (a->read_only) return; pasting = a; app_paste(pasted); }

/* ---- finding ---- */
static bool same(const struct text_area* a, size_t at, const char* s, size_t n) { return at + n <= a->len && !strncasecmp(a->text + at, s, n); }
bool area_find(struct text_area* a, const char* s, int direction, bool here) {
    size_t n = strlen(s); if (!n || n > a->len) return false; size_t from = here ? lo(a) : direction > 0 ? (hi(a) > lo(a) ? lo(a) + 1 : a->cursor) : lo(a);
    for (size_t k = 0; k <= a->len; k++) { size_t at = direction > 0 ? (from + k) % (a->len + 1) : (from + a->len - k) % (a->len + 1); if (same(a, at, s, n)) { a->anchor = at; a->cursor = at + n; a->wishing = false; area_reveal(a); return true; } }
    return false;
}
int area_matches(const struct text_area* a, const char* s, int* which) { size_t n = strlen(s); int count = 0; *which = 0; if (!n) return 0; for (size_t i = 0; i + n <= a->len;) if (same(a, i, s, n)) { count++; if (i == lo(a) && hi(a) == i + n) *which = count; i += n; } else i++; return count; }

/* ---- geometry ---- */
static size_t offset_at(const struct text_area* a, const struct area_line* l, int x) {      /* x from the text's left edge */
    bool title = titled(a, l->start); size_t end = l->start + (size_t)l->len; if (x <= 0) return l->start; size_t good = l->start, bad = end; if (width_of(a, l->start, l->len, title) <= x) return end;
    while (bad > good) { size_t mid = good + (bad - good) / 2; while (mid > good && ((unsigned char)a->text[mid] & 0xC0) == 0x80) mid--; if (mid == good) { size_t n = next(a, good); if (n >= bad) break; mid = n; } if (width_of(a, l->start, (int)(mid - l->start), title) <= x) good = mid; else bad = mid; if (next(a, good) >= bad) break; }
    size_t after = next(a, good); int left = width_of(a, l->start, (int)(good - l->start), title), right = width_of(a, l->start, (int)(after - l->start), title); return x - left > right - x && after <= end ? after : good;
}
static size_t hit(const struct text_area* a, int x, int y) { if (!a->line_count) return 0; int top = y - a->y + (int)a->scroll.pos; size_t l = 0, h = a->line_count; while (h - l > 1) { size_t m = (l + h) / 2; if (a->lines[m].y <= top) l = m; else h = m; } if (top < 0) return 0; if (top >= a->total_h) return a->len; size_t at = offset_at(a, &a->lines[l], x - a->x); if (l + 1 < a->line_count && !a->lines[l + 1].first && at == a->lines[l + 1].start) at = prev(a, at); return at; }
void area_reveal(struct text_area* a) { if (!a->line_count || !a->h) return; const struct area_line* l = &a->lines[row_of(a, a->cursor, false)]; ui_scroll_show(&a->scroll, l->y - (l->y < 40 ? l->y : 4), l->y + l->h + 8); }
void area_place(const struct text_area* a, size_t* line, size_t* column) { size_t n = 1, start = para_start(a, a->cursor), c = 1; for (const char* p = a->text; (p = memchr(p, '\n', (size_t)(a->text + start - p))); p++) n++; for (size_t i = start; i < a->cursor; i = next(a, i)) c++; *line = n; *column = c; }

/* ---- drawing ---- */
void area_draw(struct text_area* a, int id, int x, int y, int w, int h, bool focused, uint32_t color) {
    int scale = ui_phys_scale(); struct ui_mono cell; ui_mono_metrics(&cell, a->px); bool fresh = a->laid_w != w || a->laid_scale != scale || a->laid_px != a->px || a->laid_mono != a->mono || cell.w != a->cell.w || cell.h != a->cell.h; size_t top_text = fresh && a->line_count ? a->lines[row_of(a, hit(a, a->x, a->y + 2), false)].start : 0; bool keep = fresh && a->line_count && a->scroll.pos > 0;
    a->x = x; a->y = y; a->w = w; a->h = h; a->id = id; a->cell = cell; if (fresh) { a->laid_w = w; a->laid_scale = scale; a->laid_px = a->px; a->laid_mono = a->mono; lay_all(a); }
    if (keep) a->scroll.pos = a->scroll.target = a->lines[row_of(a, top_text, false)].y; ui_scroll_range(&a->scroll, h, a->total_h + (a->total_h > h ? h / 4 : 0)); int top = (int)a->scroll.pos; ui_hot(id, x - 16, y, w + 32, h); ui_hand(UI_CURSOR_TEXT);
    size_t l = 0, r = a->line_count; while (r - l > 1) { size_t m = (l + r) / 2; if (a->lines[m].y <= top) l = m; else r = m; } size_t from = lo(a), to = hi(a);
    size_t caret_row = focused && a->line_count ? row_of(a, a->cursor, false) : (size_t)-1;
    for (; l < a->line_count; l++) {
        const struct area_line* line = &a->lines[l]; int ly = y + line->y - top; if (ly >= y + h) break; bool title = titled(a, line->start); size_t end = line->start + (size_t)line->len; bool breaks = l + 1 < a->line_count && a->lines[l + 1].first;
        if (to > from && from <= end && to >= line->start && (from < end || (from == end && breaks)) && to > line->start) { size_t s = from > line->start ? from : line->start, e = to < end ? to : end; int sx = width_of(a, line->start, (int)(s - line->start), title), ex = width_of(a, line->start, (int)(e - line->start), title); if (to > end && breaks) ex += 7; ui_tint(x + sx, ly, ex - sx > 0 ? ex - sx : 1, line->h, 0, ui_accent, app_focused() ? 105 : 60); }
        if (line->len) {
            const char* s = a->text + line->start; int n = line->len;
            if (a->mono) { int px = ui_to_phys_x(x), py = ui_to_phys_y(ly), c = 0; for (int i = 0; i < n;) { unsigned char b = (unsigned char)s[i]; int k = b < 0x80 ? 1 : b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : 2; if (i + k > n) k = 1; uint32_t cp = k == 1 ? b : b & (0x3F >> (k - 1)); for (int m = 1; m < k; m++) cp = cp << 6 | ((unsigned char)s[i + m] & 0x3F); if (b == '\t') c += TAB - c % TAB; else { ui_mono_char(&a->cell, px + c * a->cell.w, py, cp, 1, 0, color); c++; } i += k; } }
            else { int at = x, begin = 0, px = title ? a->title_px : a->px; for (int i = 0; i <= n; i++) if (i == n || s[i] == '\t') { if (i > begin) { ui_txt_n(at, ly + line->h / 2, s + begin, i - begin, px, title, title ? UI_TEXT : color); at += ui_txt_wn(s + begin, i - begin, px, title); } at += px * 2; begin = i + 1; } }
        }
        if (l == caret_row && !ui_overlay_open()) { int cx = x + width_of(a, line->start, (int)(a->cursor - line->start), title); ui_fill(cx - (cx > x ? 1 : 0), ly + 2, 2, line->h - 4, ui_shade(ui_accent, 20)); }
    }
}

/* ---- input ---- */
static size_t word_left(const struct text_area* a, size_t i) { while (i && !word(a, prev(a, i))) i = prev(a, i); while (i && word(a, prev(a, i))) i = prev(a, i); return i; }
static size_t word_right(const struct text_area* a, size_t i) { while (i < a->len && word(a, i)) i = next(a, i); while (i < a->len && !word(a, i)) i = next(a, i); return i; }
static void go(struct text_area* a, size_t to, bool select) { a->cursor = to; if (!select) a->anchor = to; a->typed = 0; area_reveal(a); }
static void rows(struct text_area* a, int by, bool select) {
    if (!a->line_count) return; size_t row = row_of(a, a->cursor, false); const struct area_line* l = &a->lines[row]; if (!a->wishing) { a->wish = width_of(a, l->start, (int)(a->cursor - l->start), titled(a, l->start)); a->wishing = true; }
    int64_t to = (int64_t)row + by; if (to < 0) { go(a, 0, select); return; } if (to >= (int64_t)a->line_count) { go(a, a->len, select); return; } size_t at = offset_at(a, &a->lines[to], a->wish); if ((size_t)to + 1 < a->line_count && !a->lines[to + 1].first && at == a->lines[to + 1].start) at = prev(a, at); go(a, at, select);
}
static void indent(struct text_area* a, bool out) {
    size_t from = para_start(a, lo(a)), to = hi(a), n = 0; if (to > from && a->text[to - 1] == '\n') to--; to = para_end(a, to); char* s = malloc((to - from) * 5 + 8); if (!s) return;
    for (size_t i = from; i < to || i == from;) { size_t e = para_end(a, i); if (out) { int k = 0; if (i < e && a->text[i] == '\t') i++; else while (k < 4 && i < e && a->text[i] == ' ') { i++; k++; } } else { memcpy(s + n, "    ", 4); n += 4; } memcpy(s + n, a->text + i, e - i); n += e - i; if (e < to) s[n++] = '\n'; i = e + 1; if (e >= to) break; }
    area_replace(a, from, to, s, n, false); a->anchor = from; a->cursor = from + n; free(s);
}
bool area_key(struct text_area* a, uint32_t sym, unsigned mods, const char* utf8) {
    bool shift = mods & APP_SHIFT, ctrl = mods & APP_CTRL; int page = a->h / (a->line_count ? a->lines[a->line_count - 1].h : 20) - 1; if (page < 1) page = 1; if (sym != XKB_KEY_Up && sym != XKB_KEY_Down && sym != XKB_KEY_Page_Up && sym != XKB_KEY_Page_Down) a->wishing = false;
    if (mods & (APP_ALT | APP_SUPER)) { if ((mods & APP_ALT) && (sym == XKB_KEY_Up || sym == XKB_KEY_Down)) { size_t s = para_start(a, lo(a)), e = para_end(a, hi(a)); if (sym == XKB_KEY_Up ? s == 0 : e >= a->len) return true; char* t = malloc(a->len + 2); if (!t) return true; if (sym == XKB_KEY_Up) { size_t p = para_start(a, s - 1); size_t n = e - s; memcpy(t, a->text + s, n); t[n] = '\n'; memcpy(t + n + 1, a->text + p, s - 1 - p); area_replace(a, p, e, t, n + 1 + (s - 1 - p), false); a->anchor = p; a->cursor = p + n; } else { size_t q = para_end(a, e + 1), n = q - e - 1; memcpy(t, a->text + e + 1, n); t[n] = '\n'; memcpy(t + n + 1, a->text + s, e - s); area_replace(a, s, q, t, n + 1 + (e - s), false); a->anchor = s + n + 1; a->cursor = q; } free(t); area_reveal(a); return true; } return false; }
    switch (sym) {
    case XKB_KEY_Left: go(a, ctrl ? word_left(a, a->cursor) : !shift && hi(a) > lo(a) ? lo(a) : prev(a, a->cursor), shift); return true;
    case XKB_KEY_Right: go(a, ctrl ? word_right(a, a->cursor) : !shift && hi(a) > lo(a) ? hi(a) : next(a, a->cursor), shift); return true;
    case XKB_KEY_Up: if (ctrl) ui_scroll_by(&a->scroll, -40); else rows(a, -1, shift); return true; case XKB_KEY_Down: if (ctrl) ui_scroll_by(&a->scroll, 40); else rows(a, 1, shift); return true; case XKB_KEY_Page_Up: rows(a, -page, shift); return true; case XKB_KEY_Page_Down: rows(a, page, shift); return true;
    case XKB_KEY_Home: { if (ctrl || !a->line_count) { go(a, 0, shift); return true; } const struct area_line* l = &a->lines[row_of(a, a->cursor, false)]; size_t s = l->start; if (l->first) { while (s < l->start + (size_t)l->len && (a->text[s] == ' ' || a->text[s] == '\t')) s++; if (s == a->cursor) s = l->start; } go(a, s, shift); return true; }
    case XKB_KEY_End: { if (ctrl || !a->line_count) { go(a, a->len, shift); return true; } size_t row = row_of(a, a->cursor, false), e = a->lines[row].start + (size_t)a->lines[row].len; if (row + 1 < a->line_count && !a->lines[row + 1].first) e = prev(a, e); go(a, e, shift); return true; }
    case XKB_KEY_BackSpace: if (hi(a) > lo(a)) area_replace(a, lo(a), hi(a), "", 0, false); else if (a->cursor) area_replace(a, ctrl ? word_left(a, a->cursor) : prev(a, a->cursor), a->cursor, "", 0, !ctrl); return true;
    case XKB_KEY_Delete: case XKB_KEY_KP_Delete: if (hi(a) > lo(a)) area_replace(a, lo(a), hi(a), "", 0, false); else if (a->cursor < a->len) area_replace(a, a->cursor, ctrl ? word_right(a, a->cursor) : next(a, a->cursor), "", 0, false); return true;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: { char s[128] = "\n"; size_t p = para_start(a, lo(a)), n = 1; while (p < lo(a) && (a->text[p] == ' ' || a->text[p] == '\t') && n < 100) s[n++] = a->text[p++];      /* the new line is indented like this one; a list goes on */
        if (p + 1 < lo(a) && (a->text[p] == '-' || a->text[p] == '*') && a->text[p + 1] == ' ') { if (p + 2 == lo(a) && hi(a) == lo(a)) { area_replace(a, para_start(a, p), lo(a), "", 0, false); return true; } s[n++] = a->text[p]; s[n++] = ' '; } area_replace(a, lo(a), hi(a), s, n, true); return true; }
    case XKB_KEY_Tab: if (hi(a) > lo(a) && memchr(a->text + lo(a), '\n', hi(a) - lo(a))) indent(a, false); else area_replace(a, lo(a), hi(a), a->mono ? "\t" : "    ", a->mono ? 1 : 4, true); return true; case XKB_KEY_ISO_Left_Tab: indent(a, true); return true;
    default: break;
    }
    if (ctrl) switch (sym >= XKB_KEY_A && sym <= XKB_KEY_Z ? sym + 32 : sym) { case XKB_KEY_a: a->anchor = 0; a->cursor = a->len; return true; case XKB_KEY_c: case XKB_KEY_Insert: area_copy(a); return true; case XKB_KEY_x: area_cut(a); return true; case XKB_KEY_v: area_paste(a); return true; case XKB_KEY_z: area_undo(a, shift); return true; case XKB_KEY_y: area_undo(a, true); return true; default: return false; }
    if (utf8 && (unsigned char)utf8[0] >= 32 && utf8[0] != 127) { area_replace(a, lo(a), hi(a), utf8, strlen(utf8), hi(a) == lo(a)); return true; }
    return false;
}
static size_t grab_from, grab_to; static int grab_kind;
void area_press(struct text_area* a, int x, int y) {
    size_t at = hit(a, x, y), from = at, to = at; grab_kind = app_clicks() > 3 ? 3 : app_clicks(); a->wishing = false; a->typed = 0;
    if (grab_kind == 2) { if (at < a->len && word(a, at)) { while (from && word(a, prev(a, from))) from = prev(a, from); while (to < a->len && word(a, to)) to = next(a, to); } else to = next(a, at); } else if (grab_kind == 3) { from = para_start(a, at); to = para_end(a, at); if (to < a->len) to++; }
    if (grab_kind < 2 && (app_mods() & APP_SHIFT)) { from = a->anchor; to = a->anchor; a->cursor = at; } else { a->anchor = from; a->cursor = to; } grab_from = from; grab_to = to;
}
void area_drag(struct text_area* a, int x, int y) {
    if (y < a->y) ui_scroll_by(&a->scroll, y - a->y - 10); else if (y > a->y + a->h) ui_scroll_by(&a->scroll, y - a->y - a->h + 10); size_t at = hit(a, x, y < a->y ? a->y : y > a->y + a->h ? a->y + a->h : y);
    if (grab_kind == 2) { while (at > grab_to && at < a->len && word(a, at)) at = next(a, at); while (at < grab_from && at && word(a, prev(a, at))) at = prev(a, at); } else if (grab_kind == 3) { if (at > grab_to) { at = para_end(a, at); if (at < a->len) at++; } else if (at < grab_from) at = para_start(a, at); }
    if (at < grab_from) { a->anchor = grab_to; a->cursor = at; } else { a->anchor = grab_from; a->cursor = at > grab_to ? at : grab_to; } app_redraw();
}
