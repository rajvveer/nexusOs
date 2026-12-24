/* What an Aurora application can ask of its window host (aurora_app.c), beyond kernel/window.h.
 *
 * window_create() gives a window with a title bar. app_unified() makes the content cover the whole window instead: the
 * application draws its own header (UI_HEADER high), the host only puts the three window buttons on it, and a press on
 * a part of the header that is no control moves the window. */
#ifndef AURORA_HOST_H
#define AURORA_HOST_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { APP_SHIFT = 1, APP_CTRL = 2, APP_ALT = 4, APP_SUPER = 8 };
struct app_hooks {
    bool (*key)(uint32_t sym, unsigned mods, const char* utf8);   /* xkb keysym, APP_* modifiers, the typed text ("" none); true: consumed */
    void (*context)(int x, int y);                     /* right button */
    void (*wheel)(int x, int y, int dx, int dy);       /* pixels, positive: down / right */
    void (*drag)(int x, int y, int phase);             /* left button: 0 press, 1 motion, 2 release (after the click callback) */
    bool (*tick)(void);                                /* every tick_ms; true: redraw */
    int tick_ms;
    bool (*close)(void);                               /* false: keep the window */
    void (*cleanup)(void);
};
void app_hooks(const struct app_hooks* hooks);         /* keeps the pointer */
void app_unified(int header);                          /* header: height of the zone that moves the window */
void app_size(int w, int h, int min_w, int min_h);     /* logical pixels, before the window is shown */
void app_resize(int w, int h);                          /* later, not while maximized */
void app_title(const char* title);
void app_redraw(void);
void app_animate(void);                                /* draw another frame at the next display refresh */
uint64_t app_ms(void);                                 /* monotonic milliseconds */
int app_clicks(void);                                  /* 1, 2, 3: this press is a single, double, triple click */
unsigned app_mods(void);
bool app_focused(void);
/* For dialogs that give something away: false until the window has had the keyboard for 700 ms - what is typed or clicked
 * in that time was meant for the window before it. pressed: a key or a button now, which starts the time again. */
bool app_calm(bool pressed);
bool app_maximized(void);
bool app_fullscreen(void);
void app_set_fullscreen(bool on);
void app_chrome(bool visible);                         /* the window buttons (and in full screen the pointer) can hide while a film plays */
void app_keep_awake(bool on);                          /* no screen lock and no sleep while it is on */
void app_quit(void);                                   /* close without asking */
void app_copy(const char* text, size_t size);          /* to the clipboard */
void app_paste(void (*done)(const char* text, size_t size));
void app_watch(int fd);                                /* wake (and tick) when fd is readable; -1 none */
void app_pointer(int* x, int* y);
#endif
