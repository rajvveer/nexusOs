/* Aurora touch input (aurora_touch.c, desk3b): touchscreens (evdev direct-touch multitouch devices: QEMU's
 * virtio-multitouch-pci through virtio_input.c, RemoteDesktop/EIS touch through uinput) to wl_touch clients, with
 * pointer emulation (tap = click, drag, two-finger scroll) for Aurora's own UI and clients without wl_touch, and
 * three-finger gestures. desktop.c supplies the host functions and calls the hooks below. */
#ifndef AURORA_TOUCH_H
#define AURORA_TOUCH_H
#include <stdbool.h>
#include <stdint.h>
struct wl_event_loop; struct wl_client; struct wl_resource;
struct aurora_touch_host {
    /* the surface (wl_surface resource) under desktop point x,y and the point in its coordinates; NULL for Aurora's own
     * UI (menu bar, dock, overlays), the desktop, or the lock screen */
    struct wl_resource* (*hit)(int x, int y, double* lx, double* ly);
    bool (*origin)(struct wl_resource* surface, double* x, double* y);      /* its current desktop origin */
    void (*pointer)(int x, int y, int button);   /* emulation: move the pointer there; button 1 press / 0 release / -1 none (BTN_LEFT) */
    void (*scroll)(double dx, double dy, bool stop);                       /* finger scroll at the pointer (axis source finger) */
    void (*focus)(struct wl_resource* surface);                            /* raise and focus the window of a touched surface */
    void (*screen)(int* x, int* y, int* w, int* h);                        /* the display the touchscreen covers */
    void (*activity)(void);                                                /* idle / lock-screen activity */
    void (*desktop)(int* x, int* y, int* w, int* h);                       /* the bounding box of every display (remote touch) */
};
bool aurora_touch_init(struct wl_event_loop* loop, const struct aurora_touch_host* host);
bool aurora_touch_present(void);                                           /* a touchscreen is attached */
void aurora_touch_seat(struct wl_resource* seat);                          /* a bound wl_seat: capability updates on hot-plug */
void aurora_touch_get(struct wl_client* client, struct wl_resource* seat, uint32_t id);   /* wl_seat.get_touch */
void aurora_touch_surface_gone(struct wl_resource* surface);               /* a surface was destroyed: its touch points end */
#endif
