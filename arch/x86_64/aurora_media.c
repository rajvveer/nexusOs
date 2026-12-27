/* Aurora removable media: what the GNOME volume monitor does on Linux, inside the desktop process; the mounting itself
 * is the root disk service's (nexus-diskd, desk3b), as udisks2's is.
 *
 * The kernel broadcasts block uevents on NETLINK_KOBJECT_UEVENT (group 1) with udev's blkid properties already filled
 * in (ID_FS_TYPE/USAGE/UUID/LABEL, ID_BUS=usb; blkdev_node.c). For each USB filesystem that appears, and for those
 * attached before the desktop started (/sys/class/block/X/uevent carries the same properties), Aurora asks nexus-diskd
 * to mount it ("MOUNT /dev/sdb1" on /run/nexus-diskd.sock, without blocking the compositor: the reply arrives on the
 * event loop); the service mounts it nosuid,nodev at /media/<user>/<label> for the session's user (polkit
 * filesystem-mount: "yes" for the active session) and Aurora shows a notice. A drive pulled out while still mounted is
 * lazily unmounted (the service sees the same uevent; Aurora also asks DETACH) and Aurora warns. Files
 * (aurora_places.c) lists the mounts below /media and unmounts/ejects them through the service. Disks holding a system
 * mount (the root when booted from USB) are never touched. While the service is starting (an ext4 unit), requests are
 * retried for 30 s. A disk without the service (older install) falls back to mounting directly, which the kernel only
 * allows with the boot option mount.allow_user_block=1.
 *
 * While the screen is locked, or nobody is signed in, a drive waits in the queue: a stranger's drive is not mounted
 * behind the lock screen, and it belongs to the user who unlocks (in another user's session "AUTOMOUNT DEV UID"). Aurora
 * has one thread and is pid 1, so it never waits for a drive: the service answers later, and a direct mount is done by a
 * child that answers in the same way. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/netlink.h>
#include <wayland-server.h>
#include "aurora_media.h"
#include "aurora_lock.h"
#include "aurora_session.h"
#include "privileged.h"
#include "nexus_diskd.h"

#define MEDIA_UID 1000
#define PENDING 32
static void (*notify)(const char* text);
static int uevents = -1;
static struct wl_event_loop* event_loop;
static struct wl_event_source* source;

static const char* property(const char* data, size_t size, const char* key) {
    size_t n = strlen(key);
    for (size_t at = 0; at < size; ) {
        const char* item = data + at; size_t length = strnlen(item, size - at);
        if (length > n && !strncmp(item, key, n) && item[n] == '=') return item + n + 1;
        at += length + 1;
    }
    return NULL;
}
/* /proc/self/mounts fields are octal-escaped (\040 for a space). */
static void unescape(char* text) {
    char* out = text;
    for (char* in = text; *in; ) {
        if (in[0] == '\\' && in[1] >= '0' && in[1] <= '3' && in[2] >= '0' && in[2] <= '7' && in[3] >= '0' && in[3] <= '7') {
            *out++ = (char)((in[1] - '0') << 6 | (in[2] - '0') << 3 | (in[3] - '0')); in += 4;
        } else *out++ = *in++;
    }
    *out = 0;
}
/* Calls visit(source, point, type) for each mount; stops when it returns true. */
static bool each_mount(bool (*visit)(const char*, const char*, const char*, void*), void* context) {
    FILE* f = fopen("/proc/self/mounts", "re"); if (!f) return false;
    char line[2048]; bool stopped = false;
    while (!stopped && fgets(line, sizeof(line), f)) {
        char* save = NULL; char* device = strtok_r(line, " ", &save); char* point = strtok_r(NULL, " ", &save); char* type = strtok_r(NULL, " ", &save);
        if (!device || !point || !type) continue;
        unescape(device); unescape(point);
        stopped = visit(device, point, type, context);
    }
    fclose(f); return stopped;
}
struct find { const char* device; char* point; size_t capacity; };
static bool find_device(const char* device, const char* point, const char* type, void* context) {
    (void)type; struct find* f = context;
    if (strcmp(device, f->device)) return false;
    if (f->point) snprintf(f->point, f->capacity, "%s", point);
    return true;
}
static bool mounted_at(const char* device, char* point, size_t capacity) { struct find f = {device, point, capacity}; return each_mount(find_device, &f); }
static bool point_used(const char* device, const char* point, const char* type, void* context) { (void)device; (void)type; return !strcmp(point, context); }
/* sdb1 -> sdb, nvme0n1p2 -> nvme0n1, loop3p1 -> loop3, mmcblk0p1 -> mmcblk0 (the sysfs link names the parent). */
static void disk_of(const char* name, char* disk, size_t capacity) {
    char link[256], target[512]; snprintf(link, sizeof(link), "/sys/class/block/%s", name);
    ssize_t n = readlink(link, target, sizeof(target) - 1);
    if (n > 0) {
        target[n] = 0; char* last = strrchr(target, '/');
        if (last && !strcmp(last + 1, name)) { *last = 0; char* parent = strrchr(target, '/');
            char partition[300]; snprintf(partition, sizeof(partition), "/sys/class/block/%s/partition", name);
            if (parent && !access(partition, F_OK)) { snprintf(disk, capacity, "%s", parent + 1); return; } }
    }
    snprintf(disk, capacity, "%s", name);
}
struct system { const char* disk; bool found; };
static bool system_mount(const char* device, const char* point, const char* type, void* context) {
    (void)type; struct system* s = context;
    if (strncmp(device, "/dev/", 5) || !strncmp(point, "/media/", 7) || !strncmp(point, "/run/media/", 11)) return false;
    char disk[64]; disk_of(device + 5, disk, sizeof(disk));
    if (!strcmp(disk, s->disk)) { s->found = true; return true; }
    return false;
}
static bool system_disk(const char* name) {
    char disk[64]; disk_of(name, disk, sizeof(disk));
    struct system s = {disk, false}; each_mount(system_mount, &s); return s.found;
}
/* A directory name from the label (udisks: '/' becomes '_'), else the UUID. */
static void volume_name(const char* label, const char* uuid, char* out, size_t capacity) {
    const char* from = label && label[0] ? label : uuid && uuid[0] ? uuid : "disk";
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)from; *p && n + 1 < capacity && n < 64; p++)
        out[n++] = *p == '/' ? '_' : *p < 32 || *p == 127 ? '_' : (char)*p;
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
    if (!n || !strcmp(out, ".") || !strcmp(out, "..")) snprintf(out, capacity, "disk");
}
static void say(const char* format, const char* name, const char* detail) {
    char text[256]; snprintf(text, sizeof(text), format, name, detail ? detail : "");
    if (notify) notify(text);
}

