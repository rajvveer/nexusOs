#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "aurora_vt.h"

enum { TEXT, ESCAPE, CSI, OSC, OSC_END, STRING, STRING_END, CHARSET, HASH };
static bool within(const uint32_t (*t)[2], int n, uint32_t c) { int l = 0, h = n - 1; while (l <= h) { int m = (l + h) / 2; if (c < t[m][0]) h = m - 1; else if (c > t[m][1]) l = m + 1; else return true; } return false; }
int vt_width(uint32_t c) {
    static const uint32_t none[][2] = {{0x300, 0x36F}, {0x483, 0x489}, {0x591, 0x5BD}, {0x5BF, 0x5BF}, {0x5C1, 0x5C2}, {0x5C4, 0x5C5}, {0x610, 0x61A}, {0x64B, 0x65F}, {0x670, 0x670}, {0x6D6, 0x6DC}, {0x6DF, 0x6E4}, {0x6E7, 0x6E8}, {0x6EA, 0x6ED}, {0x900, 0x902}, {0x93A, 0x93A}, {0x93C, 0x93C}, {0x941, 0x948}, {0x94D, 0x94D}, {0x951, 0x957}, {0x962, 0x963}, {0xE31, 0xE31}, {0xE34, 0xE3A}, {0xE47, 0xE4E}, {0x1AB0, 0x1AFF}, {0x1DC0, 0x1DFF}, {0x200B, 0x200F}, {0x202A, 0x202E}, {0x2060, 0x2064}, {0x20D0, 0x20F0}, {0x302A, 0x302D}, {0x3099, 0x309A}, {0xFE00, 0xFE0F}, {0xFE20, 0xFE2F}, {0xFEFF, 0xFEFF}, {0xE0100, 0xE01EF}};
    static const uint32_t wide[][2] = {{0x1100, 0x115F}, {0x231A, 0x231B}, {0x2329, 0x232A}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0}, {0x23F3, 0x23F3}, {0x25FD, 0x25FE}, {0x2614, 0x2615}, {0x2648, 0x2653}, {0x267F, 0x267F}, {0x2693, 0x2693}, {0x26A1, 0x26A1}, {0x26AA, 0x26AB}, {0x26BD, 0x26BE}, {0x26C4, 0x26C5}, {0x26CE, 0x26CE}, {0x26D4, 0x26D4}, {0x26EA, 0x26EA}, {0x26F2, 0x26F3}, {0x26F5, 0x26F5}, {0x26FA, 0x26FA}, {0x26FD, 0x26FD}, {0x2705, 0x2705}, {0x270A, 0x270B}, {0x2728, 0x2728}, {0x274C, 0x274C}, {0x274E, 0x274E}, {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2795, 0x2797}, {0x27B0, 0x27B0}, {0x27BF, 0x27BF}, {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2B55, 0x2B55}, {0x2E80, 0x303E}, {0x3041, 0x33FF}, {0x3400, 0x4DBF}, {0x4E00, 0x9FFF}, {0xA000, 0xA4CF}, {0xA960, 0xA97F}, {0xAC00, 0xD7A3}, {0xF900, 0xFAFF}, {0xFE30, 0xFE6F}, {0xFF00, 0xFF60}, {0xFFE0, 0xFFE6}, {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF}, {0x1F18E, 0x1F18E}, {0x1F191, 0x1F19A}, {0x1F200, 0x1F320}, {0x1F32D, 0x1F335}, {0x1F337, 0x1F37C}, {0x1F37E, 0x1F393}, {0x1F3A0, 0x1F3CA}, {0x1F3CF, 0x1F3D3}, {0x1F3E0, 0x1F3F0}, {0x1F3F4, 0x1F3F4}, {0x1F3F8, 0x1F43E}, {0x1F440, 0x1F440}, {0x1F442, 0x1F4FC}, {0x1F4FF, 0x1F53D}, {0x1F54B, 0x1F54E}, {0x1F550, 0x1F567}, {0x1F57A, 0x1F57A}, {0x1F595, 0x1F596}, {0x1F5A4, 0x1F5A4}, {0x1F5FB, 0x1F64F}, {0x1F680, 0x1F6C5}, {0x1F6CC, 0x1F6CC}, {0x1F6D0, 0x1F6D2}, {0x1F6D5, 0x1F6D7}, {0x1F6DC, 0x1F6DF}, {0x1F6EB, 0x1F6EC}, {0x1F6F4, 0x1F6FC}, {0x1F7E0, 0x1F7EB}, {0x1F90C, 0x1F93A}, {0x1F93C, 0x1F945}, {0x1F947, 0x1F9FF}, {0x1FA70, 0x1FAFF}, {0x20000, 0x3FFFD}};
    if (c < 0x300) return 1; if (within(none, sizeof(none) / sizeof(*none), c)) return 0; return within(wide, sizeof(wide) / sizeof(*wide), c) ? 2 : 1;
}
int vt_utf8(char* o, uint32_t c) { if (c < 0x80) { o[0] = (char)c; return 1; } if (c < 0x800) { o[0] = (char)(0xC0 | c >> 6); o[1] = (char)(0x80 | (c & 63)); return 2; } if (c < 0x10000) { o[0] = (char)(0xE0 | c >> 12); o[1] = (char)(0x80 | (c >> 6 & 63)); o[2] = (char)(0x80 | (c & 63)); return 3; } o[0] = (char)(0xF0 | c >> 18); o[1] = (char)(0x80 | (c >> 12 & 63)); o[2] = (char)(0x80 | (c >> 6 & 63)); o[3] = (char)(0x80 | (c & 63)); return 4; }

