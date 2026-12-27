/* System Settings (aurora-app settings [PAGE]) and Network (aurora-app network): a sidebar of pages and one page.
 *
 * Adding a page: write it in its own file as a `const struct settings_page` and add it to the table in
 * aurora_settings.c (and the file to aurora.py's Aurora app sources). Pages talk to the compositor through
 * settings_request() (the control socket, aurora_control.h) or to the system through their own files.
 *
 * A page draws with aurora_ui.h into the column it is given; y already contains the scrolling, the page returns where
 * it ends. Control ids are UI_ID(kind, index) with kind 1 to 63. Something that has to stay in view (a form, a
 * question) is drawn by `overlay`, over the page and not scrolled. */
#ifndef AURORA_SETTINGS_H
#define AURORA_SETTINGS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct settings_page {
    const char* id;                              /* command-line name: aurora-app settings <id> */
    const char* name;                            /* sidebar label and title */
    int glyph; uint32_t tint;
    const char* words;                           /* what else finds it in the search */
    void (*enter)(void);                         /* the page is shown (refresh its state) */
    void (*leave)(void);                         /* another page is shown or the window closes; may be NULL */
    int  (*draw)(int x, int y, int w);           /* returns the bottom */
    void (*overlay)(int x, int y, int w, int h); /* the visible part of the content; may be NULL */
    void (*click)(int id, int x, int y);         /* id: the control under the pointer, 0 none */
    void (*drag)(int x, int y, int phase);       /* 0 press (after click), 1 motion, 2 release; may be NULL */
    bool (*key)(uint32_t sym, unsigned mods, const char* utf8);   /* true: used; may be NULL */
    bool (*tick)(void);                          /* about every 50 ms; true: redraw; may be NULL */
};
/* Send request (one or more "\n"-terminated lines) on the control socket; true on "OK". reply receives the reply
 * text before the status line (or the error reason). */
bool settings_request(const char* request, char* reply, size_t size);
void settings_message(const char* text);         /* a short note over the window */
void settings_redraw(void);
void settings_show_row(int y, int height);  /* call once when keyboard focus changes */

/* ---- the look of a page ---- */
int  set_head(int x, int y, int w, const char* title, const char* text);   /* the name of a group (text: an explanation, may be NULL); returns the top of its card */
void set_row(int x, int y, int w, int h, const char* label, const char* detail, int room);   /* one line of a card; room: width its controls take at the right; a hairline above unless y is the card's top */
void set_line(int x, int y, int w);              /* the hairline between two rows */
int  set_note(int x, int y, int w, int glyph, uint32_t color, const char* text);   /* a remark; returns the bottom */
void set_badge(int x, int y, int size, int glyph, uint32_t color);         /* a white icon on a coloured tile */
int  set_sheet(int x, int y, int w, int h, int width, int height, const char* title, const char* text, int* left);   /* a form over the page: returns the top of its fields */
enum { SET_ROW = 50, SET_GAP = 26, SET_BLANK = 63 };

extern const struct settings_page settings_wifi, settings_network, settings_bluetooth, settings_displays, settings_sound, settings_appearance,
                                  settings_a11y, settings_keyboard, settings_datetime, settings_defaults, settings_startup, settings_privacy, settings_storage, settings_users, settings_upgrade, settings_health;
int aurora_settings_open(const char* page);      /* the window with every page */
int aurora_network_open(void);                   /* the window with the connections only */
bool settings_wifi_present(void);                /* aurora_wifi.c: there is a Wi-Fi adapter */
#endif
