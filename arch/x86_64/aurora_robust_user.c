/* A Wayland client that does what no program should (tests/test_aurora_robust.py): requests on objects whose surface is
 * gone, sizes, counts and depths without measure, a picture that shrinks or whose file never answers, a screenshot into a
 * pipe. Aurora is pid 1, so it may end such a connection but must live on and keep answering the others.
 *
 * Every case runs in a child process with a connection of its own. It prints what that connection came to
 *     [64] ROBUST CASE <name> pid=<pid> alive | refused errno=<errno> [<interface> <code>]
 * and then this process, whose own connection did nothing wrong, asks Aurora for an answer:
 *     [64] ROBUST ANSWER <name> ms=<ms>
 * The end is "[64] ROBUST PASSED <cases>" or a line with "ROBUST FAIL". */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/fuse.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

#define CHECK(x) do { if (!(x)) { printf("[64] ROBUST FAIL line=%d errno=%d\n", __LINE__, errno); fflush(stdout); _exit(99); } } while (0)
#define PATIENCE_MS 20000   /* for a case; the other connection has to get its answer in a quarter of it */

struct connection {
    struct wl_display* display; struct wl_compositor* compositor; struct wl_subcompositor* subcompositor; struct wl_shm* shm;
    struct xdg_wm_base* shell; struct wl_data_device_manager* data;
};
struct window { struct wl_surface* surface; struct xdg_surface* xdg; struct xdg_toplevel* top; struct xdg_popup* popup; bool configured; };

static int elapsed(const struct timespec* since) {
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    return (int)((now.tv_sec - since->tv_sec) * 1000 + (now.tv_nsec - since->tv_nsec) / 1000000);
}
static void answered(void* data, struct wl_callback* callback, uint32_t serial) { (void)callback; (void)serial; *(bool*)data = true; }
static const struct wl_callback_listener answer_listener = {answered};
/* Milliseconds until Aurora had worked off everything sent so far; -1: the connection ended (wl_display_get_error) or there was no answer. */
static int answer(struct wl_display* display, int patience) {
    static bool done; struct timespec start; clock_gettime(CLOCK_MONOTONIC, &start); done = false;
    struct wl_callback* callback = wl_display_sync(display); if (!callback) return -1;
    wl_callback_add_listener(callback, &answer_listener, &done);
    while (!done) {
        if (wl_display_prepare_read(display)) { if (wl_display_dispatch_pending(display) < 0) return -1; continue; }
        bool full = wl_display_flush(display) < 0 && errno == EAGAIN;   /* another error shows when the reason is read below */
        struct pollfd p = {wl_display_get_fd(display), full ? POLLIN | POLLOUT : POLLIN, 0}; int left = patience - elapsed(&start);
        if (left <= 0 || poll(&p, 1, left) <= 0) { wl_display_cancel_read(display); return -1; }
        if (wl_display_read_events(display) < 0 || wl_display_dispatch_pending(display) < 0) return -1;
    }
    wl_callback_destroy(callback); return elapsed(&start);
}
static bool more(struct connection* c) { return answer(c->display, PATIENCE_MS) >= 0; }   /* false: Aurora has had enough of this client */

static void ping(void* data, struct xdg_wm_base* shell, uint32_t serial) { (void)data; xdg_wm_base_pong(shell, serial); }
static const struct xdg_wm_base_listener shell_listener = {ping};
static void global(void* data, struct wl_registry* registry, uint32_t id, const char* name, uint32_t version) {
    struct connection* c = data; (void)version;
    if (!strcmp(name, "wl_compositor")) c->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 4);
    if (!strcmp(name, "wl_subcompositor")) c->subcompositor = wl_registry_bind(registry, id, &wl_subcompositor_interface, 1);
    if (!strcmp(name, "wl_shm")) c->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    if (!strcmp(name, "xdg_wm_base")) { c->shell = wl_registry_bind(registry, id, &xdg_wm_base_interface, 3); xdg_wm_base_add_listener(c->shell, &shell_listener, NULL); }
    if (!strcmp(name, "wl_data_device_manager")) c->data = wl_registry_bind(registry, id, &wl_data_device_manager_interface, 3);
}
static void global_remove(void* data, struct wl_registry* registry, uint32_t id) { (void)data; (void)registry; (void)id; }
static const struct wl_registry_listener registry_listener = {global, global_remove};
static void open_connection(struct connection* c) {
    memset(c, 0, sizeof(*c)); c->display = wl_display_connect(NULL); CHECK(c->display);
    wl_registry_add_listener(wl_display_get_registry(c->display), &registry_listener, c); CHECK(more(c));
    CHECK(c->compositor && c->subcompositor && c->shm && c->shell && c->data);
}