/* ---- the media Aurora mounted (for the removal warning: the service may detach before we look) ---- */
#define KNOWN 16
static struct { char device[64], point[256]; } known[KNOWN];
static bool remember(const char* device, const char* point, const char* type, void* context) {
    (void)type; (void)context;
    if (strncmp(device, "/dev/", 5) || (strncmp(point, "/media/", 7) && strncmp(point, "/run/media/", 11))) return false;
    for (unsigned i = 0; i < KNOWN; i++) if (!known[i].device[0]) { snprintf(known[i].device, sizeof(known[i].device), "%s", device); snprintf(known[i].point, sizeof(known[i].point), "%s", point); break; }
    return false;
}
static void refresh_known(void) { memset(known, 0, sizeof(known)); each_mount(remember, NULL); }

/* ---- the queue: requests to nexus-diskd, on the event loop ---- */
struct pending { int fd; struct wl_event_source* source; char kind; char device[64], title[80], point[256], type[24]; char reply[512]; size_t used; unsigned tries; struct wl_event_source* timer; };
static struct pending pending[PENDING];
static bool service_installed(void) { return !access("/usr/libexec/nexus-diskd", X_OK); }
static bool direct(void) { return !service_installed() && access(DISKD_SOCKET, F_OK); }
static void forget(struct pending* p) {
    if (p->source) wl_event_source_remove(p->source);
    if (p->timer) wl_event_source_remove(p->timer);
    if (p->fd >= 0) close(p->fd);
    memset(p, 0, sizeof(*p)); p->fd = -1;
}
static int retry_timer(void* data);
static bool again(struct pending* p) {   /* in a second, 30 times at most */
    if (++p->tries >= 30) return false;
    if (!p->timer) p->timer = wl_event_loop_add_timer(event_loop, retry_timer, p);
    if (p->timer) wl_event_source_timer_update(p->timer, 1000);
    return p->timer != NULL;
}
static void finish(struct pending* p) {
    if (p->source) wl_event_source_remove(p->source);
    if (p->fd >= 0) close(p->fd);
    p->source = NULL; p->fd = -1; char* nl = strchr(p->reply, '\n'); if (nl) *nl = 0;
    if (p->kind == 'M' && !strncmp(p->reply, "BUSY", 4) && again(p)) return;   /* the drive is being erased or checked */
    if (p->kind == 'M') {
        char path[96]; snprintf(path, sizeof(path), "/sys/class/block/%s", p->device + 5);
        if (!strncmp(p->reply, "OK ", 3)) {
            printf("[64] AURORA MEDIA MOUNTED source=%s point=%s type=%s via=%s\n", p->device, p->reply + 3, p->type, direct() ? "aurora" : "nexus-diskd"); fflush(stdout);
            say("\"%s\" is ready. Open it from the sidebar in Files.%s", p->title, "");
            refresh_known();
        } else if (access(path, F_OK)) { printf("[64] AURORA MEDIA GONE %s before it was mounted\n", p->device); fflush(stdout);
        } else {
            printf("[64] AURORA MEDIA MOUNT FAILED %s reply=%s\n", p->device, p->reply[0] ? p->reply : "(none)"); fflush(stdout);
            const char* why = !strncmp(p->reply, "ERROR ", 6) ? p->reply + 6 : !strncmp(p->reply, "DENIED ", 7) ? p->reply + 7 : p->reply[0] ? p->reply : "no answer from the disk service";
            if (strstr(why, "needs ntfs-3g") || strstr(why, "cannot mount a")) say("\"%s\" cannot be opened: %s.", p->title, why);
            else say("\"%s\" could not be opened: %s.", p->title, why);
        }
    } else if (strcmp(p->reply, "OK not mounted")) {   /* (else it was ejected before it was pulled out) */
        printf("[64] AURORA MEDIA UNSAFE REMOVAL source=%s point=%s detach=%s\n", p->device, p->point, !strncmp(p->reply, "OK", 2) ? "0" : p->reply); fflush(stdout);
        const char* leaf = strrchr(p->point, '/'); leaf = leaf ? leaf + 1 : p->point;
        say("\"%s\" was removed without ejecting it first. Recent changes may be lost.%s", leaf, "");
    }
    forget(p);
}
static int readable_reply(int fd, uint32_t mask, void* data) {
    struct pending* p = data; (void)mask;
    for (;;) {
        ssize_t n = read(fd, p->reply + p->used, sizeof(p->reply) - 1 - p->used);
        if (n > 0) { p->used += (size_t)n; p->reply[p->used] = 0; if (p->used + 1 < sizeof(p->reply)) continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return 0;
        break;   /* EOF, error or full */
    }
    finish(p); return 0;
}
static bool answer_on(struct pending* p, int fd) {   /* false: errno, fd is closed */
    p->fd = fd; p->used = 0; p->reply[0] = 0; p->source = wl_event_loop_add_fd(event_loop, fd, WL_EVENT_READABLE, readable_reply, p); if (p->source) return true;
    int e = errno; close(fd); p->fd = -1; errno = e; return false;
}
static bool send_request(struct pending* p) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0); if (fd < 0) return false;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", DISKD_SOCKET);
    if (connect(fd, (struct sockaddr*)&a, sizeof(a))) { close(fd); return false; }   /* a local socket connects at once or not at all */
    char line[400]; int n = p->kind != 'M' ? snprintf(line, sizeof(line), "DETACH %s\n", p->point) : aurora_session_foreign() ?
        snprintf(line, sizeof(line), "AUTOMOUNT %s %u\n", p->device, aurora_session_active_uid()) : snprintf(line, sizeof(line), "MOUNT %s\n", p->device);
    if (n <= 0 || n >= (int)sizeof(line) || send(fd, line, (size_t)n, MSG_NOSIGNAL) != n) { close(fd); return false; }   /* fits the socket buffer; no SIGPIPE (it would end Aurora) when the service is gone */
    shutdown(fd, SHUT_WR); return answer_on(p, fd);
}

