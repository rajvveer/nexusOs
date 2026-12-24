/* A text editor inside an Aurora window (aurora_area.c): UTF-8, soft wrapping, selection with keys and mouse, clipboard,
 * undo, search. The application owns the frame around it. */
#ifndef AURORA_AREA_H
#define AURORA_AREA_H
#include "aurora_ui.h"
struct area_line { size_t start; int len, y; short h; bool first; };    /* one row on the screen; first: begins a paragraph */
struct area_change { size_t at; char *removed, *added; size_t removed_n, added_n; size_t cursor, anchor; bool typing; };
struct text_area {
    char* text; size_t len, room, cursor, anchor; bool read_only, mono; int px, title_px;       /* title_px: size of the first paragraph, 0: like the rest */
    struct ui_scroll scroll; unsigned version;                                          /* counts changes */
    struct area_line* lines; size_t line_count, line_room; int laid_w, laid_scale, laid_px, total_h; bool laid_mono;
    struct area_change* undo; int undo_n, undo_at; uint64_t typed;
    int x, y, w, h, id, wish; struct ui_mono cell; bool wishing;
};
bool area_set(struct text_area* a, const char* text, size_t len);       /* new contents, no undo */
void area_free(struct text_area* a);
void area_draw(struct text_area* a, int id, int x, int y, int w, int h, bool focused, uint32_t color);
bool area_key(struct text_area* a, uint32_t sym, unsigned mods, const char* utf8);      /* true: consumed */
void area_press(struct text_area* a, int x, int y);
void area_drag(struct text_area* a, int x, int y);
void area_replace(struct text_area* a, size_t from, size_t to, const char* s, size_t n, bool typing);
void area_undo(struct text_area* a, bool redo);
void area_copy(const struct text_area* a);
void area_cut(struct text_area* a);
void area_paste(struct text_area* a);
bool area_find(struct text_area* a, const char* needle, int direction, bool here);      /* here: the match at the selection counts */
int area_matches(const struct text_area* a, const char* needle, int* which);            /* which: number of the selected one, 0 none */
void area_reveal(struct text_area* a);
void area_place(const struct text_area* a, size_t* line, size_t* column);               /* of the cursor, from 1 */
#endif