static void configured(void* data, struct xdg_surface* xdg, uint32_t serial) { xdg_surface_ack_configure(xdg, serial); ((struct window*)data)->configured = true; }
static const struct xdg_surface_listener xdg_listener = {configured};
static void top_configure(void* d, struct xdg_toplevel* t, int32_t w, int32_t h, struct wl_array* states) { (void)d; (void)t; (void)w; (void)h; (void)states; }
static void top_close(void* d, struct xdg_toplevel* t) { (void)d; (void)t; }
static const struct xdg_toplevel_listener top_listener = {.configure = top_configure, .close = top_close};
static void popup_configure(void* d, struct xdg_popup* p, int32_t x, int32_t y, int32_t w, int32_t h) { (void)d; (void)p; (void)x; (void)y; (void)w; (void)h; }
static void popup_done(void* d, struct xdg_popup* p) { (void)d; (void)p; }
static void popup_repositioned(void* d, struct xdg_popup* p, uint32_t token) { (void)d; (void)p; (void)token; }
static const struct xdg_popup_listener popup_listener = {.configure = popup_configure, .popup_done = popup_done, .repositioned = popup_repositioned};

static int memory(size_t size) { int fd = memfd_create("robust", MFD_CLOEXEC); CHECK(fd >= 0 && !ftruncate(fd, (off_t)size)); return fd; }
static struct wl_buffer* picture(struct connection* c, int fd, int width, int height) {
    struct wl_shm_pool* pool = wl_shm_create_pool(c->shm, fd, width * 4 * height);
    struct wl_buffer* buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool); return buffer;
}
static void show(struct wl_surface* surface, struct wl_buffer* buffer, int width, int height) {
    wl_surface_attach(surface, buffer, 0, 0); wl_surface_damage_buffer(surface, 0, 0, width, height); wl_surface_commit(surface);
}
static void present(struct connection* c, struct window* w, int width, int height) {   /* the first picture, once configured */
    wl_surface_commit(w->surface);
    while (!w->configured) CHECK(more(c));
    int fd = memory((size_t)width * 4 * (size_t)height); show(w->surface, picture(c, fd, width, height), width, height); close(fd); CHECK(more(c));
}
static void open_top(struct connection* c, struct window* w, int width, int height) {
    memset(w, 0, sizeof(*w)); w->surface = wl_compositor_create_surface(c->compositor); w->xdg = xdg_wm_base_get_xdg_surface(c->shell, w->surface);
    xdg_surface_add_listener(w->xdg, &xdg_listener, w); w->top = xdg_surface_get_toplevel(w->xdg); xdg_toplevel_add_listener(w->top, &top_listener, w);
    xdg_toplevel_set_title(w->top, "Robust\n[64] a title of two lines"); present(c, w, width, height);
}
static struct xdg_positioner* place(struct connection* c) {
    struct xdg_positioner* p = xdg_wm_base_create_positioner(c->shell); xdg_positioner_set_size(p, 80, 60); xdg_positioner_set_anchor_rect(p, 20, 20, 10, 10);
    xdg_positioner_set_anchor(p, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT); xdg_positioner_set_gravity(p, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT); xdg_positioner_set_reactive(p); return p;
}
static void open_popup(struct connection* c, struct window* w, struct window* parent, struct xdg_positioner* p) {
    memset(w, 0, sizeof(*w)); w->surface = wl_compositor_create_surface(c->compositor); w->xdg = xdg_wm_base_get_xdg_surface(c->shell, w->surface);
    xdg_surface_add_listener(w->xdg, &xdg_listener, w); w->popup = xdg_surface_get_popup(w->xdg, parent->xdg, p); xdg_popup_add_listener(w->popup, &popup_listener, w);
    present(c, w, 80, 60);
}