/* ---- without the service (an older disk): mount(2) by a child, which needs mount.allow_user_block=1. It answers with the
 * service's words, on descriptor 3 ---- */
static pid_t workers[PENDING];
bool aurora_media_reaped(pid_t pid) { for (unsigned i = 0; i < PENDING; i++) if (workers[i] == pid) { workers[i] = 0; return true; } return false; }
static int fuse_helper(const char* const* candidates, const char* device, const char* point, const char* options) {
    const char* helper = NULL;
    for (unsigned i = 0; candidates[i] && !helper; i++) if (!access(candidates[i], X_OK)) helper = candidates[i];
    if (!helper) return -ENOENT;
    if (mkdir(point, 0700) && errno != EEXIST) return -errno;
    pid_t child = fork();
    if (child < 0) return -errno;
    if (!child) { execl(helper, helper, device, point, "-o", options, (char*)NULL); _exit(127); }
    if (child_status(child)) { rmdir(point); return -EIO; }
    return 0;
}
static void work(const struct pending* p) {
    static const char* const ntfs[] = {"/usr/bin/ntfs-3g", "/bin/ntfs-3g", NULL}, *const ext[] = {"/usr/bin/fuse2fs", "/usr/sbin/fuse2fs", "/sbin/fuse2fs", NULL};
    if (p->kind == 'D') { if (!umount2(p->point, MNT_DETACH)) dprintf(3, "OK detached\n"); else if (errno == EINVAL || errno == ENOENT) dprintf(3, "OK not mounted\n"); else dprintf(3, "ERROR %s\n", strerror(errno)); return; }
    char point[256], options[160]; const char* type = p->type; unsigned long flags = MS_NOSUID | MS_NODEV; int error = 0; mkdir("/media", 0755);
    for (unsigned i = 0; i < 10; i++) {
        if (i) snprintf(point, sizeof(point), "/media/nexus/%s%u", p->title, i); else snprintf(point, sizeof(point), "/media/nexus/%s", p->title);
        if (!each_mount(point_used, point)) break;
    }
    if (!strcmp(type, "ntfs") || !strcmp(type, "ext4") || !strcmp(type, "ext3") || !strcmp(type, "ext2")) {
        bool windows = !strcmp(type, "ntfs");
        if (windows) snprintf(options, sizeof(options), "uid=%d,gid=%d,umask=0077,windows_names,nosuid,nodev", MEDIA_UID, MEDIA_UID); else snprintf(options, sizeof(options), "fakeroot,nosuid,nodev");
        error = fuse_helper(windows ? ntfs : ext, p->device, point, options);
        if (error == -ENOENT) { dprintf(3, "ERROR this file system needs %s (not installed)\n", windows ? "ntfs-3g" : "fuse2fs"); return; }
    } else {
        if (!strcmp(type, "vfat")) snprintf(options, sizeof(options), "uid=%d,gid=%d,umask=0077,shortname=mixed,utf8,showexec,flush,errors=remount-ro", MEDIA_UID, MEDIA_UID);
        else if (!strcmp(type, "exfat")) snprintf(options, sizeof(options), "uid=%d,gid=%d,umask=0077,iocharset=utf8,errors=remount-ro", MEDIA_UID, MEDIA_UID);
        else if (!strcmp(type, "iso9660") || !strcmp(type, "udf")) { flags |= MS_RDONLY; snprintf(options, sizeof(options), "uid=%d,gid=%d,mode=0500,dmode=0500,iocharset=utf8", MEDIA_UID, MEDIA_UID); }
        else { dprintf(3, "ERROR cannot mount a %s file system\n", type); return; }
        if (mount(p->device, point, type, flags, options)) error = -errno;
    }
    if (error) dprintf(3, "ERROR %s\n", error == -EPERM ? "this system has no disk service (nexus-diskd)" : strerror(-error)); else dprintf(3, "OK %s\n", point);
}
static bool start_worker(struct pending* p) {
    int ends[2]; if (pipe2(ends, O_CLOEXEC)) return false;
    fflush(stdout); pid_t pid = fork();
    if (pid < 0) { int e = errno; close(ends[0]); close(ends[1]); errno = e; return false; }
    if (!pid) {   /* nothing of the desktop's stays open here or in a FUSE program */
        sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL); signal(SIGCHLD, SIG_DFL);
        if (ends[1] != 3 && dup3(ends[1], 3, O_CLOEXEC) < 0) _exit(1);
        syscall(436, 4, ~0U, 0);   /* close_range */
        work(p); fflush(stdout); _exit(0);
    }
    close(ends[1]); fcntl(ends[0], F_SETFL, O_NONBLOCK);
    for (unsigned i = 0; i < PENDING; i++) if (!workers[i]) { workers[i] = pid; break; }
    return answer_on(p, ends[0]);
}

