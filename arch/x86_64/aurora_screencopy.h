/* Screen capture protocols of Aurora (aurora_screencopy.c):
 *   ext_foreign_toplevel_list_v1 v1          the windows (title, app id, a stable identifier per window)
 *   ext_output_image_capture_source_manager_v1 v1, ext_foreign_toplevel_image_capture_source_manager_v1 v1
 *   ext_image_copy_capture_manager_v1 v1     sessions on a display or a window: shm buffers (XRGB8888/ARGB8888), damage,
 *                                            presentation time, cursors painted on request; pointer cursor sessions report
 *                                            the pointer's position and hot spot.
 * Who may capture is one rule, for these protocols and for "screenshot" and "frame" of the control socket:
 *   - always: the desktop portal (/usr/libexec/xdg-desktop-portal-aurora), which asks the user, and the programs that the
 *     user allowed ("allow=/absolute/path" lines of ~/.aurora/screen-capture.conf);
 *   - Aurora's own Screenshot (/bin/aurora-app, which any program can start) when the user asked for the picture: by the
 *     Print key, or by a key or button pressed in a window of the same process (the panel, or the question that it shows
 *     when another program started it).
 * A program is known by its installed file when it connects, without LD_PRELOAD/LD_LIBRARY_PATH/LD_AUDIT, without a
 * debugger and in Aurora's own namespaces, and only as long as the very program that made the connection runs there and
 * nobody got into it (aurora_same_program(), asked again for every picture: the process that connected takes it, not a
 * child). It gets pictures only while its session is the active one. While a capture lives longer than a moment the menu
 * bar shows the screen-sharing indicator; clicking it stops every capture (sessions get "stopped"). What this does not
 * cover: a program that can write the user's files (the allow list is one of them), and in another user's session the
 * control socket, whose programs Aurora cannot look at. */
#ifndef AURORA_SCREENCOPY_H
#define AURORA_SCREENCOPY_H
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

#define UI_ACT_CAPTURE_STOP 146   /* menu-bar screen-sharing indicator: stop all captures */
#define AURORA_CAPTURE_CONF ".aurora/screen-capture.conf"   /* under $HOME: allow=/path lines (Settings > Privacy) */

struct aurora_output;
struct aurora_window;
enum aurora_program { AURORA_PROGRAM_OTHER, AURORA_PROGRAM_APP, AURORA_PROGRAM_ALLOWED, AURORA_PROGRAM_PORTAL };   /* the last two may always capture */

/* ---- services of desktop.c ---- */
/* Draw the pointer as it is shown on output o into pixels (o's mode size, pitch in pixels) */
void aurora_host_cursor_paint(struct aurora_output* o, uint32_t* pixels, int width, int height, int pitch);
void aurora_host_pointer(int* x, int* y);                 /* desktop coordinates of the pointer */

/* ---- entry points for desktop.c ---- */
bool aurora_screencopy_init(struct wl_display* display);
/* After output o was presented (rects: output pixels, the damage shown; scene false: only the pointer moved). */
void aurora_screencopy_presented(struct aurora_output* o, const int32_t (*rects)[4], int n, bool scene);
void aurora_screencopy_content(struct aurora_window* w);  /* a window's surface tree committed new content */
void aurora_screencopy_window_gone(struct aurora_window* w);   /* a toplevel role ended (before its memory is reused) */
void aurora_screencopy_stop_all(void);                    /* the indicator: end every capture */
bool aurora_screencopy_global_visible(const struct wl_client* client, const struct wl_global* global);
bool aurora_screencopy_active(void);                      /* the indicator is shown */
void aurora_screencopy_input(struct wl_client* client);   /* the user pressed a key or a button in a window of this client */

/* ---- who may capture ---- */
enum aurora_program aurora_screencopy_program(int connection, pid_t pid, uid_t uid);   /* ask when the process connects, not later */
void aurora_screencopy_permit(pid_t pid);                 /* this process takes a picture for the user (the Print key) */
bool aurora_screencopy_socket(void);                      /* the control socket is about to give a picture; false: the user stopped it */
#endif