static void blank(const struct vt* v, struct vt_cell* c, int n) { struct vt_cell b = {.ch = ' ', .bg = v->pen.bg}; for (int i = 0; i < n; i++) c[i] = b; }
static bool rows_make(struct vt_line** out, int cols, int rows) { struct vt_line* l = calloc((size_t)rows, sizeof(*l)); if (!l) return false; for (int i = 0; i < rows; i++) { l[i].n = cols; if (!(l[i].cells = malloc((size_t)cols * sizeof(struct vt_cell)))) { while (i--) free(l[i].cells); free(l); return false; } for (int k = 0; k < cols; k++) l[i].cells[k] = (struct vt_cell){.ch = ' '}; } *out = l; return true; }
static void rows_free(struct vt_line* l, int rows) { if (l) for (int i = 0; i < rows; i++) free(l[i].cells); free(l); }
static void tabs_make(struct vt* v) { free(v->tabs); v->tabs = calloc((size_t)v->cols + 1, 1); if (v->tabs) for (int i = 8; i < v->cols; i += 8) v->tabs[i] = 1; }
static void modes(struct vt* v) { v->pen = (struct vt_cell){.ch = ' '}; v->top = 0; v->bottom = v->rows - 1; v->autowrap = true; v->app_cursor = v->app_keypad = v->origin = v->insert = v->newline = v->hidden = v->reverse = v->paste = v->focus = v->sgr_mouse = v->wrap_next = false; v->mouse = v->shape = v->charset = 0; v->graphics[0] = v->graphics[1] = false; memset(v->saved, 0, sizeof(v->saved)); v->saved[0].pen = v->saved[1].pen = v->pen; }
struct vt* vt_new(int cols, int rows) { struct vt* v = calloc(1, sizeof(*v)); if (!v) return NULL; v->cols = cols; v->rows = rows; v->past = calloc(VT_PAST, sizeof(*v->past)); if (!v->past || !rows_make(&v->screen, cols, rows) || !rows_make(&v->other, cols, rows)) { vt_free(v); return NULL; } modes(v); tabs_make(v); return v; }
void vt_free(struct vt* v) { if (!v) return; rows_free(v->screen, v->rows); rows_free(v->other, v->rows); rows_free(v->past, v->past ? VT_PAST : 0); free(v->tabs); free(v); }
const struct vt_line* vt_at(const struct vt* v, int row) { return row >= 0 ? &v->screen[row] : &v->past[(v->past_at + v->history + row) % VT_PAST]; }