static void start(struct pending* p) {
    if (p->kind == 'M' && aurora_lock_active()) return;   /* it waits for aurora_media_unlocked() */
    bool own = direct(); if (own ? start_worker(p) : send_request(p)) return;
    if (p->kind == 'M' && !own && service_installed() && again(p)) return;   /* the service is starting */
    snprintf(p->reply, sizeof(p->reply), "ERROR %s", own ? strerror(errno) : "the disk service (nexus-diskd) is not running");
    finish(p);
}
void aurora_media_unlocked(void) { for (unsigned i = 0; i < PENDING; i++) if (pending[i].kind == 'M' && pending[i].fd < 0 && !pending[i].timer) start(&pending[i]); }
static int retry_timer(void* data) {
    struct pending* p = data;
    if (p->timer) { wl_event_source_remove(p->timer); p->timer = NULL; }
    start(p); return 0;
}
static struct pending* new_request(char kind, const char* device) {
    struct pending* p = NULL;
    for (unsigned i = 0; i < PENDING; i++) if (!pending[i].kind) { if (!p) p = &pending[i]; } else if (pending[i].kind == kind && !strcmp(pending[i].device, device)) return NULL;   /* already asked */
    if (p) { memset(p, 0, sizeof(*p)); p->fd = -1; p->kind = kind; snprintf(p->device, sizeof(p->device), "%s", device); return p; }
    printf("[64] AURORA MEDIA QUEUE FULL %s\n", device); fflush(stdout); if (kind == 'M') say("Too many drives at once: %s was not opened. Plug it in again later.%s", device, "");
    return NULL;
}

