/* Aurora touch input (desk3b): see aurora_touch.h.
 *
 * Devices: every /dev/input/eventN that is a direct-touch multitouch device (INPUT_PROP_DIRECT + ABS_MT_POSITION_X/Y;
 * evdev.h evdev_is_touchscreen), found at start and on input uevents (hot-plug, uinput devices of RemoteDesktop/EIS).
 * The Linux multitouch protocol B is decoded per device (ABS_MT_SLOT, ABS_MT_TRACKING_ID, positions; SYN_REPORT ends a
 * frame); positions are scaled from the axis range to the display the host names (the first head, as QEMU's touch
 * devices report on their console; a RemoteDesktop/EIS touch device "Aurora remote desktop touch": every display).
 * Routing, per touch sequence (from the first finger down to the last up):
 *   - client: the surface under the first finger belongs to a client with a wl_touch: every finger goes to the surface
 *     under its own down point (down/motion/up + frame per input frame), the window is raised and focused;
 *   - pointer emulation (Aurora's menu bar, dock, overlays, the lock screen, clients without wl_touch): the pointer jumps
 *     to the finger; the left button is pressed when the finger moves beyond 8 px or stays 250 ms (drag), a lift before
 *     either is a click (tap); a second finger before the press makes it a two-finger scroll (axis events, source
 *     finger, axis_stop at the end);
 *   - a third finger turns any sequence into a gesture (clients get wl_touch.cancel): when the fingers lift, a swipe of
 *     more than 120 px left/right switches the workspace, up opens Launchpad, down shows the desktop.
 * Lines "[64] AURORA TOUCH ..." for tests (tests/test_aurora_touch.py). */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server.h>
#include "aurora_touch.h"
#include "aurora_wm.h"

#define DEVICES 6
#define SLOTS 16
#define SLOP 8
#define HOLD_MS 250
#define SWIPE 120
enum { MODE_NONE, MODE_CLIENT, MODE_EMULATE, MODE_SCROLL, MODE_GESTURE };
struct point { bool active, down_now, up_now, moved; int32_t id, raw_x, raw_y; int x, y; struct wl_resource* surface; struct wl_listener gone; bool listening; uint32_t wl_id; };
struct device { int fd, number; struct wl_event_source* source; struct input_absinfo ax, ay; int slot; bool mt, dropped, whole; struct point slots[SLOTS]; char name[80]; };
static struct device devices[DEVICES];
static const struct aurora_touch_host* host;
static struct wl_event_loop* event_loop;
static struct wl_list touches = {&touches, &touches};   /* struct touch_resource (valid before aurora_touch_init) */
struct touch_resource { struct wl_list link; struct wl_resource* resource; };
static struct seat_entry { struct wl_resource* resource; struct wl_listener destroyed; bool used; } seats[64];
static int mode; static int start_x, start_y, last_cx, last_cy, gesture_x, gesture_y, fingers_max; static bool committed; static uint64_t down_ms;
static struct point* primary; static struct wl_event_source* hold_timer; static uint32_t next_wl_id = 1;

static uint32_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
static uint64_t mono_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static bool has_touch(struct wl_client* client) { struct touch_resource* t; wl_list_for_each(t, &touches, link) if (wl_resource_get_client(t->resource) == client) return true; return false; }
static int active_count(void) { int n = 0; for (int d = 0; d < DEVICES; d++) if (devices[d].fd >= 0) for (int s = 0; s < SLOTS; s++) n += devices[d].slots[s].active; return n; }
static void centroid(int* x, int* y) {
    long sx = 0, sy = 0; int n = 0;
    for (int d = 0; d < DEVICES; d++) if (devices[d].fd >= 0) for (int s = 0; s < SLOTS; s++) if (devices[d].slots[s].active) { sx += devices[d].slots[s].x; sy += devices[d].slots[s].y; n++; }
    *x = n ? (int)(sx / n) : 0; *y = n ? (int)(sy / n) : 0;
}