/* ---- history ---- */
static int used(const struct vt_line* l) { int n = l->n; if (l->wrapped) return n; while (n && l->cells[n - 1].ch == ' ' && !l->cells[n - 1].bg && !(l->cells[n - 1].style & (VT_INVERSE | VT_UNDER))) n--; return n; }
static void remember(struct vt* v, const struct vt_line* l) {
    int n = used(l); struct vt_line* to; if (v->history == VT_PAST) { to = &v->past[v->past_at]; v->past_at = (v->past_at + 1) % VT_PAST; v->dropped++; } else to = &v->past[(v->past_at + v->history++) % VT_PAST];
    if (to->n != n || !to->cells) { struct vt_cell* c = realloc(to->cells, (size_t)(n ? n : 1) * sizeof(*c)); if (!c) { free(to->cells); to->cells = NULL; to->n = 0; to->wrapped = false; return; } to->cells = c; } if (n) memcpy(to->cells, l->cells, (size_t)n * sizeof(*l->cells)); to->n = n; to->wrapped = l->wrapped;
}
static void forget(struct vt* v) { for (int i = 0; i < VT_PAST; i++) { free(v->past[i].cells); v->past[i] = (struct vt_line){0}; } v->dropped += (unsigned)v->history; v->history = v->past_at = 0; }
static void scroll(struct vt* v, int top, int bottom, int by) {     /* by > 0: the lines move up */
    int n = by < 0 ? -by : by; if (n > bottom - top + 1) n = bottom - top + 1;
    for (int k = 0; k < n; k++) {
        if (by > 0) { struct vt_line l = v->screen[top]; if (!top && !v->alternate) remember(v, &l); memmove(v->screen + top, v->screen + top + 1, (size_t)(bottom - top) * sizeof(l)); l.wrapped = false; blank(v, l.cells, v->cols); v->screen[bottom] = l; }
        else { struct vt_line l = v->screen[bottom]; memmove(v->screen + top + 1, v->screen + top, (size_t)(bottom - top) * sizeof(l)); l.wrapped = false; blank(v, l.cells, v->cols); v->screen[top] = l; }
    }
}
void vt_clear(struct vt* v) { if (v->alternate) return; struct vt_line l = v->screen[v->y]; memmove(v->screen + 1, v->screen, (size_t)v->y * sizeof(l)); v->screen[0] = l; struct vt_cell pen = v->pen; v->pen.bg = 0; for (int i = 1; i < v->rows; i++) { blank(v, v->screen[i].cells, v->cols); v->screen[i].wrapped = false; } v->pen = pen; v->y = 0; forget(v); v->changes++; }

/* ---- a new size ---- */
static void rows_cut(struct vt_line* l, int rows, int cols, int old) { for (int i = 0; i < rows; i++) { struct vt_cell* c = realloc(l[i].cells, (size_t)cols * sizeof(*c)); if (!c) { l[i].n = 0; continue; } for (int k = old; k < cols; k++) c[k] = (struct vt_cell){.ch = ' '}; l[i].cells = c; l[i].n = cols; } }
static bool resize_plain(struct vt* v, struct vt_line** lines, int cols, int rows, int from) {      /* keeps rows from..; no wrapping */
    struct vt_line* fresh; if (!rows_make(&fresh, cols, rows)) return false; for (int i = 0; i < rows && i + from < v->rows; i++) memcpy(fresh[i].cells, (*lines)[i + from].cells, (size_t)(cols < v->cols ? cols : v->cols) * sizeof(struct vt_cell)); rows_free(*lines, v->rows); *lines = fresh; return true;
}
void vt_resize(struct vt* v, int cols, int rows) {
    if (cols < 2) cols = 2; if (rows < 1) rows = 1; if (cols == v->cols && rows == v->rows) return; struct vt_line** primary = v->alternate ? &v->other : &v->screen; struct vt_line* fresh; int cx = v->alternate ? v->saved[0].x : v->x, cy = v->alternate ? v->saved[0].y : v->y; if (cy >= v->rows) cy = v->rows - 1;
    if (!rows_make(&fresh, cols, rows)) return;
    /* All lines of the primary screen, oldest first, joined where they were wrapped and cut at the new width. */
    int last = v->rows - 1; while (last > cy && !used(&(*primary)[last])) last--; int total = v->history + last + 1; struct vt old = *v; v->past = calloc(VT_PAST, sizeof(*v->past)); if (!v->past) { v->past = old.past; rows_free(fresh, rows); return; } v->history = v->past_at = 0; unsigned dropped = v->dropped;
    struct vt_line row = {.cells = malloc((size_t)cols * sizeof(struct vt_cell)), .n = cols}; int out = 0, at = 0, nx = 0, ny = -1; if (!row.cells) { free(v->past); *v = old; rows_free(fresh, rows); return; }
#define PUT_ROW(w) do { for (int q_ = at; q_ < cols; q_++) row.cells[q_] = (struct vt_cell){.ch = ' '}; row.wrapped = (w); struct vt_line slot_ = fresh[out % rows]; if (out >= rows) remember(v, &slot_); memcpy(slot_.cells, row.cells, (size_t)cols * sizeof(struct vt_cell)); slot_.wrapped = row.wrapped; fresh[out % rows] = slot_; out++; at = 0; } while (0)
    for (int i = 0; i < total; i++) {
        const struct vt_line* l = i < old.history ? &old.past[(old.past_at + i) % VT_PAST] : &(*primary)[i - old.history]; bool here = i - old.history == cy; int n = used(l); if (here && n < cx) n = cx < l->n ? cx : l->n;
        for (int k = 0; k < n; k++) { if (here && k == cx) { nx = at; ny = out; } struct vt_cell c = l->cells[k]; if (c.style & VT_TAIL) continue; int w = c.style & VT_WIDE ? 2 : 1; if (at + w > cols) { PUT_ROW(true); if (here && k == cx) { nx = 0; ny = out; } } row.cells[at++] = c; if (w == 2) row.cells[at++] = (struct vt_cell){.ch = 0, .fg = c.fg, .bg = c.bg, .style = VT_TAIL}; }
        if (here && ny < 0) { nx = at < cols ? at : cols - 1; ny = out; } if (!l->wrapped || i == total - 1) PUT_ROW(false);
    }
#undef PUT_ROW
    free(row.cells); struct vt_line* order = malloc((size_t)rows * sizeof(*order)); int first = out > rows ? out - rows : 0; if (order) { for (int i = 0; i < rows; i++) order[i] = fresh[(first + i) % rows]; memcpy(fresh, order, (size_t)rows * sizeof(*order)); free(order); }
    rows_free(*primary, old.rows); *primary = fresh; for (int i = 0; i < VT_PAST; i++) free(old.past[i].cells); free(old.past); v->dropped = dropped + (unsigned)(old.history > v->history ? old.history - v->history : 0);
    int y = ny - first; if (y < 0) y = 0; if (y >= rows) y = rows - 1; if (v->alternate) { v->saved[0].x = nx; v->saved[0].y = y; } else { v->x = nx; v->y = y; }
    struct vt_line** second = v->alternate ? &v->screen : &v->other; int from = v->alternate && v->y >= rows ? v->y - rows + 1 : 0; if (!resize_plain(v, second, cols, rows, from)) rows_cut(*second, v->rows, cols, v->cols); v->cols = cols; v->rows = rows; v->top = 0; v->bottom = rows - 1; if (v->alternate) v->y -= from; if (v->x >= cols) v->x = cols - 1; if (v->y >= rows) v->y = rows - 1; v->wrap_next = false; tabs_make(v); v->changes++;
}

