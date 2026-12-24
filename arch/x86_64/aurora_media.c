/* Aurora removable media: what the GNOME volume monitor does on Linux, inside the desktop process; the mounting itself
 * is the root disk service's (nexus-diskd, desk3b), as udisks2's is.
 *
 * The kernel broadcasts block uevents on NETLINK_KOBJECT_UEVENT (group 1) with udev's blkid properties already filled
 * in (ID_FS_TYPE/USAGE/UUID/LABEL, ID_BUS=usb; blkdev_node.c). For each USB filesystem that appears, and for those
 * attached before the desktop started (/sys/class/block/X/uevent carries the same properties), nexus-diskd is asked to
 * mount it ("MOUNT /dev/sdb1" on /run/nexus-diskd.sock): nosuid,nodev at /media/<user>/<label> for the session's user
 * (polkit filesystem-mount: "yes" for the active session), and Aurora shows a notice. A drive pulled out while still
 * mounted is lazily unmounted (the service sees the same uevent; it is also asked, DETACH) and Aurora warns. Files
 * (aurora_places.c) lists the mounts below /media and unmounts/ejects them through the service. Disks holding a system
 * mount (the root when booted from USB) are never touched. While the service is starting (an ext4 unit), requests are
 * retried for 30 s. A disk without the service (older install) falls back to mounting directly, which the kernel only
 * allows with the boot option mount.allow_user_block=1.
 *
 * Aurora has one thread and is pid 1, and a bad drive answers after minutes or never: everything that reads a drive or
 * waits for the service is done by a child, one drive after the other (next_job). A drive plugged in while the screen
 * is locked is mounted when the user is back. */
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
#include <sys/wait.h>
#include <unistd.h>
#include <linux/netlink.h>
#include <wayland-server.h>
#include "aurora_media.h"
#include "aurora_lock.h"
#include "nexus_diskd.h"

#define MEDIA_UID 1000
static void (*notify)(const char* text);
static int uevents = -1;
static struct wl_event_loop* events;
static struct wl_event_source *source, *report_source;
/* What waits for the child. name "": the drives that were there before the desktop. */
#define JOBS 32
static struct job { bool gone; char name[44], type[16], label[80], uuid[80]; } jobs[JOBS];
static int job_count; static pid_t worker;
static int report = -1;   /* the child's end of the pipe its notices come through, one string each */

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
    size_t n = strlen(text) + 1; if (report >= 0 && write(report, text, n) != (ssize_t)n) perror("aurora media: notice");
}

/* ---- the media below /media (for the removal warning: the service may detach before we look) ---- */
#define KNOWN 16
static struct { char device[64], point[256]; } known[KNOWN];
static bool remember(const char* device, const char* point, const char* type, void* context) {
    (void)type; (void)context;
    if (strncmp(device, "/dev/", 5) || (strncmp(point, "/media/", 7) && strncmp(point, "/run/media/", 11))) return false;
    for (unsigned i = 0; i < KNOWN; i++) if (!known[i].device[0]) { snprintf(known[i].device, sizeof(known[i].device), "%s", device); snprintf(known[i].point, sizeof(known[i].point), "%s", point); break; }
    return false;
}
static void refresh_known(void) { memset(known, 0, sizeof(known)); each_mount(remember, NULL); }

/* ---- nexus-diskd ---- */
static bool service_installed(void) { return !access("/usr/libexec/nexus-diskd", X_OK); }
static bool service_used(void) { return service_installed() || !access(DISKD_SOCKET, F_OK); }
/* A request about `name`, by the child. Asked again for 30 s while the service starts or the drive is being erased or
 * checked (BUSY). false: the drive left meanwhile. */
