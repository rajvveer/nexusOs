/* Aurora application toolkit: the look and the controls of every built-in application.
 *
 * Immediate mode. An application draws its whole window in its draw callback; a control registers the rectangle it
 * covers under an id while it is drawn (ui_hot), and the click callback asks ui_at(x, y) which id is there. Geometry
 * therefore exists once, in the drawing code. Hover, pressed and tooltip states come from the same rectangles: the
 * host (aurora_app.c) redraws when the control under the pointer changes.
 *
 * Coordinates are logical window pixels. All colours are 0xRRGGBB. Ids are non-zero; UI_ID(kind, index) builds them. */
#ifndef AURORA_UI_H
#define AURORA_UI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- palette ---- */
#define UI_BG       0x1B1C1F   /* window */
#define UI_SIDE     0x222327   /* sidebar */
#define UI_CARD     0x26272C   /* raised card */
#define UI_CARD2    0x2F3036   /* a control on a card, a hovered card */
#define UI_FIELD    0x2A2B30   /* text field, segmented control trough */
#define UI_LINE     0x34353B   /* hairline */
#define UI_TEXT     0xEEEFF2
#define UI_SUB      0xA3A6AE
#define UI_FAINT    0x70737C
#define UI_GREEN    0x30D158
#define UI_RED      0xFF453A
#define UI_ORANGE   0xFF9F0A
#define UI_YELLOW   0xFFD60A
#define UI_PURPLE   0xBF5AF2
#define UI_TEAL     0x40C8E0
#define UI_PINK     0xFF375F
#define UI_BLUE     0x0A84FF
extern uint32_t ui_accent;      /* the user's accent colour (System Settings > Appearance), blue by default */
void ui_theme_load(void);       /* reads it again */

#define UI_HEADER 52            /* header height of a window that draws its own header (app_unified) */
#define UI_LIGHTS 78            /* width the window buttons take at the left of the header */
#define UI_ID(kind, index) (((kind) << 16) | ((index) & 0xFFFF))
#define UI_KIND(id) ((id) >> 16)
#define UI_INDEX(id) ((id) & 0xFFFF)

/* ---- stroke icons (24 x 24 grid) ---- */
enum ui_glyphs {
    G_NONE, G_LEFT, G_RIGHT, G_UP, G_DOWN, G_ARROW_LEFT, G_ARROW_RIGHT, G_ARROW_UP, G_ARROW_DOWN, G_PLUS, G_MINUS, G_CLOSE, G_CHECK, G_SEARCH,
    G_GEAR, G_HOME, G_FOLDER, G_FOLDER_PLUS, G_FILE, G_TEXT, G_IMAGE, G_MUSIC, G_VIDEO, G_DOWNLOAD, G_DISPLAY, G_TRASH, G_RESTORE, G_STAR, G_CLOCK,
    G_GRID, G_LIST, G_SORT, G_EYE, G_EYE_OFF, G_COPY, G_CUT, G_PASTE, G_PENCIL, G_REFRESH, G_MORE, G_INFO, G_HELP, G_WARN, G_LOCK, G_USER, G_USERS,
    G_POWER, G_WIFI, G_CABLE, G_BLUETOOTH, G_VOLUME, G_MUTE, G_SUN, G_MOON, G_KEYBOARD, G_ACCESS, G_BRUSH, G_ERASER, G_BUCKET, G_PIPETTE, G_LINE,
    G_RECT, G_ELLIPSE, G_UNDO, G_REDO, G_SAVE, G_ZOOM_IN, G_ZOOM_OUT, G_ROTATE, G_FIT, G_PLAY, G_PAUSE, G_NEXT, G_PREV, G_FULLSCREEN, G_TERMINAL,
    G_CPU, G_MEMORY, G_DISK, G_ACTIVITY, G_CALENDAR, G_BELL, G_BELL_OFF, G_PACKAGE, G_ARCHIVE, G_OPEN, G_FLAG, G_BOMB, G_BACKSPACE, G_SIDEBAR,
    G_UPLOAD, G_WINDOWS, G_PALETTE, G_MIC, G_TIMER, G_LAYERS, G_BOOK, G_COMMAND, G_CIRCLE, G_CHECK_CIRCLE, G_GLOBE, G_FILTER, G_STOP, G_TYPE, G_EJECT, G_PHONE, G_SHIELD, G_LINK, G_MOUSE, G_LOGOUT, G_NOTE, G_PIN, G_GAME, G_COUNT
};
void ui_glyph(int glyph, int x, int y, int size, uint32_t color);           /* top left corner */
void ui_glyph_a(int glyph, int x, int y, int size, uint32_t color, int alpha);

