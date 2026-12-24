/* The screen of a terminal: understands what programs write (xterm-256color) and keeps cells, colours and history.
 * It knows nothing about windows or processes (aurora_terminal.c does). */
#ifndef AURORA_VT_H
#define AURORA_VT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum { VT_BOLD = 1, VT_DIM = 2, VT_ITALIC = 4, VT_UNDER = 8, VT_INVERSE = 16, VT_HIDDEN = 32, VT_STRIKE = 64, VT_WIDE = 128, VT_TAIL = 256 };     /* WIDE: two cells; TAIL: the second of them */
#define VT_INDEXED 0x01000000u      /* colours: 0 the default one, INDEXED | 0..255, RGB | 0xRRGGBB */
#define VT_RGB 0x02000000u
struct vt_cell { uint32_t ch, fg, bg; uint16_t style, mark; };      /* mark: a combining character on ch */
struct vt_line { struct vt_cell* cells; int n; bool wrapped; };     /* wrapped: goes on in the next line without a line break */
struct vt {
    int cols, rows, x, y, top, bottom, history; bool alternate, wrap_next;
    struct vt_line *screen, *other, *past; int past_at;             /* past: a ring, the oldest line at past_at */
    struct vt_cell pen; struct { int x, y; struct vt_cell pen; bool origin; int charset; } saved[2]; int charset; bool graphics[2];
    bool app_cursor, app_keypad, origin, autowrap, insert, newline, hidden, reverse, paste, focus, sgr_mouse; int mouse, shape;    /* mouse: 0, 9, 1000, 1002, 1003 */
    uint8_t* tabs; int state, args[32], colon[32], count; char mark, inter; uint32_t cp, last; int more; char text[1024]; int text_n;
    char title[256]; unsigned bells, changes, dropped;              /* dropped: history lines that fell out at the top */
    void (*reply)(void* owner, const char* s, size_t n); void* owner;
};
#define VT_PAST 5000
struct vt* vt_new(int cols, int rows);
void vt_free(struct vt* v);
void vt_feed(struct vt* v, const uint8_t* data, size_t n);
void vt_resize(struct vt* v, int cols, int rows);                   /* long lines are wrapped again */
const struct vt_line* vt_at(const struct vt* v, int row);           /* 0..rows-1: the screen; -history..-1: before it */
void vt_clear(struct vt* v);                                        /* everything but the line with the cursor */
int vt_width(uint32_t cp);                                          /* 0, 1 or 2 cells */
int vt_utf8(char* out, uint32_t cp);
#endif
