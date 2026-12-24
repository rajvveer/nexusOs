/* The primary selection (aurora_primary.c): zwp_primary_selection_device_manager_v1 v1 - what is selected with the mouse
 * is pasted with the middle button, between Wayland programs and, through the X window manager (aurora_xwm.c), the X11
 * PRIMARY selection. As for the clipboard, only the program with the keyboard focus may set it or read it (a background
 * program can neither sniff nor replace what the user selected); it is cleared when the active session changes. */
#ifndef AURORA_PRIMARY_H
#define AURORA_PRIMARY_H
#include <stdbool.h>
#include <wayland-server.h>

bool aurora_primary_init(struct wl_display* display);
void aurora_primary_focus(void);                        /* the keyboard focus changed: offer the selection to the new client */
void aurora_primary_clear(void);                        /* session switch / lock: forget it */
/* ---- the X11 PRIMARY bridge (aurora_xwm.c) ---- */
void aurora_primary_from_x11(const char* const* mimes, int count);   /* an X program owns PRIMARY (count 0: nobody) */
int aurora_primary_types(const char** types, int capacity);          /* the Wayland owner's MIME types (0 when X owns it) */
bool aurora_primary_send(const char* mime, int fd);                  /* the Wayland owner writes MIME to fd (closed here) */
/* aurora_xwm.c: the Wayland primary selection changed (owner NULL: none; from_x11: it is the X owner's own) */
void aurora_xwm_primary_changed(const void* owner, bool from_x11);
void aurora_xwm_primary_send(const char* mime, int fd);              /* read X's PRIMARY as MIME into fd */
#endif
