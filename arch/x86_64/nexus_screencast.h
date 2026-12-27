/* ScreenCast for xdg-desktop-portal-aurora (nexus_screencast.c, linked into nexus_portal.c):
 * org.freedesktop.impl.portal.ScreenCast version 5 - CreateSession, SelectSources (monitor and window sources,
 * multiple, cursor modes hidden/embedded), Start (Aurora's picker `aurora-app screenshare` asks the user which display
 * or window to share), session Close/Closed. Each shared source is an ext-image-copy-capture-v1 session on Aurora
 * (aurora_screencopy.c) published as a PipeWire Video/Source stream (BGRx/BGRA, shared-memory buffers that are the
 * Wayland capture buffers themselves: no extra copy), driven by the capture's damage up to the negotiated frame rate.
 * libpipewire-0.3.so.0 is loaded on first use (without PipeWire the other portals work and Start answers 2).
 * Restore tokens (persist_mode): Start gives the frontend restore_data ("aurora", 1, the chosen sources); from any other
 * caller they are ignored and the picker asks.
 * org.freedesktop.impl.portal.RemoteDesktop version 2 (desk3 round 2): CreateSession, SelectDevices (keyboard, pointer;
 * persist_mode), ScreenCast.SelectSources on the same session, Start (the same picker asks "Allow Remote Control"),
 * NotifyPointerMotion/MotionAbsolute (screen streams)/Button/Axis/AxisDiscrete, NotifyKeyboardKeycode/Keysym (US
 * layout) - accepted only from the frontend connection that created the session - through one /dev/uinput device per
 * session (its pressed keys are released when the session ends). desk3b: touchscreen (NotifyTouchDown/Motion/Up, a
 * direct-touch uinput device over the desktop), ConnectToEIS (libeis: pointer, absolute pointer, keyboard with Aurora's
 * active keymap, touch), keysyms through the active keymap (Shift/AltGr as its levels need), absolute motion on window
 * streams, and the stop channel of Aurora's menu-bar indicator for input sessions (LED_MISC written into the device). */
#ifndef NEXUS_SCREENCAST_H
#define NEXUS_SCREENCAST_H
#include <dbus/dbus.h>
#include <poll.h>
#include <stdbool.h>
#include <sys/types.h>

#define I_CAST "org.freedesktop.impl.portal.ScreenCast"
#define CAST_POLLFDS 40   /* desk3b: + EIS servers and remote devices */
void screencast_init(DBusConnection* bus);
DBusHandlerResult screencast_call(DBusMessage* m, const char* member);            /* a method of I_CAST */
DBusHandlerResult screencast_properties(DBusMessage* m, const char* member);      /* Properties.Get/GetAll of I_CAST */
int screencast_pollfds(struct pollfd* fds, int capacity);                         /* fds to wait on (at most CAST_POLLFDS) */
void screencast_dispatch(const struct pollfd* fds, int n);                        /* after poll(), the same fds */
int screencast_timeout(int timeout);                                              /* the poll timeout, shortened for frames */
bool portal_frontend(DBusMessage* m);                                             /* nexus_portal.c: m comes from the portal frontend, which has asked the user */
bool screencast_child(pid_t pid, int status);                                     /* a picker exited: true if it was ours */
#define I_REMOTE "org.freedesktop.impl.portal.RemoteDesktop"
DBusHandlerResult remote_call(DBusMessage* m, const char* member);                /* a method of I_REMOTE */
DBusHandlerResult remote_properties(DBusMessage* m, const char* member);          /* Properties.Get/GetAll of I_REMOTE */
#endif