/* ---- text of any size, centred on the line cy ---- */
int  ui_txt(int x, int cy, const char* s, int px, int bold, uint32_t color);  /* returns the end */
int  ui_txt_n(int x, int cy, const char* s, int n, int px, int bold, uint32_t color);
int  ui_txt_w(const char* s, int px, int bold);
int  ui_txt_wn(const char* s, int n, int px, int bold);
void ui_txt_c(int cx, int cy, const char* s, int px, int bold, uint32_t color);
void ui_txt_r(int right, int cy, const char* s, int px, int bold, uint32_t color);
int  ui_txt_fit(int x, int cy, int w, const char* s, int px, int bold, uint32_t color);    /* ends with ... when too long */
void ui_txt_fit_c(int cx, int cy, int w, const char* s, int px, int bold, uint32_t color);
int  ui_para(int x, int y, int w, const char* s, int px, int line, uint32_t color, int max_lines);   /* word wrapped; y: top; returns the bottom */

/* Monospace text on a grid of whole physical pixels (terminal, source text). Sizes and positions here are PHYSICAL pixels. */
struct ui_mono { int px, w, h, base; bool face; };              /* a cell: width, height, baseline below its top; face: a real font */
void ui_mono_metrics(struct ui_mono* m, int px);                /* px: logical text size */
void ui_mono_char(const struct ui_mono* m, int x, int y, uint32_t cp, int cells, int bold, uint32_t color);
void ui_phys_fill(int x, int y, int w, int h, uint32_t color);
int  ui_to_phys_x(int x), ui_to_phys_y(int y);
int  ui_phys_scale(void);                                       /* 120 = 100 % */

/* ---- shapes ---- */
void ui_fill(int x, int y, int w, int h, uint32_t color);
void ui_box(int x, int y, int w, int h, int r, uint32_t color);
void ui_card(int x, int y, int w, int h);
void ui_hair(int x, int y, int w);          /* horizontal hairline */
void ui_vhair(int x, int y, int h);
void ui_clip(int x, int y, int w, int h);   /* drawing and controls stay inside until ui_unclip (one level) */
void ui_unclip(void);
uint32_t ui_shade(uint32_t color, int percent);   /* > 0 lighter, < 0 darker */
uint32_t ui_mix_colors(uint32_t a, uint32_t b, int alpha);                       /* alpha 0..255 of b over a */
void ui_stroke(int x, int y, int w, int h, int r, int alpha);                      /* a white outline */
void ui_stroke_color(int x, int y, int w, int h, int r, uint32_t color, int alpha);
void ui_tint(int x, int y, int w, int h, int r, uint32_t color, int alpha);
void ui_grad(int x, int y, int w, int h, int r, uint32_t top, uint32_t bottom);
void ui_dot(int cx, int cy, int r, uint32_t color);
void ui_note_button(int x, int y, int w, int h, const char* label);                /* tells the screen reader about a hand-drawn button */

/* ---- controls ---- */
enum { UI_ON = 1, UI_OFF = 2, UI_PRIMARY = 4, UI_DANGER = 8, UI_GHOST = 16, UI_SECRET = 32, UI_SMALL = 64, UI_LEFT = 128 };
void ui_hot(int id, int x, int y, int w, int h);
void ui_tip(const char* text);              /* tooltip of the control registered last */
void ui_hand(int shape);                    /* pointer shape of the control registered last (UI_CURSOR_*) */
int  ui_at(int x, int y);
bool ui_over(int id);
bool ui_held(int id);
void ui_icon_button(int id, int x, int y, int size, int glyph, int flags, const char* tip);
void ui_button(int id, int x, int y, int w, int h, const char* label, int glyph, int flags);
void ui_say(const char* name);   /* what a screen reader calls the next button ("Add Notes" for an "Add" in a list) */
int  ui_button_w(const char* label, int glyph);
void ui_segments(int first_id, int x, int y, int w, int h, const char* const* labels, int n, int selected);
void ui_icon_segments(int first_id, int x, int y, int h, const int* glyphs, const char* const* tips, int n, int selected);
void ui_switch(int id, int x, int y, bool on, int flags);       /* 38 x 22 */
void ui_slider(int id, int x, int y, int w, int permille);      /* height 20 */
int  ui_slider_at(int x, int w, int pointer);                   /* pointer position -> permille */
void ui_progress(int x, int y, int w, int h, int permille, uint32_t color);
void ui_side_head(int x, int y, const char* label);             /* 24 high */
void ui_side_item(int id, int x, int y, int w, int glyph, uint32_t tint, const char* label, const char* badge, bool selected);   /* 32 high */
void ui_row(int id, int x, int y, int w, int h, bool selected);
void ui_empty(int cx, int cy, int glyph, const char* title, const char* text);
void ui_avatar_letter(int x, int y, int size, const char* name);