/* ---- writing ---- */
static void go(struct vt* v, int x, int y) { v->x = x < 0 ? 0 : x >= v->cols ? v->cols - 1 : x; v->y = y < 0 ? 0 : y >= v->rows ? v->rows - 1 : y; v->wrap_next = false; }
static void go_origin(struct vt* v, int x, int y) { if (v->origin) { y += v->top; if (y > v->bottom) y = v->bottom; } go(v, x, y); }
static void down(struct vt* v) { if (v->y == v->bottom) scroll(v, v->top, v->bottom, 1); else if (v->y < v->rows - 1) v->y++; v->wrap_next = false; }
static void up(struct vt* v) { if (v->y == v->top) scroll(v, v->top, v->bottom, -1); else if (v->y) v->y--; v->wrap_next = false; }
static void split(struct vt* v, struct vt_cell* row, int x) { if (x < 0 || x >= v->cols) return; if ((row[x].style & VT_TAIL) && x) { row[x - 1].ch = ' '; row[x - 1].style &= (uint16_t)~VT_WIDE; } if ((row[x].style & VT_WIDE) && x + 1 < v->cols) { row[x + 1].ch = ' '; row[x + 1].style &= (uint16_t)~VT_TAIL; } }
static void put(struct vt* v, uint32_t c) {
    static const uint16_t lines[] = {0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0xB0, 0xB1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514, 0x253C, 0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534, 0x252C, 0x2502, 0x2264, 0x2265, 0x3C0, 0x2260, 0xA3, 0xB7};
    if (v->graphics[v->charset] && c >= 0x60 && c <= 0x7E) c = lines[c - 0x60]; int w = vt_width(c); struct vt_cell* row = v->screen[v->y].cells;
    if (!w) { int x = v->wrap_next ? v->x : v->x - 1; if (x >= 0 && (row[x].style & VT_TAIL)) x--; if (x >= 0 && c < 0x10000 && (c < 0xFE00 || c > 0xFE0F) && c != 0x200B && c != 0x200D && c != 0xFEFF) row[x].mark = (uint16_t)c; return; }
    if (v->wrap_next || (w == 2 && v->x == v->cols - 1)) { if (v->autowrap) { v->screen[v->y].wrapped = true; v->x = 0; down(v); row = v->screen[v->y].cells; } v->wrap_next = false; }
    if (v->insert && v->x + w < v->cols) { memmove(row + v->x + w, row + v->x, (size_t)(v->cols - v->x - w) * sizeof(*row)); }
    split(v, row, v->x); if (w == 2) split(v, row, v->x + 1); struct vt_cell cell = v->pen; cell.ch = c; cell.mark = 0; if (w == 2) cell.style |= VT_WIDE; row[v->x] = cell; if (w == 2 && v->x + 1 < v->cols) { cell.ch = 0; cell.style = (uint16_t)((cell.style & ~VT_WIDE) | VT_TAIL); row[v->x + 1] = cell; }
    v->last = c; if (v->x + w >= v->cols) { v->x = v->cols - 1; v->wrap_next = true; } else v->x += w;
}
static void answer(struct vt* v, const char* s) { if (v->reply) v->reply(v->owner, s, strlen(s)); }
static void erase(struct vt* v, int y, int from, int to) { if (from < 0) from = 0; if (to > v->cols) to = v->cols; if (from >= to) return; struct vt_cell* row = v->screen[y].cells; split(v, row, from); split(v, row, to - 1); blank(v, row + from, to - from); if (to == v->cols) v->screen[y].wrapped = false; }
static void save_cursor(struct vt* v) { int k = v->alternate; v->saved[k].x = v->x; v->saved[k].y = v->y; v->saved[k].pen = v->pen; v->saved[k].origin = v->origin; v->saved[k].charset = v->charset; }
static void load_cursor(struct vt* v) { int k = v->alternate; v->pen = v->saved[k].pen; v->origin = v->saved[k].origin; v->charset = v->saved[k].charset; go(v, v->saved[k].x, v->saved[k].y); }
static void alternate(struct vt* v, bool on, bool cursor) {
    if (on == v->alternate) return; if (on && cursor) save_cursor(v); struct vt_line* t = v->screen; v->screen = v->other; v->other = t; int x = v->x, y = v->y; v->alternate = on; if (on) { struct vt_cell pen = v->pen; v->pen.bg = 0; for (int i = 0; i < v->rows; i++) { blank(v, v->screen[i].cells, v->cols); v->screen[i].wrapped = false; } v->pen = pen; if (cursor) go(v, x, y); } else if (cursor) load_cursor(v); v->top = 0; v->bottom = v->rows - 1; v->wrap_next = false;
}
static void mode(struct vt* v, bool on) {
    for (int i = 0; i < v->count; i++) {
        int m = v->args[i]; if (v->mark != '?') { if (m == 4) v->insert = on; if (m == 20) v->newline = on; continue; }
        switch (m) { case 1: v->app_cursor = on; break; case 5: v->reverse = on; break; case 6: v->origin = on; go_origin(v, 0, 0); break; case 7: v->autowrap = on; v->wrap_next = false; break; case 25: v->hidden = !on; break; case 9: case 1000: case 1002: case 1003: v->mouse = on ? m : 0; break; case 1004: v->focus = on; break; case 1006: v->sgr_mouse = on; break;
            case 47: case 1047: alternate(v, on, false); break; case 1048: if (on) save_cursor(v); else load_cursor(v); break; case 1049: alternate(v, on, true); break; case 2004: v->paste = on; break; }
    }
}
static int arg(const struct vt* v, int i, int none) { return i < v->count && v->args[i] > 0 ? v->args[i] : none; }
static uint32_t color(const struct vt* v, int* i) {     /* 38;5;n  38;2;r;g;b  38:2::r:g:b */
    int k = *i + 1; if (k >= v->count) return 0; int kind = v->args[k], left = 0; for (int j = k; j < v->count && v->colon[j]; j++) left++; bool sub = left > 0;
    if (kind == 5) { *i = k + 1; return k + 1 < v->count ? VT_INDEXED | (uint32_t)(v->args[k + 1] & 255) : 0; }
    if (kind == 2) { int first = k + 1; if (sub && left >= 5) first++; if (sub) *i = k + left - 1; else *i = first + 2; if (first + 2 >= v->count) return 0; return VT_RGB | (uint32_t)((v->args[first] & 255) << 16 | (v->args[first + 1] & 255) << 8 | (v->args[first + 2] & 255)); }
    return 0;
}
static void pen(struct vt* v) {
    if (!v->count) v->count = 1; for (int i = 0; i < v->count; i++) {
        int p = v->args[i] < 0 ? 0 : v->args[i]; struct vt_cell* c = &v->pen;
        switch (p) { case 0: *c = (struct vt_cell){.ch = ' '}; break; case 1: c->style |= VT_BOLD; break; case 2: c->style |= VT_DIM; break; case 3: c->style |= VT_ITALIC; break; case 4: if (i + 1 < v->count && v->colon[i + 1]) { i++; if (v->args[i] == 0) { c->style &= (uint16_t)~VT_UNDER; break; } } c->style |= VT_UNDER; break; case 7: c->style |= VT_INVERSE; break; case 8: c->style |= VT_HIDDEN; break; case 9: c->style |= VT_STRIKE; break;
            case 21: c->style |= VT_UNDER; break; case 22: c->style &= (uint16_t)~(VT_BOLD | VT_DIM); break; case 23: c->style &= (uint16_t)~VT_ITALIC; break; case 24: c->style &= (uint16_t)~VT_UNDER; break; case 27: c->style &= (uint16_t)~VT_INVERSE; break; case 28: c->style &= (uint16_t)~VT_HIDDEN; break; case 29: c->style &= (uint16_t)~VT_STRIKE; break;
            case 38: { uint32_t k = color(v, &i); if (k) c->fg = k; break; } case 48: { uint32_t k = color(v, &i); if (k) c->bg = k; break; } case 58: color(v, &i); break; case 39: c->fg = 0; break; case 49: c->bg = 0; break;
            default: if (p >= 30 && p <= 37) c->fg = VT_INDEXED | (uint32_t)(p - 30); else if (p >= 40 && p <= 47) c->bg = VT_INDEXED | (uint32_t)(p - 40); else if (p >= 90 && p <= 97) c->fg = VT_INDEXED | (uint32_t)(p - 82); else if (p >= 100 && p <= 107) c->bg = VT_INDEXED | (uint32_t)(p - 92); }
    }
}
static void reset(struct vt* v) { if (v->alternate) alternate(v, false, false); modes(v); for (int i = 0; i < v->rows; i++) { blank(v, v->screen[i].cells, v->cols); v->screen[i].wrapped = false; } tabs_make(v); v->x = v->y = 0; }
static void csi(struct vt* v, char c) {
    int n = arg(v, 0, 1); char text[64]; struct vt_cell* row = v->screen[v->y].cells;
    if (v->inter) { if (v->inter == ' ' && c == 'q') v->shape = arg(v, 0, 0); if (v->inter == '!' && c == 'p') { bool alt = v->alternate; modes(v); v->alternate = alt; } if (v->inter == '$' && c == 'p' && v->mark == '?') { int m = arg(v, 0, 0), on = m == 1 ? v->app_cursor : m == 7 ? v->autowrap : m == 25 ? !v->hidden : m == 2004 ? v->paste : m == 1049 ? v->alternate : m == 1006 ? v->sgr_mouse : -1; snprintf(text, sizeof(text), "\033[?%d;%d$y", m, on < 0 ? 0 : on ? 1 : 2); answer(v, text); } return; }
    if (v->mark == '>') { if (c == 'c') answer(v, "\033[>41;354;0c"); if (c == 'q') answer(v, "\033P>|Aurora Terminal\033\\"); return; } if (v->mark && v->mark != '?') return;
    switch (c) {
    case 'A': { int lim = v->y >= v->top ? v->top : 0; go(v, v->x, v->y - n < lim ? lim : v->y - n); break; } case 'B': case 'e': { int lim = v->y <= v->bottom ? v->bottom : v->rows - 1; go(v, v->x, v->y + n > lim ? lim : v->y + n); break; } case 'C': case 'a': go(v, v->x + (n > v->cols ? v->cols : n), v->y); break; case 'D': go(v, v->x - (n > v->cols ? v->cols : n), v->y); break; case 'E': go(v, 0, v->y + (n > v->rows ? v->rows : n)); break; case 'F': go(v, 0, v->y - (n > v->rows ? v->rows : n)); break; case 'G': case '`': go(v, n - 1, v->y); break; case 'd': go_origin(v, v->x, n - 1); break;
    case 'H': case 'f': go_origin(v, arg(v, 1, 1) - 1, n - 1); break; case 'I': while (n-- > 0 && v->x < v->cols - 1) { do v->x++; while (v->x < v->cols - 1 && !v->tabs[v->x]); } v->wrap_next = false; break; case 'Z': while (n-- > 0 && v->x) { do v->x--; while (v->x && !v->tabs[v->x]); } v->wrap_next = false; break;
    case 'J': { int k = arg(v, 0, 0); if (k == 3) { forget(v); break; } if (k == 2 && !v->alternate) { int last = v->rows - 1; while (last >= 0 && !used(&v->screen[last])) last--; if (last >= 0) { int y = v->y; scroll(v, 0, v->rows - 1, last + 1); v->y = y; } } if (k == 0) erase(v, v->y, v->x, v->cols); if (k == 1) erase(v, v->y, 0, v->x + 1); for (int y = k == 0 ? v->y + 1 : 0; y < (k == 1 ? v->y : v->rows); y++) erase(v, y, 0, v->cols); break; }
    case 'K': { int k = arg(v, 0, 0); erase(v, v->y, k ? 0 : v->x, k == 1 ? v->x + 1 : v->cols); v->wrap_next = false; break; } case 'L': if (v->y >= v->top && v->y <= v->bottom) { bool alt = v->alternate; v->alternate = true; scroll(v, v->y, v->bottom, -n); v->alternate = alt; v->x = 0; } break; case 'M': if (v->y >= v->top && v->y <= v->bottom) { bool alt = v->alternate; v->alternate = true; scroll(v, v->y, v->bottom, n); v->alternate = alt; v->x = 0; } break;
    case '@': if (n > v->cols - v->x) n = v->cols - v->x; split(v, row, v->x); memmove(row + v->x + n, row + v->x, (size_t)(v->cols - v->x - n) * sizeof(*row)); blank(v, row + v->x, n); split(v, row, v->cols - 1); break; case 'P': if (n > v->cols - v->x) n = v->cols - v->x; split(v, row, v->x); if (v->x + n < v->cols) split(v, row, v->x + n); memmove(row + v->x, row + v->x + n, (size_t)(v->cols - v->x - n) * sizeof(*row)); blank(v, row + v->cols - n, n); v->wrap_next = false; break; case 'X': erase(v, v->y, v->x, v->x + (n > v->cols ? v->cols : n)); break;
    case 'S': scroll(v, v->top, v->bottom, n > v->rows ? v->rows : n); break; case 'T': if (v->count < 2) scroll(v, v->top, v->bottom, -(n > v->rows ? v->rows : n)); break; case 'b': if (v->last) { if (n > v->cols * v->rows) n = v->cols * v->rows; while (n-- > 0) put(v, v->last); } break; case 'm': if (!v->mark) pen(v); break; case 'h': mode(v, true); break; case 'l': mode(v, false); break;
    case 'r': if (!v->mark) { int t = n - 1, b = arg(v, 1, v->rows) - 1; if (b >= v->rows) b = v->rows - 1; if (t < b) { v->top = t; v->bottom = b; go_origin(v, 0, 0); } } break; case 's': if (!v->mark) save_cursor(v); break; case 'u': if (!v->mark) load_cursor(v); break; case 'g': if (arg(v, 0, 0) == 3) memset(v->tabs, 0, (size_t)v->cols); else v->tabs[v->x] = 0; break;
    case 'c': if (!v->mark && !arg(v, 0, 0)) answer(v, "\033[?62;22c"); break; case 'n': if (arg(v, 0, 0) == 5) answer(v, "\033[0n"); if (arg(v, 0, 0) == 6) { snprintf(text, sizeof(text), "\033[%s%d;%dR", v->mark ? "?" : "", v->y + 1 - (v->origin ? v->top : 0), v->x + 1); answer(v, text); } break; case 't': if (arg(v, 0, 0) == 18) { snprintf(text, sizeof(text), "\033[8;%d;%dt", v->rows, v->cols); answer(v, text); } break;
    }
}
static void osc(struct vt* v) { v->text[v->text_n] = 0; int k = atoi(v->text); char* s = strchr(v->text, ';'); if (!s) return; s++; if (k == 0 || k == 2) { size_t n = strlen(s); if (n >= sizeof(v->title)) n = sizeof(v->title) - 1; memcpy(v->title, s, n); while (n && ((unsigned char)v->title[n - 1] & 0xC0) == 0x80 && n == sizeof(v->title) - 1) n--; v->title[n] = 0; } if ((k == 10 || k == 11) && !strcmp(s, "?")) answer(v, k == 10 ? "\033]10;rgb:e4e4/e6e6/ebeb\033\\" : "\033]11;rgb:1717/1818/1c1c\033\\"); }
static void control(struct vt* v, uint8_t c) {
    switch (c) { case 7: v->bells++; break; case 8: if (v->x) v->x--; v->wrap_next = false; break; case 9: do { if (v->x < v->cols - 1) v->x++; } while (v->x < v->cols - 1 && !v->tabs[v->x]); v->wrap_next = false; break; case 10: case 11: case 12: down(v); if (v->newline) v->x = 0; break; case 13: v->x = 0; v->wrap_next = false; break; case 14: v->charset = 1; break; case 15: v->charset = 0; break; }
}
static void byte(struct vt* v, uint8_t c) {
    if (v->state == OSC || v->state == STRING) { if (c == 7 || c == 0x9C) { if (v->state == OSC) osc(v); v->state = TEXT; } else if (c == 27) v->state++; else if (c == 24 || c == 26) v->state = TEXT; else if (v->state == OSC && v->text_n < (int)sizeof(v->text) - 1) v->text[v->text_n++] = (char)c; return; }
    if (v->state == OSC_END || v->state == STRING_END) { if (v->state == OSC_END) osc(v); v->state = TEXT; if (c == '\\') return; v->state = ESCAPE; }
    if (c == 27) { v->state = ESCAPE; v->more = 0; return; } if (c == 24 || c == 26) { v->state = TEXT; return; } if (c < 32) { control(v, c); return; }
    switch (v->state) {
    case TEXT:
        if (v->more && (c < 0x80 || c >= 0xC0)) { v->more = 0; put(v, 0xFFFD); }     /* a character that was cut off */
        if (c < 0x80) { if (c != 127) put(v, c); return; } if (c >= 0xF8) { put(v, 0xFFFD); return; } if (c >= 0xC0) { v->more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1; v->cp = c & (0x3Fu >> v->more); return; } if (!v->more) { put(v, 0xFFFD); return; } v->cp = v->cp << 6 | (c & 0x3F); if (!--v->more) put(v, v->cp > 0x10FFFF || (v->cp >= 0xD800 && v->cp < 0xE000) ? 0xFFFD : v->cp < 0xA0 ? ' ' : v->cp); return;
    case ESCAPE:
        v->state = TEXT; switch (c) {
        case '[': v->state = CSI; memset(v->args, 0, sizeof(v->args)); memset(v->colon, 0, sizeof(v->colon)); v->count = 0; v->mark = v->inter = 0; break; case ']': v->state = OSC; v->text_n = 0; break; case 'P': case '_': case '^': case 'X': v->state = STRING; break; case '(': case ')': v->state = CHARSET; v->inter = (char)c; break; case '*': case '+': case '%': v->state = CHARSET; v->inter = 0; break; case '#': v->state = HASH; break;
        case '7': save_cursor(v); break; case '8': load_cursor(v); break; case 'D': down(v); break; case 'E': v->x = 0; down(v); break; case 'M': up(v); break; case 'H': v->tabs[v->x] = 1; break; case 'c': reset(v); break; case '=': v->app_keypad = true; break; case '>': v->app_keypad = false; break; } return;
    case CHARSET: if (v->inter) v->graphics[v->inter == ')'] = c == '0'; v->state = TEXT; return; case HASH: if (c == '8') for (int y = 0; y < v->rows; y++) for (int x = 0; x < v->cols; x++) v->screen[y].cells[x] = (struct vt_cell){.ch = 'E'}; v->state = TEXT; return;
    case CSI:
        if (c >= '0' && c <= '9') { if (!v->count) v->count = 1; int* a = &v->args[v->count - 1]; if (*a < 100000) *a = *a * 10 + c - '0'; } else if (c == ';' || c == ':') { if (!v->count) v->count = 1; if (v->count < 32) { v->colon[v->count] = c == ':'; v->args[v->count++] = 0; } else v->args[31] = 0; } else if (c >= '<' && c <= '?') v->mark = (char)c; else if (c >= 0x20 && c <= 0x2F) v->inter = (char)c; else { v->state = TEXT; if (c >= 0x40 && c <= 0x7E) csi(v, (char)c); } return;
    }
}
void vt_feed(struct vt* v, const uint8_t* s, size_t n) { v->changes++; for (size_t i = 0; i < n; i++) byte(v, s[i]); }
