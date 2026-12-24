/* Aurora remote-control indicator (aurora_remote.c, desk3b): while a RemoteDesktop session holds an input device (the
 * portal backend's uinput devices "Aurora remote desktop ..."), an orange menu-bar item shows it - also for sessions that
 * share no screen (input only, where the purple screen-sharing indicator does not appear). Clicking it stops every such
 * session: LED_MISC is written into each device's evdev node, uinput hands it to its owner (nexus_screencast.c), which
 * ends the session (the portal's Session.Closed).
 * A program that opens /dev/uinput itself makes game controllers only (uinput.c). The portal backend, which has asked the
 * user, gets a descriptor that Aurora opened: control command "remote-input" with one end of a socket pair (SCM_RIGHTS). */
#ifndef AURORA_REMOTE_H
#define AURORA_REMOTE_H
#include <stdbool.h>
struct wl_event_loop;
#define UI_ACT_REMOTE_STOP 147   /* menu-bar remote-control indicator: stop every remote session */
bool aurora_remote_init(struct wl_event_loop* loop);
void aurora_remote_stop_all(void);
bool aurora_remote_active(void);
#endif