/* ---- one-line text entry ---- */
struct ui_edit { char text[1024]; int cursor, anchor, shift; bool secret; };   /* secret: a password, never copied */
void ui_edit_set(struct ui_edit* e, const char* text);          /* cursor at the end */
void ui_edit_all(struct ui_edit* e);                            /* select everything */
bool ui_edit_key(struct ui_edit* e, uint32_t sym, unsigned mods, const char* utf8);   /* true: consumed */
void ui_edit_click(struct ui_edit* e, int id, int x);           /* put the caret where the field was clicked */
void ui_entry(int id, int x, int y, int w, int h, struct ui_edit* e, bool focused, const char* placeholder, int glyph, int flags);

/* ---- scrolling: pos glides to target, one step per display frame ---- */
struct ui_scroll { double pos, target; int max, view; };
void ui_scroll_range(struct ui_scroll* s, int view, int total); /* call while drawing: clamps, advances the glide */
void ui_scroll_by(struct ui_scroll* s, int pixels);
void ui_scroll_show(struct ui_scroll* s, int top, int bottom);  /* bring a range into view */
void ui_scrollbar(int id, int x, int y, int h, const struct ui_scroll* s);
void ui_scroll_drag(struct ui_scroll* s, int y, int track_y, int track_h, int phase);

/* ---- overlays (drawn by the host on top of the window; they get the input first) ---- */
struct ui_item { int id; const char* label; int glyph; int flags; const char* keys; };   /* label NULL: a separator */
void ui_menu(int x, int y, const struct ui_item* items, int n, void (*pick)(int id));
bool ui_menu_open(void);
void ui_ask(const char* title, const char* text, const char* yes, int flags, void (*done)(bool yes));   /* a question */
void ui_ask_text(const char* title, const char* text, const char* value, const char* yes, int select, void (*done)(const char* text));   /* select: characters selected at first, -1 all; done(NULL): cancelled */
void ui_ask_secret(const char* title, const char* text, const char* yes, int flags, void (*done)(const char* password));      /* the password is wiped after done */
bool ui_asking(void);
bool ui_ask_centre(int* x, int* y);                             /* the middle of its confirming button; false: no question is open */
void ui_toast(const char* text);
void ui_toastf(const char* format, ...) __attribute__((format(printf, 1, 2)));

/* ---- for the host ---- */
void ui_frame_begin(int w, int h);
void ui_frame_overlays(void);
bool ui_pointer(int x, int y, bool down);   /* true: the look changed */
bool ui_overlay_press(int x, int y);        /* true: an overlay took the press */
bool ui_overlay_key(uint32_t sym, unsigned mods, const char* utf8);
bool ui_overlay_open(void);
bool ui_overlay_tick(uint64_t now);         /* tooltip and toast timing; true: redraw */
int  ui_overlay_wait(uint64_t now);         /* milliseconds until the next change, -1 none */
enum { UI_CURSOR_ARROW, UI_CURSOR_TEXT, UI_CURSOR_HAND, UI_CURSOR_CROSS, UI_CURSOR_EW, UI_CURSOR_NS, UI_CURSOR_NWSE, UI_CURSOR_NESW, UI_CURSOR_COUNT };
int  ui_pointer_shape(void);
void ui_cursor_image(int shape, uint32_t* argb, int w, int h, int scale120, int* hot_x, int* hot_y);   /* leaves the canvas changed */
void ui_hover_query(void);                  /* installs the hover look of the older appui_px_* widgets */
#endif
