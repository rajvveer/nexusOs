/* The terminal's screen (arch/x86_64/aurora_vt.c) on the build machine: tests/test_aurora_models.py. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../arch/x86_64/aurora_vt.h"

static struct vt* v; static char answer[256]; static size_t answered;
static void heard(void* owner, const char* s, size_t n) { (void)owner; assert(answered + n < sizeof(answer)); memcpy(answer + answered, s, n); answered += n; answer[answered] = 0; }
static void start(int cols, int rows) { vt_free(v); v = vt_new(cols, rows); assert(v); v->reply = heard; answered = 0; }
static void put(const char* s) { vt_feed(v, (const uint8_t*)s, strlen(s)); }
static void row_line(int line, int y, const char* s) {
    const struct vt_line* l = vt_at(v, y); char text[512]; int n = 0; assert(l); for (int x = 0; x < l->n; x++) if (!(l->cells[x].style & VT_TAIL)) n += vt_utf8(text + n, l->cells[x].ch ? l->cells[x].ch : ' '); while (n && text[n - 1] == ' ') n--; text[n] = 0;
    if (strcmp(text, s)) { fprintf(stderr, "line %d: row %d is \"%s\", expected \"%s\"\n", line, y, text, s); abort(); }
}
#define row(y, s) row_line(__LINE__, y, s)
static const struct vt_cell* cell(int y, int x) { return &vt_at(v, y)->cells[x]; }

static void cursor_and_erase(void) {
    start(5, 3); put("abcde"); assert(v->wrap_next && v->y == 0 && v->x == 4);
    put("fghi\rX\033[K"); row(0, "abcde"); row(1, "X"); put("\033[1;2H\033[2P"); row(0, "ade"); put("\033[2@"); row(0, "a  de"); put("BC\033[1K"); row(0, "    e");
    put("\033[2J\033[H\033[?7labcdef"); row(0, "abcdf"); put("\033[?7h\033[2;2H\0337\033[3;5H\0338!\033[6n"); row(1, " !"); assert(!strcmp(answer, "\033[2;3R"));
    put("\033[2J\033[Hfoo\bA\r\nbar"); row(0, "foA"); row(1, "bar");
}
static void colours_and_titles(void) {
    start(20, 5); put("\033[1;4;31;44mR\033[0;38;5;142;48;2;255;254;253mQ\033[0mn");
    assert(cell(0, 0)->fg == (VT_INDEXED | 1) && cell(0, 0)->bg == (VT_INDEXED | 4) && cell(0, 0)->style == (VT_BOLD | VT_UNDER));
    assert(cell(0, 1)->fg == (VT_INDEXED | 142) && cell(0, 1)->bg == (VT_RGB | 0xFFFEFD) && !cell(0, 1)->style); assert(!cell(0, 2)->fg && !cell(0, 2)->bg && !cell(0, 2)->style);
    put("\033]0;a title\a\033]52;c;hidden\033\\\033Pignored\033\\Z"); row(0, "RQnZ"); assert(!strcmp(v->title, "a title"));
    put("\033[?1049h\033[?25lalt"); assert(v->alternate && v->hidden && !strcmp(v->title, "a title")); put("\033[?1049l\033[?25h."); row(0, "RQnZ."); assert(!v->hidden && !v->alternate);
    put("\033[?1h\033[?2004h\033[?1006h\033[?1002h"); assert(v->app_cursor && v->paste && v->sgr_mouse && v->mouse == 1002); put("\033[?1l\033[?2004l\033[?1002l"); assert(!v->app_cursor && !v->paste && !v->mouse);
}
static void letters(void) {
    start(10, 3); put("\xe0\xa4\xa8\xe4\xb8\xad" "a"); assert(cell(0, 0)->ch == 0x928 && cell(0, 1)->ch == 0x4E2D && (cell(0, 1)->style & VT_WIDE) && (cell(0, 2)->style & VT_TAIL) && cell(0, 3)->ch == 'a');
    put("e\xcc\x81"); assert(cell(0, 4)->ch == 'e' && cell(0, 4)->mark == 0x301); put("\r\n\xff\xc3("); assert(cell(1, 0)->ch == 0xFFFD && cell(1, 1)->ch == 0xFFFD && cell(1, 2)->ch == 0x28 && vt_width(0x4E2D) == 2 && vt_width('a') == 1 && !vt_width(0x301));
    put("\033[3;10H\xe4\xb8\xad"); assert(cell(2, 0)->ch == 0x4E2D);        /* a wide character never splits at the edge */
}
static void scrolling(void) {
    start(8, 4); put("a\r\nb\r\nc\r\nd\r\n"); assert(v->history == 1); row(-1, "a"); row(0, "b"); row(2, "d"); put("e\r\n"); assert(v->history == 2); row(-2, "a");
    put("\033[2;3r\033[3;1H\n"); row(0, "c"); row(1, "e"); row(2, ""); assert(v->history == 2); put("\033[r");       /* a scroll region is no history */
    start(8, 4); for (int i = 0; i < VT_PAST + 500; i++) { char s[4] = {'\r', '\n', (char)('A' + i % 26), 0}; put(s); } assert(v->history == VT_PAST && v->dropped > 0);
    char s[2] = {(char)('A' + (VT_PAST + 499) % 26), 0}; row(3, s); s[0] = (char)('A' + (VT_PAST + 499 - 3 - VT_PAST) % 26); row(-VT_PAST, s); put("\033[3J"); assert(!v->history);
}
static void resizing(void) {
    start(8, 4); put("one two three"); row(0, "one two"); row(1, "three"); vt_resize(v, 20, 4); row(0, "one two three"); vt_resize(v, 4, 4); row(0, "one"); row(1, "two"); vt_resize(v, 20, 4);
    row(0, "one two three"); assert(v->y == 0 && v->x == 13); put("\r\nlast"); vt_resize(v, 20, 1); row(0, "last"); row(-1, "one two three"); vt_resize(v, 20, 4); put("!"); vt_clear(v); row(0, "last!"); assert(!v->history);
}
static void nonsense(void) {
    start(1, 1); put("\033[99999999999999999999999999C\033[;;;;;;;;;;;;;;;;;;;H!\033[999999999P\033[999999999L\033[999999999S");
    uint32_t seed = 17; static const char* const some[] = {"\033[?1049h", "\033[?1049l", "\033[", "\033]0;", "\033[5;2r", "\033[?6h", "\033[4h", "\033(0", "\xe4\xb8\xad", "\033[1;1H", "\033[M", "\033[@", "\033[J"};
    for (int i = 0; i < 300000; i++) {
        seed = 1664525 * seed + 1013904223; uint8_t byte = (uint8_t)(seed >> 24); answered = 0;
        if (!(i % 1009)) vt_resize(v, (int)(seed % 300) + 1, (int)((seed >> 16) % 90) + 1); else if (!(i % 7)) put(some[(seed >> 8) % (sizeof(some) / sizeof(*some))]); else vt_feed(v, &byte, 1);
        assert(v->x >= 0 && v->x < v->cols && v->y >= 0 && v->y < v->rows && v->top >= 0 && v->top <= v->bottom && v->bottom < v->rows && v->history >= 0 && v->history <= VT_PAST);
    }
}
int main(void) {
    cursor_and_erase(); colours_and_titles(); letters(); scrolling(); resizing(); nonsense(); vt_free(v);
    puts("Aurora terminal screen passed: escape sequences, colours, wide characters, history, rewrapping, random input"); return 0;
}