static bool ask(const char* request, const char* name, char* reply, size_t size) {
    char path[96]; snprintf(path, sizeof(path), "/sys/class/block/%s", name);
    for (unsigned tries = 1; ; tries++) {
        bool reached = diskd_request(request, NULL, reply, size, false, NULL);
        if ((reached && strncmp(reply, "BUSY", 4)) || tries == 30 || (!reached && !service_installed())) return true;
        if (access(path, F_OK)) return false;
        sleep(1);
    }
}
static void automount_service(const char* name, const char* device, const char* type, const char* title) {
    char request[96], reply[512]; snprintf(request, sizeof(request), "MOUNT %s", device);
    printf("[64] AURORA MEDIA MOUNT %s type=%s (asking nexus-diskd)\n", device, type); fflush(stdout);
    bool there = ask(request, name, reply, sizeof(reply)); reply[strcspn(reply, "\n")] = 0;
    if (there && !strncmp(reply, "OK ", 3)) {
        printf("[64] AURORA MEDIA MOUNTED source=%s point=%s type=%s via=nexus-diskd\n", device, reply + 3, type); fflush(stdout);
        say("\"%s\" is ready. Open it from the sidebar in Files.%s", title, ""); return;
    }
    char path[96]; snprintf(path, sizeof(path), "/sys/class/block/%s", name);
    if (!there || access(path, F_OK)) { printf("[64] AURORA MEDIA GONE %s before it was mounted\n", device); fflush(stdout); return; }
    printf("[64] AURORA MEDIA MOUNT FAILED %s reply=%s\n", device, reply); fflush(stdout);
    const char* why = !strncmp(reply, "ERROR ", 6) ? reply + 6 : !strncmp(reply, "DENIED ", 7) ? reply + 7 : reply;
    if (strstr(why, "needs ntfs-3g") || strstr(why, "cannot mount a")) say("\"%s\" cannot be opened: %s.", title, why);
    else say("\"%s\" could not be opened: %s.", title, why);
}