/* ---- the cases ---- */
static void popup_gone(struct connection* c) {   /* the pictures of two popups go before the popups */
    struct window top, menu, nested; struct xdg_positioner* p = place(c); open_top(c, &top, 400, 300); open_popup(c, &menu, &top, p); open_popup(c, &nested, &menu, p);
    wl_surface_destroy(nested.surface); wl_surface_destroy(menu.surface);
    xdg_surface_set_window_geometry(top.xdg, 10, 10, 300, 200); wl_surface_commit(top.surface);
    xdg_popup_reposition(nested.popup, p, 1); xdg_popup_reposition(menu.popup, p, 2);
}
static void popup_parent_gone(struct connection* c) {   /* and the window before its popup */
    struct window top, menu, late; struct xdg_positioner* p = place(c); open_top(c, &top, 400, 300); open_popup(c, &menu, &top, p);
    wl_surface_destroy(top.surface); xdg_popup_reposition(menu.popup, p, 1); wl_surface_commit(menu.surface); if (!more(c)) return;
    late.surface = wl_compositor_create_surface(c->compositor); late.xdg = xdg_wm_base_get_xdg_surface(c->shell, late.surface);
    late.popup = xdg_surface_get_popup(late.xdg, top.xdg, p); wl_surface_commit(late.surface);
}
static void buffer_side(struct connection* c) {   /* 20000 pixels wide */
    struct window top; open_top(c, &top, 200, 100); int fd = memory(20000 * 4 * 64); show(top.surface, picture(c, fd, 20000, 64), 20000, 64); close(fd);
}
static bool add_rectangles(struct connection* c, struct wl_region* region, int count) {
    for (int i = 0; i < count; i++) { wl_region_add(region, i % 500, i / 500, 1, 1); if (i % 1000 == 999 && !more(c)) return false; }
    return true;
}
static void region_long(struct connection* c) {   /* one region, a hundred thousand rectangles */
    struct window top; open_top(c, &top, 200, 100); struct wl_region* region = wl_compositor_create_region(c->compositor);
    if (!add_rectangles(c, region, 100000)) return;
    wl_surface_set_input_region(top.surface, region); wl_surface_set_opaque_region(top.surface, region); wl_surface_commit(top.surface);
}
static void regions_many(struct connection* c) { for (int i = 0; i < 1000; i++) if (!add_rectangles(c, wl_compositor_create_region(c->compositor), 1000)) return; }
static void subsurfaces_deep(struct connection* c) {
    struct wl_surface* parent = wl_compositor_create_surface(c->compositor);
    for (int i = 0; i < 5000; i++) {
        struct wl_surface* child = wl_compositor_create_surface(c->compositor); wl_subcompositor_get_subsurface(c->subcompositor, child, parent); parent = child;
        if (i % 100 == 99 && !more(c)) return;
    }
}
static void objects_many(struct connection* c) { for (int i = 1; i < 100000; i++) { wl_compositor_create_region(c->compositor); if (!(i % 500) && !more(c)) return; } }
static void surfaces_many(struct connection* c) { for (int i = 1; i < 8000; i++) { wl_compositor_create_surface(c->compositor); if (!(i % 500) && !more(c)) return; } }
static void pool_short(struct connection* c) {   /* the memory of a picture is taken away before Aurora looks at it */
    struct window top; open_top(c, &top, 256, 256); int fd = memory(256 * 256 * 4); struct wl_buffer* buffer = picture(c, fd, 256, 256);
    CHECK(more(c) && !ftruncate(fd, 4096)); show(top.surface, buffer, 256, 256); close(fd);
}
static void types_many(struct connection* c) {
    struct wl_data_source* source = wl_data_device_manager_create_data_source(c->data); char type[4000];
    for (int i = 0; i < 5000; i++) { memset(type, 'x', sizeof(type) - 1); type[sizeof(type) - 1] = 0; snprintf(type, sizeof(type), "text/x-%d", i); type[strlen(type)] = '-'; wl_data_source_offer(source, type); if (i % 100 == 99 && !more(c)) return; }
}
static void pictures_many(struct connection* c) {   /* 64 MB each */
    int fd = memory(4096ULL * 4096 * 4); struct wl_buffer* buffer = picture(c, fd, 4096, 4096); close(fd);
    for (int i = 0; i < 100; i++) { show(wl_compositor_create_surface(c->compositor), buffer, 4096, 4096); if (!more(c)) return; }
}

/* A file system with one file whose content never comes. From the first read on its daemon answers pid 1 nothing at all (this
 * process still gets its answers: it closes its own descriptors of that file). */
