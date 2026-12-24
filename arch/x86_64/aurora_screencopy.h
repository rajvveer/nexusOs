/* Screen capture protocols of Aurora (aurora_screencopy.c):
 *   ext_foreign_toplevel_list_v1 v1          the windows (title, app id, a stable identifier per window)
 *   ext_output_image_capture_source_manager_v1 v1, ext_foreign_toplevel_image_capture_source_manager_v1 v1
 *   ext_image_copy_capture_manager_v1 v1     sessions on a display or a window: shm buffers (XRGB8888/ARGB8888), damage,
 *                                            presentation time, cursors painted on request; pointer cursor sessions report
 *                                            the pointer's position and hot spot.
 * Only trusted clients see these globals: Aurora's own programs (/bin/aurora-app: Screenshot, the screen-sharing
 * picker; /usr/libexec/xdg-desktop-portal-aurora: the ScreenCast/Screenshot portal) and programs the user allowed in
 * System Settings > Privacy > Screen Recording (~/.aurora/screen-capture.conf, "allow=/absolute/path"), started without
 * LD_PRELOAD/LD_LIBRARY_PATH/LD_AUDIT, of the active session. While a capture session lives longer than a moment the
 * menu bar shows the screen-sharing indicator; clicking it stops every capture (sessions get "stopped"). */
#ifndef AURORA_SCREENCOPY_H
#define AURORA_SCREENCOPY_H
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

#define UI_ACT_CAPTURE_STOP 146   /* menu-bar screen-sharing indicator: stop all captures */
#define AURORA_CAPTURE_CONF ".aurora/screen-capture.conf"   /* under $HOME: allow=/path lines (Settings > Privacy) */

struct aurora_output;
struct aurora_window;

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
#endif