static void automount(const char* name, const char* type, const char* label, const char* uuid) {
    char device[64], title[80]; snprintf(device, sizeof(device), "/dev/%s", name);
    volume_name(label, uuid, title, sizeof(title));
    if (mounted_at(device, NULL, 0)) return;
    if (system_disk(name)) { printf("[64] AURORA MEDIA SKIP %s (system disk)\n", device); fflush(stdout); return; }
    struct pending* p = new_request('M', device); if (!p) return;
    snprintf(p->title, sizeof(p->title), "%s", title); snprintf(p->type, sizeof(p->type), "%s", type);
    printf("[64] AURORA MEDIA MOUNT %s type=%s (%s)\n", device, type, aurora_lock_active() ? "waits for the unlock" : direct() ? "directly" : "asking nexus-diskd"); fflush(stdout);
    start(p);
}
static void removed(const char* name) {
    char device[64], point[256] = ""; snprintf(device, sizeof(device), "/dev/%s", name);
    for (unsigned i = 0; i < PENDING; i++) if (pending[i].kind == 'M' && !strcmp(pending[i].device, device)) { printf("[64] AURORA MEDIA GONE %s before it was mounted\n", device); fflush(stdout); forget(&pending[i]); }   /* another drive may get this name */
    for (unsigned i = 0; i < KNOWN; i++) if (!strcmp(known[i].device, device)) { snprintf(point, sizeof(point), "%s", known[i].point); known[i].device[0] = 0; break; }
    if (!point[0] && !mounted_at(device, point, sizeof(point))) return;
    struct pending* p = new_request('D', device); if (!p) return;   /* the warning comes with the answer (finish) */
    snprintf(p->point, sizeof(p->point), "%s", point);
    start(p);
}
static void handle(const char* data, size_t size) {
    const char* action = property(data, size, "ACTION"), *subsystem = property(data, size, "SUBSYSTEM"), *name = property(data, size, "DEVNAME");
    if (!action || !subsystem || !name || strcmp(subsystem, "block") || strchr(name, '/') || strlen(name) > 40) return;
    if (!strcmp(action, "remove")) { removed(name); return; }
    if (strcmp(action, "add")) return;
    const char* bus = property(data, size, "ID_BUS"), *usage = property(data, size, "ID_FS_USAGE"), *type = property(data, size, "ID_FS_TYPE");
    if (!bus || strcmp(bus, "usb") || !usage || strcmp(usage, "filesystem") || !type) return;
    automount(name, type, property(data, size, "ID_FS_LABEL"), property(data, size, "ID_FS_UUID"));
}
static int readable(int fd, uint32_t mask, void* data) {
    (void)mask; (void)data;
    for (int i = 0; i < 32; i++) {
        char buffer[8192]; struct sockaddr_nl from; socklen_t length = sizeof(from);
        ssize_t n = recvfrom(fd, buffer, sizeof(buffer) - 1, MSG_DONTWAIT, (struct sockaddr*)&from, &length);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (length != sizeof(from) || from.nl_pid != 0) continue;   /* only the kernel's broadcasts */
        buffer[n] = 0;
        const char* at = memchr(buffer, '@', (size_t)n);
        if (!at || !memchr(buffer, 0, (size_t)n)) continue;
        size_t header = strlen(buffer) + 1;
        if (header < (size_t)n) handle(buffer + header, (size_t)n - header);
    }
    return 0;
}
/* Drives attached before the desktop started: the kernel's uevent attribute in sysfs has the same properties as its
 * broadcasts (the desktop user cannot open the block nodes: they are root's). */