static void fuse_reply(int fd, uint64_t unique, int error, void* data, size_t size) {
    struct fuse_out_header head = {.len = (uint32_t)(sizeof(head) + size), .error = error, .unique = unique};
    struct iovec parts[2] = {{&head, sizeof(head)}, {data, size}}; if (writev(fd, parts, size ? 2 : 1) < 0) perror("robust: /dev/fuse");
}
static void fuse_attributes(struct fuse_attr* a, uint64_t node) {
    a->ino = node; a->mode = node == 1 ? S_IFDIR | 0700 : S_IFREG | 0600; a->nlink = node == 1 ? 2 : 1; a->size = node == 1 ? 0 : 1 << 20; a->blocks = a->size / 512; a->blksize = 4096;
    a->uid = getuid(); a->gid = getgid();
}
static void fuse_daemon(int fd) {
    static _Alignas(8) char in[1 << 20]; bool silent = false;
    for (;;) {
        ssize_t n = read(fd, in, sizeof(in));
        if (n < 0 && (errno == EINTR || errno == ENOENT)) continue;
        if (n < (ssize_t)sizeof(struct fuse_in_header)) _exit(0);
        struct fuse_in_header* h = (void*)in; const char* name = in + sizeof(*h);
        if (h->opcode == FUSE_READ && !silent) { silent = true; printf("[64] ROBUST FUSE read by pid=%u: no answer\n", h->pid); fflush(stdout); }
        if (h->opcode == FUSE_READ || (silent && h->pid == 1) || h->opcode == FUSE_FORGET || h->opcode == FUSE_BATCH_FORGET || h->opcode == FUSE_INTERRUPT) continue;
        if (h->opcode == FUSE_INIT) { struct fuse_init_out out = {.major = 7, .minor = 31, .max_write = 65536}; fuse_reply(fd, h->unique, 0, &out, sizeof(out)); }
        else if (h->opcode == FUSE_LOOKUP && !strcmp(name, "pool")) { struct fuse_entry_out out = {.nodeid = 2, .entry_valid = 3600, .attr_valid = 3600}; fuse_attributes(&out.attr, 2); fuse_reply(fd, h->unique, 0, &out, sizeof(out)); }
        else if (h->opcode == FUSE_LOOKUP) fuse_reply(fd, h->unique, -ENOENT, NULL, 0);
        else if (h->opcode == FUSE_GETATTR) { struct fuse_attr_out out = {.attr_valid = 3600}; fuse_attributes(&out.attr, h->nodeid); fuse_reply(fd, h->unique, 0, &out, sizeof(out)); }
        else if (h->opcode == FUSE_OPEN) { struct fuse_open_out out = {.fh = 1}; fuse_reply(fd, h->unique, 0, &out, sizeof(out)); }
        else fuse_reply(fd, h->unique, h->opcode == FUSE_FLUSH || h->opcode == FUSE_RELEASE || h->opcode == FUSE_ACCESS ? 0 : -ENOSYS, NULL, 0);
    }
}
static pid_t daemon_pid; static char fuse_point[] = "/tmp/robust-fuse-XXXXXX";
static void fuse_pool(struct connection* c) {
    struct window top; open_top(c, &top, 256, 256);
    int device = open("/dev/fuse", O_RDWR | O_CLOEXEC); char options[128]; CHECK(device >= 0 && mkdtemp(fuse_point));
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=%u,group_id=%u", device, getuid(), getgid());
    CHECK(!mount("robust", fuse_point, "fuse", MS_NOSUID | MS_NODEV, options));
    daemon_pid = fork(); CHECK(daemon_pid >= 0); if (!daemon_pid) fuse_daemon(device);
    close(device); char path[64]; snprintf(path, sizeof(path), "%s/pool", fuse_point);
    int fd = open(path, O_RDWR | O_CLOEXEC); CHECK(fd >= 0); show(top.surface, picture(c, fd, 256, 256), 256, 256);
    wl_display_flush(c->display);   /* fd stays open: closing it asks the daemon, too */
}

/* "frame": a picture of the screen, into a descriptor of the asker. Aurora must not write into one that can make it wait. */
static void control(int fd, const char* command, char* reply, size_t size) {
    const char* runtime = getenv("XDG_RUNTIME_DIR"); struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s/aurora-control", runtime ? runtime : "/run/user/1000");
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); CHECK(s >= 0 && !connect(s, (struct sockaddr*)&address, sizeof(address)));
    char space[CMSG_SPACE(sizeof(int))] = {0}; struct iovec part = {(void*)command, strlen(command)};
    struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = space, .msg_controllen = sizeof(space)};
    struct cmsghdr* header = CMSG_FIRSTHDR(&message); header->cmsg_level = SOL_SOCKET; header->cmsg_type = SCM_RIGHTS; header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &fd, sizeof(int)); CHECK(sendmsg(s, &message, MSG_NOSIGNAL) == (ssize_t)part.iov_len);
    size_t used = 0; reply[0] = 0;
    while (used + 1 < size && !strstr(reply, "OK") && !strstr(reply, "ERROR")) {
        struct pollfd p = {s, POLLIN, 0}; if (poll(&p, 1, PATIENCE_MS) <= 0) break;
        ssize_t n = read(s, reply + used, size - 1 - used); if (n <= 0) break;
        used += (size_t)n; reply[used] = 0;
    }
    close(s);
}
static void screenshots(struct connection* c) {
    (void)c; char reply[1024], head[10] = ""; int p[2]; CHECK(!pipe2(p, O_CLOEXEC));
    control(p[1], "frame\n", reply, sizeof(reply)); printf("[64] ROBUST FRAME pipe: %.*s\n", (int)strcspn(reply, "\n"), reply); fflush(stdout); CHECK(strstr(reply, "ERROR"));
    int s[2]; CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s)); control(s[1], "screenshot\n", reply, sizeof(reply)); CHECK(strstr(reply, "ERROR"));
    int fd = memfd_create("frame", MFD_CLOEXEC); control(fd, "frame\n", reply, sizeof(reply)); CHECK(strstr(reply, "OK"));
    CHECK(pread(fd, head, 9, 0) == 9 && !strcmp(head, "NXFRAME 1")); printf("[64] ROBUST FRAME memfd: OK\n"); fflush(stdout);
}