/* ---- without the service (an older disk): the old direct mount, which needs mount.allow_user_block=1 ---- */
/* A FUSE driver run as the desktop user: helper SOURCE POINT -o OPTIONS (it mounts through /dev/fuse itself). */
static int fuse_helper(const char* const* candidates, const char* device, const char* point, const char* options) {
    const char* helper = NULL;
    for (unsigned i = 0; candidates[i] && !helper; i++) if (!access(candidates[i], X_OK)) helper = candidates[i];
    if (!helper) return -ENOENT;
    if (mkdir(point, 0700) && errno != EEXIST) return -errno;
    pid_t child = fork();
    if (child < 0) return -errno;
    if (!child) { execl(helper, helper, device, point, "-o", options, (char*)NULL); _exit(127); }
    int status = 0; while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status)) { rmdir(point); return -EIO; }
    return 0;
}
static void automount_direct(const char* device, const char* type, const char* title) {
    char point[256];
    struct stat st;
    if (stat("/media/nexus", &st) && errno == ENOENT) { mkdir("/media", 0755); }
    for (unsigned i = 0; i < 10; i++) {
        if (i) snprintf(point, sizeof(point), "/media/nexus/%s%u", title, i); else snprintf(point, sizeof(point), "/media/nexus/%s", title);
        if (!each_mount(point_used, point)) break;
    }
    unsigned long flags = MS_NOSUID | MS_NODEV; const char* fs = type; char options[160]; int error = 0;
    if (!strcmp(type, "vfat")) snprintf(options, sizeof(options), "uid=%d,gid=%d,shortname=mixed,utf8,showexec,flush,errors=remount-ro", MEDIA_UID, MEDIA_UID);
    else if (!strcmp(type, "exfat")) snprintf(options, sizeof(options), "uid=%d,gid=%d,iocharset=utf8,errors=remount-ro", MEDIA_UID, MEDIA_UID);
    else if (!strcmp(type, "iso9660") || !strcmp(type, "udf")) { flags |= MS_RDONLY; snprintf(options, sizeof(options), "uid=%d,gid=%d,iocharset=utf8", MEDIA_UID, MEDIA_UID); }
    else if (!strcmp(type, "ntfs") || !strcmp(type, "ext4") || !strcmp(type, "ext3") || !strcmp(type, "ext2")) {
        static const char* const ntfs[] = {"/usr/bin/ntfs-3g", "/bin/ntfs-3g", NULL};
        static const char* const ext[] = {"/usr/bin/fuse2fs", "/usr/sbin/fuse2fs", "/sbin/fuse2fs", NULL};
        bool windows = !strcmp(type, "ntfs");
        if (windows) snprintf(options, sizeof(options), "uid=%d,gid=%d,windows_names,nosuid,nodev", MEDIA_UID, MEDIA_UID);
        else snprintf(options, sizeof(options), "fakeroot,nosuid,nodev");
        error = fuse_helper(windows ? ntfs : ext, device, point, options);
        if (error == -ENOENT) {
            printf("[64] AURORA MEDIA UNSUPPORTED %s type=%s (no FUSE driver)\n", device, type); fflush(stdout);
            say("\"%s\" uses %s: install it to open this drive.", title, windows ? "NTFS (ntfs-3g)" : "ext4 (fuse2fs)"); return;
        }
        fs = windows ? "fuseblk" : "fuse";
        goto done;
    } else {
        printf("[64] AURORA MEDIA UNSUPPORTED %s type=%s\n", device, type); fflush(stdout);
        say("\"%s\" has a filesystem NexusOS cannot open (%s).", title, type); return;
    }
    if (mount(device, point, fs, flags, options)) error = -errno;
done:
    if (error) {
        printf("[64] AURORA MEDIA MOUNT FAILED %s type=%s errno=%d\n", device, type, -error); fflush(stdout);
        say("\"%s\" could not be opened: %s.", title, error == -EPERM ? "this system has no disk service (nexus-diskd)" : strerror(-error)); return;
    }
    printf("[64] AURORA MEDIA MOUNTED source=%s point=%s type=%s\n", device, point, fs); fflush(stdout);
    say("\"%s\" is ready. Open it from the sidebar in Files.%s", title, "");
}
static void automount(const char* name, const char* type, const char* label, const char* uuid) {
    char device[64], title[80]; snprintf(device, sizeof(device), "/dev/%s", name);
    volume_name(label, uuid, title, sizeof(title));
    if (mounted_at(device, NULL, 0)) return;
    if (system_disk(name)) { printf("[64] AURORA MEDIA SKIP %s (system disk)\n", device); fflush(stdout); return; }
    if (service_used()) automount_service(name, device, type, title); else automount_direct(device, type, title);
}
static void removed(const char* name) {
    char device[64], point[256] = "", reply[512]; snprintf(device, sizeof(device), "/dev/%s", name);
    bool mounted = mounted_at(device, point, sizeof(point));
    for (unsigned i = 0; i < KNOWN && !point[0]; i++) if (!strcmp(known[i].device, device)) snprintf(point, sizeof(point), "%s", known[i].point);
    if (!point[0]) return;
    if (service_used()) {
        char request[300]; snprintf(request, sizeof(request), "DETACH %s", point); ask(request, name, reply, sizeof(reply)); reply[strcspn(reply, "\n")] = 0;
        if (!strcmp(reply, "OK not mounted")) return;   /* ejected before it was pulled out */
        if (!strncmp(reply, "OK", 2)) strcpy(reply, "0");
    } else if (!mounted) return; else snprintf(reply, sizeof(reply), "%d", umount2(point, MNT_DETACH) ? -errno : 0);
    printf("[64] AURORA MEDIA UNSAFE REMOVAL source=%s point=%s detach=%s\n", device, point, reply); fflush(stdout);
    const char* leaf = strrchr(point, '/'); leaf = leaf ? leaf + 1 : point;
    say("\"%s\" was removed without ejecting it first. Recent changes may be lost.%s", leaf, "");
}
static void coldplug(void);
static void next_job(void);
static int job_report(int fd, uint32_t mask, void* data) {
    (void)mask; (void)data; char text[4096]; ssize_t n = read(fd, text, sizeof(text) - 1);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
    if (n > 0) { text[n] = 0; for (const char* p = text; p < text + n; p += strlen(p) + 1) if (*p && notify) notify(p); return 0; }
    wl_event_source_remove(report_source); report_source = NULL; close(fd); refresh_known(); next_job(); return 0;   /* the child is done */
}
bool aurora_media_reaped(pid_t pid) { if (pid <= 0 || pid != worker) return false; worker = 0; next_job(); return true; }
static void next_job(void) {
    int i = 0; while (i < job_count && aurora_lock_active() && !jobs[i].gone) i++;   /* locked: nothing new is mounted */
    if (worker || report_source || i == job_count) return;
    int p[2]; if (pipe2(p, O_CLOEXEC)) { perror("aurora media: pipe"); return; }
    fflush(stdout); fflush(stderr); pid_t pid = fork();
    if (pid < 0) { perror("aurora media: fork"); close(p[0]); close(p[1]); return; }
    if (!pid) {
        /* nothing else of Aurora's stays open here: a program whose connection or pipe Aurora closes meanwhile must notice */
        report = dup2(p[1], 3); close_range(4, ~0U, 0); fcntl(report, F_SETFD, FD_CLOEXEC);
        sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL); signal(SIGCHLD, SIG_DFL);
        if (jobs[i].gone) removed(jobs[i].name); else if (!jobs[i].name[0]) coldplug(); else automount(jobs[i].name, jobs[i].type, jobs[i].label, jobs[i].uuid);
        _exit(0);
    }
    close(p[1]); memmove(&jobs[i], &jobs[i + 1], (size_t)(--job_count - i) * sizeof(*jobs)); worker = pid;
    fcntl(p[0], F_SETFL, O_NONBLOCK); report_source = wl_event_loop_add_fd(events, p[0], WL_EVENT_READABLE, job_report, NULL);
    if (!report_source) { perror("aurora media: watch"); close(p[0]); }
}
void aurora_media_unlocked(void) { next_job(); }
static void job_add(bool gone, const char* name, const char* type, const char* label, const char* uuid) {
    for (int i = job_count; i-- > 0; ) if (!strcmp(jobs[i].name, name)) {   /* pulled out before its turn, or announced again */
        if (!jobs[i].gone) memmove(&jobs[i], &jobs[i + 1], (size_t)(--job_count - i) * sizeof(*jobs)); else if (gone) return;
    }
    if (job_count == JOBS) { printf("[64] AURORA MEDIA SKIP /dev/%s (too many drives at once)\n", name); fflush(stdout); return; }
    struct job* j = &jobs[job_count++]; *j = (struct job){.gone = gone};
    snprintf(j->name, sizeof(j->name), "%s", name); snprintf(j->type, sizeof(j->type), "%s", type ? type : "");
    snprintf(j->label, sizeof(j->label), "%s", label ? label : ""); snprintf(j->uuid, sizeof(j->uuid), "%s", uuid ? uuid : "");
    next_job();
}
static void handle(const char* data, size_t size) {
    const char* action = property(data, size, "ACTION"), *subsystem = property(data, size, "SUBSYSTEM"), *name = property(data, size, "DEVNAME");
    if (!action || !subsystem || !name || strcmp(subsystem, "block") || strchr(name, '/') || strlen(name) > 40) return;
    if (!strcmp(action, "remove")) { job_add(true, name, NULL, NULL, NULL); return; }
    if (strcmp(action, "add")) return;
    const char* bus = property(data, size, "ID_BUS"), *usage = property(data, size, "ID_FS_USAGE"), *type = property(data, size, "ID_FS_TYPE");
    if (!bus || strcmp(bus, "usb") || !usage || strcmp(usage, "filesystem") || !type) return;
    job_add(false, name, type, property(data, size, "ID_FS_LABEL"), property(data, size, "ID_FS_UUID"));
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
    notify = notice; events = loop;
    uevents = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (uevents < 0) { perror("aurora media: uevent socket"); return false; }
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = 1};
    if (bind(uevents, (struct sockaddr*)&address, sizeof(address)) || !(source = wl_event_loop_add_fd(loop, uevents, WL_EVENT_READABLE, readable, NULL))) {
        perror("aurora media: uevent listener"); close(uevents); uevents = -1; return false;
    }
    printf("[64] AURORA MEDIA listening (%s)\n", service_installed() ? "nexus-diskd" : "direct"); fflush(stdout);
    refresh_known();
    job_add(false, "", NULL, NULL, NULL);   /* coldplug() */
    return true;
}
