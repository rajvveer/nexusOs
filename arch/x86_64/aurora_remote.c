/* Aurora remote-control indicator (desk3b): see aurora_remote.h. Devices are found at start and on input uevents; a
 * device that goes (its session ended) reads ENODEV and is dropped. Lines "[64] AURORA REMOTE CONTROL ..." for tests. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-server.h>
#include "aurora_remote.h"
#include "aurora_control.h"
#include "aurora_screencopy.h"
#include "aurora_power.h"
#include "../../kernel/macui.h"
#include "../../kernel/menubar.h"

#define REMOTES 8
#define PREFIX "Aurora remote desktop"
static struct remote { int fd, number; struct wl_event_source* source; } remotes[REMOTES];
static struct wl_event_loop* event_loop;
static bool shown;

static int count(void) { int n = 0; for (int i = 0; i < REMOTES; i++) n += remotes[i].fd >= 0; return n; }
static void update(void) {
    bool on = count() > 0;
    if (on == shown) return;
    shown = on; printf("[64] AURORA REMOTE CONTROL %s devices=%d\n", on ? "on" : "off", count()); fflush(stdout);
    aurora_shell_redraw(false);
}
static void drop(struct remote* r) {
    if (r->source) wl_event_source_remove(r->source);
    if (r->fd >= 0) close(r->fd);
    r->fd = -1; r->source = NULL; r->number = -1;
}
static int readable(int fd, uint32_t mask, void* data) {
    struct remote* r = data; struct input_event e[32]; ssize_t n = 0;
    for (int round = 0; round < 32 && (n = read(fd, e, sizeof(e))) > 0; round++) {}   /* its events reach the desktop through the console nodes anyway */
    if ((n < 0 && errno != EAGAIN && errno != EINTR) || (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) { drop(r); update(); }
    return 0;
}
static void try_open(int number) {
    for (int i = 0; i < REMOTES; i++) if (remotes[i].fd >= 0 && remotes[i].number == number) return;
    char path[48]; snprintf(path, sizeof(path), "/dev/input/event%d", number);
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC); if (fd < 0) return;
    char name[96] = ""; if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0 || strncmp(name, PREFIX, strlen(PREFIX))) { close(fd); return; }
    struct remote* r = NULL; for (int i = 0; i < REMOTES && !r; i++) if (remotes[i].fd < 0) r = &remotes[i];
    if (!r) { close(fd); return; }
    r->fd = fd; r->number = number; r->source = wl_event_loop_add_fd(event_loop, fd, WL_EVENT_READABLE, readable, r);
    if (!r->source) { drop(r); return; }
    printf("[64] AURORA REMOTE CONTROL device event%d \"%s\"\n", number, name); fflush(stdout);
}
static void scan(void) {
    for (int i = 0; i < REMOTES; i++) if (remotes[i].fd >= 0) { char name[8]; if (ioctl(remotes[i].fd, EVIOCGNAME(sizeof(name)), name) < 0) drop(&remotes[i]); }
    DIR* d = opendir("/dev/input"); struct dirent* e;
    while (d && (e = readdir(d))) { int n; char tail; if (sscanf(e->d_name, "event%d%c", &n, &tail) == 1 && n >= 2) try_open(n); }
    if (d) closedir(d);
    update();
}
static int uevent_readable(int fd, uint32_t mask, void* data) {
    (void)mask; (void)data; bool rescan = false;
    for (int i = 0; i < 16; i++) {
        char buffer[4096]; struct sockaddr_nl from; socklen_t length = sizeof(from);
        ssize_t n = recvfrom(fd, buffer, sizeof(buffer) - 1, MSG_DONTWAIT, (struct sockaddr*)&from, &length);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (length != sizeof(from) || from.nl_pid != 0) continue;
        buffer[n] = 0;
        for (size_t at = strlen(buffer) + 1; at < (size_t)n; at += strlen(buffer + at) + 1) if (!strcmp(buffer + at, "SUBSYSTEM=input")) rescan = true;
    }
    if (rescan) scan();
    return 0;
}
void aurora_remote_stop_all(void) {
    int n = 0;
    for (int i = 0; i < REMOTES; i++) if (remotes[i].fd >= 0) {
        struct input_event e[2]; memset(e, 0, sizeof(e));
        e[0].type = EV_LED; e[0].code = LED_MISC; e[0].value = 1; e[1].type = EV_SYN; e[1].code = SYN_REPORT;
        if (write(remotes[i].fd, e, sizeof(e)) == (ssize_t)sizeof(e)) n++;
    }
    printf("[64] AURORA REMOTE CONTROL STOPPED BY USER devices=%d\n", n); fflush(stdout);
}
bool aurora_remote_active(void) { return shown; }
/* the item: an orange rounded square with a pointer arrow */
static int width(void) { return shown ? 30 : 0; }
static void draw(int x, int cy) {
    if (!shown) return;
    static int logged_x = -1, logged_cy = -1;   /* where it is (tests click it) */
    if (x != logged_x || cy != logged_cy) { logged_x = x; logged_cy = cy; printf("[64] AURORA REMOTE CONTROL indicator x=%d cy=%d\n", x, cy); fflush(stdout); }
    ui_rrect(x + 3, cy - 9, 24, 18, 5, 0xFF9F0A, 255);
    for (int row = 0; row < 11; row++) ui_blend_rect(x + 10, cy - 6 + row, row < 8 ? row / 2 + 1 : 2, 1, 0xFFFFFF, 255);   /* the arrow head */
    ui_blend_rect(x + 13, cy + 1, 2, 5, 0xFFFFFF, 255);
}
static bool control_input(const char* args, const char* body, struct aurora_control_reply* reply, char* error, size_t size) {
    (void)args; (void)body; (void)reply;
    if (aurora_control_peer_uid() != getuid() || aurora_control_peer_program() != AURORA_PROGRAM_PORTAL) { snprintf(error, size, "only for the desktop portal"); return false; }
    int to = aurora_control_peer_fd(); if (to < 0) { snprintf(error, size, "remote-input needs a socket (SCM_RIGHTS)"); return false; }
    int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC); bool ok = false;
    if (fd < 0) snprintf(error, size, "/dev/uinput: %s", strerror(errno));
    else {
        char byte = 0, control[CMSG_SPACE(sizeof(int))]; memset(control, 0, sizeof(control)); struct iovec iov = {&byte, 1};
        struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
        struct cmsghdr* c = CMSG_FIRSTHDR(&m); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(c), &fd, sizeof(int));
        ok = sendmsg(to, &m, MSG_NOSIGNAL | MSG_DONTWAIT) == 1; if (!ok) snprintf(error, size, "sendmsg: %s", strerror(errno));
        close(fd);
    }
    close(to); if (ok) { printf("[64] AURORA REMOTE CONTROL input for the portal pid=%ld\n", (long)aurora_control_peer_pid()); fflush(stdout); }
    return ok;
}
bool aurora_remote_init(struct wl_event_loop* loop) {
    event_loop = loop; aurora_control_register("remote-input", false, control_input);
    for (int i = 0; i < REMOTES; i++) { remotes[i].fd = -1; remotes[i].number = -1; }
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = 1};
    if (fd >= 0 && (bind(fd, (struct sockaddr*)&address, sizeof(address)) || !wl_event_loop_add_fd(loop, fd, WL_EVENT_READABLE, uevent_readable, NULL))) { close(fd); fd = -1; }
    static const menubar_status_t item = {width, draw, UI_ACT_REMOTE_STOP};
    menubar_status_add(&item);
    scan();
    return fd >= 0;
}