enum wanted { EITHER, ALIVE, REFUSED };
static const struct { const char* name; void (*run)(struct connection* c); enum wanted wanted; } cases[] = {
    {"popup-gone", popup_gone, EITHER}, {"popup-parent-gone", popup_parent_gone, EITHER}, {"buffer-side", buffer_side, REFUSED},
    {"region-long", region_long, ALIVE}, {"regions-many", regions_many, REFUSED}, {"subsurfaces-deep", subsurfaces_deep, REFUSED},
    {"objects-many", objects_many, REFUSED}, {"surfaces-many", surfaces_many, REFUSED}, {"pool-short", pool_short, REFUSED},
    {"types-many", types_many, ALIVE}, {"pictures-many", pictures_many, REFUSED}, {"screenshots", screenshots, ALIVE}, {"fuse-pool", fuse_pool, REFUSED},
};
static int run(unsigned which) {   /* in the child: 0 as wanted */
    struct connection c; open_connection(&c); cases[which].run(&c); struct timespec start; clock_gettime(CLOCK_MONOTONIC, &start);
    int error = wl_display_get_error(c.display); bool alive = !error && answer(c.display, PATIENCE_MS) >= 0, silent = !alive && !(error = wl_display_get_error(c.display));
    if (alive) printf("[64] ROBUST CASE %s pid=%d alive\n", cases[which].name, getpid());
    else if (silent) printf("[64] ROBUST FAIL %s: no answer\n", cases[which].name);
    else {
        const struct wl_interface* interface = NULL; uint32_t id = 0, code = error == EPROTO ? wl_display_get_protocol_error(c.display, &interface, &id) : 0;
        printf("[64] ROBUST CASE %s pid=%d refused errno=%d %s %u after=%d\n", cases[which].name, getpid(), error, interface ? interface->name : "-", code, elapsed(&start));
    }
    fflush(stdout);
    if (daemon_pid) { kill(daemon_pid, SIGKILL); waitpid(daemon_pid, NULL, 0); if (umount2(fuse_point, MNT_DETACH)) perror("robust: umount"); rmdir(fuse_point); }
    return silent || (cases[which].wanted == ALIVE && !alive) || (cases[which].wanted == REFUSED && alive);
}
int main(void) {
    struct connection c; open_connection(&c); unsigned count = sizeof(cases) / sizeof(*cases);
    /* Aurora ignores SIGPIPE and has room for many descriptors; what it starts has neither. */
    printf("[64] ROBUST START sigpipe=%s\n", signal(SIGPIPE, SIG_DFL) == SIG_DFL ? "default" : "ignored"); fflush(stdout);
    for (unsigned i = 0; i < count; i++) {
        pid_t child = fork(); int status = 0; CHECK(child >= 0);
        if (!child) { alarm(120); _exit(run(i)); }
        CHECK(waitpid(child, &status, 0) == child);
        if (status) { printf("[64] ROBUST FAIL %s: not as wanted (status %x)\n", cases[i].name, status); fflush(stdout); return 1; }
        int ms = answer(c.display, PATIENCE_MS / 4);
        if (ms < 0) { printf("[64] ROBUST FAIL Aurora does not answer after %s (errno %d)\n", cases[i].name, wl_display_get_error(c.display)); fflush(stdout); return 1; }
        printf("[64] ROBUST ANSWER %s ms=%d\n", cases[i].name, ms); fflush(stdout);
    }
    printf("[64] ROBUST PASSED %u\n", count); fflush(stdout); return 0;
}