/* ---- wl_touch resources ---- */
static void touch_release(struct wl_client* client, struct wl_resource* resource) { (void)client; wl_resource_destroy(resource); }
static const struct wl_touch_interface touch_implementation = {touch_release};
static void touch_destroyed(struct wl_resource* resource) { struct touch_resource* t = wl_resource_get_user_data(resource); if (t) { wl_list_remove(&t->link); free(t); } }
void aurora_touch_get(struct wl_client* client, struct wl_resource* seat, uint32_t id) {
    struct touch_resource* t = calloc(1, sizeof(*t)); struct wl_resource* r = wl_resource_create(client, &wl_touch_interface, wl_resource_get_version(seat), id);
    if (!t || !r) { free(t); if (r) wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    t->resource = r; wl_list_insert(&touches, &t->link);
    wl_resource_set_implementation(r, &touch_implementation, t, touch_destroyed);
}
static void each_touch(struct wl_resource* surface, void (*send)(struct wl_resource* touch, void* data), void* data) {
    if (!surface) return; struct wl_client* client = wl_resource_get_client(surface); struct touch_resource* t;
    wl_list_for_each(t, &touches, link) if (wl_resource_get_client(t->resource) == client) send(t->resource, data);
}
struct send { struct point* p; uint32_t serial, time; double lx, ly; };
static void send_down(struct wl_resource* r, void* data) { struct send* s = data; wl_touch_send_down(r, s->serial, s->time, s->p->surface, (int32_t)s->p->wl_id, wl_fixed_from_double(s->lx), wl_fixed_from_double(s->ly)); }
static void send_motion(struct wl_resource* r, void* data) { struct send* s = data; wl_touch_send_motion(r, s->time, (int32_t)s->p->wl_id, wl_fixed_from_double(s->lx), wl_fixed_from_double(s->ly)); }
static void send_up(struct wl_resource* r, void* data) { struct send* s = data; wl_touch_send_up(r, s->serial, s->time, (int32_t)s->p->wl_id); }
static void send_frame(struct wl_resource* r, void* data) { (void)data; wl_touch_send_frame(r); }
static void send_cancel(struct wl_resource* r, void* data) { (void)data; wl_touch_send_cancel(r); }
static void point_unlisten(struct point* p) { if (p->listening) { wl_list_remove(&p->gone.link); p->listening = false; } p->surface = NULL; }
static void surface_destroyed(struct wl_listener* listener, void* data) { (void)data; struct point* p = wl_container_of(listener, p, gone); p->listening = false; wl_list_remove(&listener->link); p->surface = NULL; }
void aurora_touch_surface_gone(struct wl_resource* surface) {
    for (int d = 0; d < DEVICES; d++) for (int s = 0; s < SLOTS; s++) if (devices[d].slots[s].surface == surface) point_unlisten(&devices[d].slots[s]);
}

/* ---- seats: the touch capability follows the hardware ---- */
static void seat_destroyed(struct wl_listener* listener, void* data) { (void)data; struct seat_entry* e = wl_container_of(listener, e, destroyed); e->used = false; wl_list_remove(&listener->link); }
void aurora_touch_seat(struct wl_resource* seat) {
    for (unsigned i = 0; i < sizeof(seats) / sizeof(*seats); i++) if (!seats[i].used) {
        seats[i].used = true; seats[i].resource = seat; seats[i].destroyed.notify = seat_destroyed; wl_resource_add_destroy_listener(seat, &seats[i].destroyed); return;
    }
}
bool aurora_touch_present(void) { for (int d = 0; d < DEVICES; d++) if (devices[d].fd >= 0) return true; return false; }
static void capabilities_changed(void) {
    uint32_t caps = WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD | (aurora_touch_present() ? WL_SEAT_CAPABILITY_TOUCH : 0);
    for (unsigned i = 0; i < sizeof(seats) / sizeof(*seats); i++) if (seats[i].used) wl_seat_send_capabilities(seats[i].resource, caps);
}

/* ---- the sequence ---- */
static void cancel_clients(void) {   /* every client with live points: wl_touch.cancel (the compositor took the sequence) */
    for (int d = 0; d < DEVICES; d++) for (int s = 0; s < SLOTS; s++) {
        struct point* p = &devices[d].slots[s]; if (!p->surface) continue;
        each_touch(p->surface, send_cancel, NULL);
        for (int d2 = 0; d2 < DEVICES; d2++) for (int s2 = 0; s2 < SLOTS; s2++) if (devices[d2].slots[s2].surface && wl_resource_get_client(devices[d2].slots[s2].surface) == wl_resource_get_client(p->surface) && &devices[d2].slots[s2] != p) point_unlisten(&devices[d2].slots[s2]);
        point_unlisten(p);
    }
}
static void commit_press(void) {
    if (committed || mode != MODE_EMULATE) return;
    committed = true; host->pointer(start_x, start_y, 1);
    if (primary && (primary->x != start_x || primary->y != start_y)) host->pointer(primary->x, primary->y, -1);
    printf("[64] AURORA TOUCH PRESS x=%d y=%d\n", start_x, start_y); fflush(stdout);
}
static int hold_expired(void* data) { (void)data; if (mode == MODE_EMULATE && !committed && primary && primary->active) commit_press(); return 0; }
static void gesture_end(void) {
    int dx = last_cx - gesture_x, dy = last_cy - gesture_y; const char* what = "none";
    if (abs(dx) > SWIPE && abs(dx) > abs(dy)) {
        int workspace = aurora_host_workspace() + (dx < 0 ? 1 : -1);
        if (workspace >= 0 && workspace < AURORA_WORKSPACES) aurora_host_set_workspace(workspace);
        what = dx < 0 ? "swipe-left" : "swipe-right";
    } else if (dy < -SWIPE) { aurora_host_launchpad(); what = "swipe-up"; }
    else if (dy > SWIPE) { aurora_host_desktop_toggle(true); what = "swipe-down"; }
    printf("[64] AURORA TOUCH GESTURE %s fingers=%d dx=%d dy=%d workspace=%d\n", what, fingers_max, dx, dy, aurora_host_workspace()); fflush(stdout);
}
static void frame(void) {
    uint32_t time = now_ms(); struct wl_resource* framed[3 * SLOTS * DEVICES]; int nframed = 0;
    if (host->activity) host->activity();
    /* downs */
    for (int d = 0; d < DEVICES; d++) for (int s = 0; s < SLOTS; s++) {
        struct point* p = &devices[d].slots[s]; if (!p->down_now) continue;
        p->down_now = false; int count = active_count(); if (count > fingers_max) fingers_max = count;
        if (mode == MODE_NONE) {
            fingers_max = 1; start_x = p->x; start_y = p->y; down_ms = mono_ms(); primary = p; committed = false;
            double lx = 0, ly = 0; struct wl_resource* surface = host->hit(p->x, p->y, &lx, &ly);
            if (surface && has_touch(wl_resource_get_client(surface))) {
                mode = MODE_CLIENT; host->focus(surface);
                printf("[64] AURORA TOUCH DOWN id=%u x=%d y=%d target=client\n", p->wl_id, p->x, p->y); fflush(stdout);
            } else {
                mode = MODE_EMULATE; host->pointer(p->x, p->y, -1);
                if (!hold_timer) hold_timer = wl_event_loop_add_timer(event_loop, hold_expired, NULL);
                if (hold_timer) wl_event_source_timer_update(hold_timer, HOLD_MS);
                printf("[64] AURORA TOUCH DOWN id=%u x=%d y=%d target=pointer\n", p->wl_id, p->x, p->y); fflush(stdout);
                continue;
            }
        }
        if (count >= 3 && mode != MODE_GESTURE) {   /* the third finger: Aurora's gesture */
            if (mode == MODE_CLIENT) cancel_clients();
            if (mode == MODE_EMULATE && committed) host->pointer(primary ? primary->x : start_x, primary ? primary->y : start_y, 0);
            if (mode == MODE_SCROLL) host->scroll(0, 0, true);
            mode = MODE_GESTURE; centroid(&gesture_x, &gesture_y); last_cx = gesture_x; last_cy = gesture_y;
            printf("[64] AURORA TOUCH GESTURE begin fingers=%d\n", count); fflush(stdout);
            continue;
        }
        if (mode == MODE_EMULATE && count == 2 && !committed) { mode = MODE_SCROLL; centroid(&last_cx, &last_cy); printf("[64] AURORA TOUCH SCROLL begin\n"); fflush(stdout); continue; }
        if (mode == MODE_CLIENT) {
            double lx = 0, ly = 0; struct wl_resource* surface = host->hit(p->x, p->y, &lx, &ly);
            if (!surface || !has_touch(wl_resource_get_client(surface))) continue;   /* outside any touch client: ignored */
            p->surface = surface; p->gone.notify = surface_destroyed; wl_resource_add_destroy_listener(surface, &p->gone); p->listening = true;
            struct send m = {p, wl_display_next_serial(wl_client_get_display(wl_resource_get_client(surface))), time, lx, ly};
            each_touch(surface, send_down, &m); framed[nframed++] = surface;
        }
    }
    /* motion */
    for (int d = 0; d < DEVICES; d++) for (int s = 0; s < SLOTS; s++) {
        struct point* p = &devices[d].slots[s]; if (!p->moved) continue;
        p->moved = false; if (!p->active) continue;
        if (mode == MODE_CLIENT && p->surface) {
            double ox, oy; if (!host->origin(p->surface, &ox, &oy)) continue;
            struct send m = {p, 0, time, p->x - ox, p->y - oy}; each_touch(p->surface, send_motion, &m); framed[nframed++] = p->surface;
        } else if (mode == MODE_EMULATE && p == primary) {
            if (!committed && (abs(p->x - start_x) > SLOP || abs(p->y - start_y) > SLOP)) commit_press();
            if (committed) host->pointer(p->x, p->y, -1);
        }
    }
    if (mode == MODE_SCROLL || mode == MODE_GESTURE) {
        int cx, cy; centroid(&cx, &cy);
        if (active_count() && mode == MODE_SCROLL && (cx != last_cx || cy != last_cy)) { host->scroll((double)(last_cx - cx), (double)(last_cy - cy), false); printf("[64] AURORA TOUCH SCROLL dx=%d dy=%d\n", last_cx - cx, last_cy - cy); fflush(stdout); }
        if (active_count()) { last_cx = cx; last_cy = cy; }
    }
    /* ups */
    for (int d = 0; d < DEVICES; d++) for (int s = 0; s < SLOTS; s++) {
        struct point* p = &devices[d].slots[s]; if (!p->up_now) continue;
        p->up_now = false;
        if (mode == MODE_CLIENT && p->surface) {
            struct send m = {p, wl_display_next_serial(wl_client_get_display(wl_resource_get_client(p->surface))), time, 0, 0};
            each_touch(p->surface, send_up, &m); framed[nframed++] = p->surface; point_unlisten(p);
            printf("[64] AURORA TOUCH UP id=%u target=client\n", p->wl_id); fflush(stdout);
        } else if (mode == MODE_EMULATE && p == primary) {
            if (!committed) { host->pointer(start_x, start_y, 1); host->pointer(start_x, start_y, 0); printf("[64] AURORA TOUCH TAP x=%d y=%d\n", start_x, start_y); }
            else { host->pointer(p->x, p->y, 0); printf("[64] AURORA TOUCH RELEASE x=%d y=%d\n", p->x, p->y); }
            fflush(stdout); committed = true; primary = NULL;
        }
    }
    for (int i = 0; i < nframed; i++) {   /* one frame per client that got events */
        bool seen = false; for (int k = 0; k < i; k++) if (wl_resource_get_client(framed[k]) == wl_resource_get_client(framed[i])) seen = true;
        if (!seen) each_touch(framed[i], send_frame, NULL);
    }
    if (!active_count() && mode != MODE_NONE) {
        if (mode == MODE_SCROLL) { host->scroll(0, 0, true); printf("[64] AURORA TOUCH SCROLL end\n"); fflush(stdout); }
        if (mode == MODE_GESTURE) gesture_end();
        mode = MODE_NONE; primary = NULL; committed = false;
        if (hold_timer) wl_event_source_timer_update(hold_timer, 0);
    }
}

/* ---- devices ---- */
static int scale(int32_t raw, const struct input_absinfo* a, int origin, int length) {
    int64_t span = (int64_t)a->maximum - a->minimum; if (span <= 0 || length <= 0) return origin;
    int64_t v = ((int64_t)raw - a->minimum) * (length - 1) / span; if (v < 0) v = 0; if (v >= length) v = length - 1;
    return origin + (int)v;
}
static void place(struct device* dev, struct point* p) {
    int x, y, w, h; if (dev->whole && host->desktop) host->desktop(&x, &y, &w, &h); else host->screen(&x, &y, &w, &h);
    p->x = scale(p->raw_x, &dev->ax, x, w); p->y = scale(p->raw_y, &dev->ay, y, h);
}
static void close_device(struct device* dev) {
    for (int s = 0; s < SLOTS; s++) { struct point* p = &dev->slots[s]; if (p->active) { p->active = false; p->up_now = true; } }
    frame();
    if (dev->source) wl_event_source_remove(dev->source);
    close(dev->fd); printf("[64] AURORA TOUCH device event%d gone\n", dev->number); fflush(stdout);
    memset(dev, 0, sizeof(*dev)); dev->fd = -1;
    capabilities_changed();
}
static int readable(int fd, uint32_t mask, void* data) {
    struct device* dev = data; (void)mask; struct input_event events[64]; ssize_t n = 0;
    for (int round = 0; round < 32 && (n = read(fd, events, sizeof(events))) > 0; round++) {   /* a program (uinput) can write as fast as this reads: the event loop calls again */
        for (ssize_t i = 0; i < n / (ssize_t)sizeof(*events); i++) {
            const struct input_event* e = &events[i];
            if (e->type == EV_SYN && e->code == SYN_DROPPED) { dev->dropped = true; continue; }
            if (dev->dropped) { if (e->type == EV_SYN && e->code == SYN_REPORT) dev->dropped = false; continue; }   /* resync at the next report */
            if (e->type == EV_ABS) {
                if (e->code == ABS_MT_SLOT) { dev->slot = e->value >= 0 && e->value < SLOTS ? e->value : -1; continue; }
                struct point* p = dev->mt ? (dev->slot >= 0 ? &dev->slots[dev->slot] : NULL) : &dev->slots[0];
                if (!p) continue;
                if (e->code == ABS_MT_TRACKING_ID) {
                    if (e->value < 0) { if (p->active) { p->active = false; p->up_now = true; } }
                    else if (!p->active) { p->active = true; p->down_now = true; p->id = e->value; p->wl_id = next_wl_id++; if (!next_wl_id) next_wl_id = 1; }
                } else if (e->code == (dev->mt ? ABS_MT_POSITION_X : ABS_X)) { p->raw_x = e->value; place(dev, p); p->moved = true; }
                else if (e->code == (dev->mt ? ABS_MT_POSITION_Y : ABS_Y)) { p->raw_y = e->value; place(dev, p); p->moved = true; }
            } else if (e->type == EV_KEY && e->code == BTN_TOUCH && !dev->mt) {   /* single-touch devices */
                struct point* p = &dev->slots[0];
                if (e->value && !p->active) { p->active = true; p->down_now = true; p->wl_id = next_wl_id++; }
                else if (!e->value && p->active) { p->active = false; p->up_now = true; }
            } else if (e->type == EV_SYN && e->code == SYN_REPORT) frame();
        }
    }
    if (n < 0 && errno != EAGAIN && errno != EINTR) close_device(dev);
    return 0;
}
static bool test_bit(const uint8_t* bits, unsigned bit) { return (bits[bit / 8] >> (bit % 8)) & 1; }
static void try_open(int number) {
    for (int d = 0; d < DEVICES; d++) if (devices[d].fd >= 0 && devices[d].number == number) return;
    char path[64]; snprintf(path, sizeof(path), "/dev/input/event%d", number);
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC); if (fd < 0) return;
    uint8_t props[8] = {0}, abs_bits[(ABS_MAX + 8) / 8] = {0}, keys[(KEY_MAX + 8) / 8] = {0};
    bool direct = ioctl(fd, EVIOCGPROP(sizeof(props)), props) >= 0 && test_bit(props, INPUT_PROP_DIRECT);
    bool absolute = ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0; ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys);
    bool mt = absolute && test_bit(abs_bits, ABS_MT_POSITION_X) && test_bit(abs_bits, ABS_MT_POSITION_Y);
    bool single = absolute && test_bit(abs_bits, ABS_X) && test_bit(abs_bits, ABS_Y) && test_bit(keys, BTN_TOUCH);
    if (!direct || (!mt && !single)) { close(fd); return; }
    struct device* dev = NULL; for (int d = 0; d < DEVICES && !dev; d++) if (devices[d].fd < 0) dev = &devices[d];
    if (!dev) { close(fd); return; }
    memset(dev, 0, sizeof(*dev)); dev->fd = fd; dev->number = number; dev->mt = mt; dev->slot = 0;
    ioctl(fd, EVIOCGABS(mt ? ABS_MT_POSITION_X : ABS_X), &dev->ax); ioctl(fd, EVIOCGABS(mt ? ABS_MT_POSITION_Y : ABS_Y), &dev->ay);
    if (mt) { struct input_absinfo slot; if (!ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slot)) dev->slot = slot.value >= 0 && slot.value < SLOTS ? slot.value : -1; }
    ioctl(fd, EVIOCGNAME(sizeof(dev->name) - 1), dev->name);
    dev->whole = !strncmp(dev->name, "Aurora remote desktop", 21);   /* RemoteDesktop/EIS touch: over the whole desktop (nexus_screencast.c) */
    int clock = CLOCK_MONOTONIC; ioctl(fd, EVIOCSCLOCKID, &clock);
    dev->source = wl_event_loop_add_fd(event_loop, fd, WL_EVENT_READABLE, readable, dev);
    if (!dev->source) { close(fd); memset(dev, 0, sizeof(*dev)); dev->fd = -1; return; }
    printf("[64] AURORA TOUCH device event%d \"%s\" %s x=%d..%d y=%d..%d\n", number, dev->name, mt ? "multitouch" : "single-touch", dev->ax.minimum, dev->ax.maximum, dev->ay.minimum, dev->ay.maximum); fflush(stdout);
    capabilities_changed();
}
static void scan(void) {
    DIR* d = opendir("/dev/input"); if (!d) return; struct dirent* e;
    while ((e = readdir(d))) { int n; char tail; if (sscanf(e->d_name, "event%d%c", &n, &tail) == 1 && n >= 2) try_open(n); }
    closedir(d);
}
static int uevent_readable(int fd, uint32_t mask, void* data) {
    (void)mask; (void)data; bool rescan = false;
    for (int i = 0; i < 16; i++) {
        char buffer[4096]; struct sockaddr_nl from; socklen_t length = sizeof(from);
        ssize_t n = recvfrom(fd, buffer, sizeof(buffer) - 1, MSG_DONTWAIT, (struct sockaddr*)&from, &length);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (length != sizeof(from) || from.nl_pid != 0) continue;
        buffer[n] = 0; if (strncmp(buffer, "add@", 4)) continue;
        for (size_t at = strlen(buffer) + 1; at < (size_t)n; at += strlen(buffer + at) + 1) if (!strcmp(buffer + at, "SUBSYSTEM=input")) rescan = true;
    }
    if (rescan) scan();
    return 0;
}
bool aurora_touch_init(struct wl_event_loop* loop, const struct aurora_touch_host* h) {
    host = h; event_loop = loop;
    for (int d = 0; d < DEVICES; d++) devices[d].fd = -1;
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = 1};
    if (fd >= 0 && (bind(fd, (struct sockaddr*)&address, sizeof(address)) || !wl_event_loop_add_fd(loop, fd, WL_EVENT_READABLE, uevent_readable, NULL))) { close(fd); fd = -1; }
    scan();
    printf("[64] AURORA TOUCH ready devices=%d hotplug=%d\n", aurora_touch_present() ? 1 : 0, fd >= 0); fflush(stdout);
    return true;
}