static void coldplug(void) {
    DIR* d = opendir("/sys/class/block"); if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        const char* name = e->d_name;
        if (name[0] == '.' || strlen(name) > 40 || strchr(name, '/')) continue;
        char path[300], text[4096]; snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", name);
        int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) continue;
        ssize_t n = read(fd, text, sizeof(text) - 1); close(fd); if (n <= 0) continue;
        text[n] = 0; for (ssize_t i = 0; i < n; i++) if (text[i] == '\n') text[i] = 0;   /* the broadcast's NUL-separated form */
        const char* bus = property(text, (size_t)n, "ID_BUS"), *usage = property(text, (size_t)n, "ID_FS_USAGE"), *type = property(text, (size_t)n, "ID_FS_TYPE");
        if (!bus || strcmp(bus, "usb") || !usage || strcmp(usage, "filesystem") || !type || !type[0]) continue;
        automount(name, type, property(text, (size_t)n, "ID_FS_LABEL"), property(text, (size_t)n, "ID_FS_UUID"));
    }
    closedir(d);
}
bool aurora_media_init(struct wl_event_loop* loop, void (*notice)(const char* text)) {
    notify = notice; event_loop = loop;
    for (unsigned i = 0; i < PENDING; i++) pending[i].fd = -1;
    uevents = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (uevents < 0) { perror("aurora media: uevent socket"); return false; }
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = 1};
    if (bind(uevents, (struct sockaddr*)&address, sizeof(address)) || !(source = wl_event_loop_add_fd(loop, uevents, WL_EVENT_READABLE, readable, NULL))) {
        perror("aurora media: uevent listener"); close(uevents); uevents = -1; return false;
    }
    printf("[64] AURORA MEDIA listening (%s)\n", service_installed() ? "nexus-diskd" : "direct"); fflush(stdout);
    refresh_known();
    coldplug();
    return true;
}
