/* nexus-diskd: the root disk service (/usr/libexec/nexus-diskd), NexusOS's udisksd (desk3b, wave 3b).
 *
 * The desktop session owns no block device (blkdev_node.c: every node root:disk 0660; mount(2) of a block device needs
 * CAP_SYS_ADMIN, mount.c). This service runs as root - started by Aurora's root phase on a FAT32 root
 * (aurora_netstatus.c privsep, with the lifeline pipe), by nexusd's unit services/nexus-diskd.service on ext4 - and does
 * what udisks does for the session: mount/unmount (at /media/<user>/<label>, nosuid,nodev, the files owned by the
 * caller), eject and power-off, format and partition, First Aid, LUKS format/unlock/lock, and the NVMe health log.
 * Every request is authorized for the peer's SO_PEERCRED uid through nexus-polkitd with udisks2's action names:
 *   filesystem-mount(-system), filesystem-unmount-others, eject-media(-system), power-off-drive(-system),
 *   modify-device(-system), encrypted-unlock(-system), encrypted-lock-others, org.nexus.disks.health.
 * "-system" = a drive that is neither USB-attached nor removable, or the one the system runs from. The active local session's user (the seat's console
 * user) mounts, ejects and unlocks removable media without a password (Aurora, which runs as the first account, asks for
 * that user when a drive is plugged in: AUTOMOUNT); format/partition/check and everything on internal
 * disks need an administrator: for an INTERACTIVE request this service starts Aurora's password dialog in the caller's
 * session itself (ask_user, as nexus-logind does), with a sentence that names the operation and the drive; the password
 * goes from the dialog to this service only, and what is done is exactly what the dialog said. A disk that holds
 * the running system (a mount outside the media folders or swap, also through encryption, a volume group or a RAID; every
 * disk when the system's own is not known) is never written, checked or ejected; the state is looked up again once the
 * drive's lock is held. A mount belongs to the user below whose /media/<user> it is (root's folder, readable by that
 * user's group only), and files of a file system without owners are that user's alone (umask); an unlocked LUKS volume
 * belongs to the user that unlocked it (/run/nexus-diskd/unlocked/<name>).
 * Volumes whose device disappears while mounted are lazily unmounted and their LUKS mapping closed (kernel uevents), as
 * udisks' cleanup does.
 * Tools: Debian's dosfstools, exfatprogs, e2fsprogs, fdisk (sfdisk), cryptsetup, ntfs-3g (media_install.py disktools);
 * mounting vfat/exFAT/ISO 9660/ext4 needs none (the kernel's drivers).
 * Hostile clients: 4 KiB / 5 s per request, NUL refused, device names /dev/[A-Za-z0-9_-]+ or /dev/mapper/..., labels as
 * mkfs allows, one child per connection (at most 16, 12 for one user), one operation per drive at a time (flock). Log lines
 * "[64] DISKD ..." (never a password or passphrase). Wire format: nexus_diskd.h. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <linux/cdrom.h>
#include <linux/netlink.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "nexus_diskd.h"

#define BROKER "/run/nexus-polkit.sock"
#define STATE_DIR "/run/nexus-diskd"
#define AUTH_DIALOG "/bin/aurora-app"
#define ANSWER_SECONDS 120   /* how long a password dialog may wait for the user */
#define CHILDREN_MAX DISKD_CLIENTS_MAX
#define PR_NEXUS_SEAT 0x4E585301   /* the user who has the screen (seat.c) */
#define A "org.freedesktop.udisks2."
static void wipe(void* p, size_t n) { volatile char* c = p; while (n--) *c++ = 0; }

/* ---------------------------------------------------------------- devices (sysfs + /proc/self/mounts) */
struct dev {
    char name[64], node[96], disk[64], bus[16], fstype[32], label[64], uuid[64], usage[24], mapper[96];
    bool partition, dm, removable, system, luks, exists; unsigned long long bytes;
};
static void read_attr(const char* path, char* out, size_t size) {
    out[0] = 0; int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return;
    ssize_t n = read(fd, out, size - 1); close(fd);
    if (n <= 0) { out[0] = 0; return; }
    out[n] = 0; while (n && (out[n - 1] == '\n' || out[n - 1] == ' ')) out[--n] = 0;
}
static void uevent_value(const char* name, const char* key, char* out, size_t size) {
    char path[160], text[4096]; snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", name); read_attr(path, text, sizeof(text)); out[0] = 0;
    size_t k = strlen(key); char* save = NULL;
    for (char* line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
        if (!strncmp(line, key, k) && line[k] == '=') { snprintf(out, size, "%s", line + k + 1); return; }
}
static void unescape(char* t) {
    char* o = t;
    for (char* i = t; *i;) {
        if (i[0] == '\\' && i[1] >= '0' && i[1] <= '3' && i[2] >= '0' && i[2] <= '7' && i[3] >= '0' && i[3] <= '7') { *o++ = (char)((i[1] - '0') << 6 | (i[2] - '0') << 3 | (i[3] - '0')); i += 4; }
        else *o++ = *i++;
    }
    *o = 0;
}
static bool name_safe(const char* s) {
    size_t n = strlen(s); if (!n || n > 60 || *s == '-' || *s == '.') return false;
    for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '-' && *s != '_' && *s != '.') return false;
    return true;
}
static bool media_point(const char* point) { return !strncmp(point, "/media/", 7) || !strncmp(point, "/run/media/", 11); }
static bool dm_name_of(const char* name, char* out, size_t size) { char p[160]; snprintf(p, sizeof(p), "/sys/class/block/%s/dm/name", name); read_attr(p, out, size); return out[0] != 0; }
/* A mount's source as this program names devices: /dev/mapper/NAME for a dm device, else /dev/NAME (a by-uuid link, /dev/dm-0
 * and the like are followed). A FUSE mount another user made can claim any source: it is no mount of that device. */
static void canonical(char* source, size_t size, const char* type, const char* options) {
    if (strncmp(source, "/dev/", 5)) return;
    const char* id = !strncmp(type, "fuse", 4) ? strstr(options, "user_id=") : NULL; if (id && strncmp(id, "user_id=0", 9)) { snprintf(source, size, "fuse"); return; }
    char real[PATH_MAX], name[96]; if (!realpath(source, real) || strncmp(real, "/dev/", 5) || !name_safe(real + 5)) return;
    if (dm_name_of(real + 5, name, sizeof(name))) snprintf(source, size, "/dev/mapper/%s", name); else snprintf(source, size, "%s", real);
}
/* calls visit(source, point, type) for each mount until it returns true */
static bool mounts_read;   /* the last each_mount could read the table */
static bool each_mount(bool (*visit)(const char*, const char*, const char*, void*), void* context) {
    FILE* f = fopen("/proc/self/mounts", "re"); mounts_read = f != NULL; if (!f) return false;
    char* line = NULL; size_t room = 0; char source[PATH_MAX]; bool stopped = false;   /* whole lines: a part of one could pass for another mount */
    while (!stopped && getline(&line, &room, f) > 0) {
        char* s = NULL; char* d = strtok_r(line, " ", &s); char* p = strtok_r(NULL, " ", &s); char* t = strtok_r(NULL, " ", &s); char* o = strtok_r(NULL, " ", &s);
        if (!d || !p || !t) continue;
        unescape(d); unescape(p); snprintf(source, sizeof(source), "%s", d); canonical(source, sizeof(source), t, o ? o : ""); stopped = visit(source, p, t, context);
    }
    if (!stopped && !feof(f)) mounts_read = false;   /* an error, not the end of the table */
    free(line); fclose(f); return stopped;
}
static void disk_of(const char* name, char* disk, size_t size) {   /* sdb1 -> sdb (the sysfs link names the parent) */
    char link[160], target[512]; snprintf(link, sizeof(link), "/sys/class/block/%s", name);
    ssize_t n = readlink(link, target, sizeof(target) - 1);
    if (n > 0) {
        target[n] = 0; char* last = strrchr(target, '/'); char part[200]; snprintf(part, sizeof(part), "/sys/class/block/%s/partition", name);
        if (last && !strcmp(last + 1, name) && !access(part, F_OK)) { *last = 0; char* parent = strrchr(target, '/'); if (parent) { snprintf(disk, size, "%s", parent + 1); return; } }
    }
    snprintf(disk, size, "%s", name);
}
/* The disks below a block device: its own and, through encryption, a volume group or a RAID (a dm device's slaves/, an md
 * array's md/dev-NAME), every disk under that. drive: nothing lies below that one. partial: there may be more (the kernel
 * names at most 8 slaves). */
struct disks { char name[24][64]; bool drive[24]; unsigned count; bool partial; };
static void disks_below(const char* name, struct disks* b, unsigned depth) {
    char disk[64]; disk_of(name, disk, sizeof(disk));
    for (unsigned i = 0; i < b->count; i++) if (!strcmp(b->name[i], disk)) return;
    if (b->count == sizeof(b->name) / sizeof(*b->name) || depth > 8) { b->partial = true; return; }
    unsigned at = b->count++, slaves = 0; snprintf(b->name[at], sizeof(b->name[at]), "%s", disk); b->drive[at] = true;
    for (int raid = 0; raid < 2; raid++) {
        char path[160]; snprintf(path, sizeof(path), "/sys/class/block/%s/%s", disk, raid ? "md" : "slaves"); DIR* d = opendir(path); struct dirent* e;
        while (d && (e = readdir(d))) {
            if (e->d_name[0] == '.' || (raid && strncmp(e->d_name, "dev-", 4))) continue;
            const char* member = e->d_name + (raid ? 4 : 0); b->drive[at] = false; if (!raid && ++slaves >= 8) b->partial = true;
            if (name_safe(member)) disks_below(member, b, depth + 1); else b->partial = true;
        }
        if (d) closedir(d);
    }
}
static bool has_disk(const struct disks* b, const char* disk) { for (unsigned i = 0; i < b->count; i++) if (!strcmp(b->name[i], disk)) return true; return false; }
static bool share_disk(const struct disks* a, const struct disks* b) { for (unsigned i = 0; i < a->count; i++) if (has_disk(b, a->name[i])) return true; return false; }
static bool dm_by_name(const char* want, char* name, size_t size) {   /* the dm-N of /dev/mapper/WANT */
    DIR* dir = opendir("/sys/class/block"); struct dirent* e; bool found = false;
    while (dir && !found && (e = readdir(dir))) { char n[96]; if (e->d_name[0] != '.' && dm_name_of(e->d_name, n, sizeof(n)) && !strcmp(n, want)) { snprintf(name, size, "%s", e->d_name); found = true; } }
    if (dir) closedir(dir);
    return found;
}
/* the drive under a block device: a dm device's first slave's disk */
static void drive_of(const char* name, char* out, size_t size, unsigned depth) {
    char dmname[96];
    if (depth < 4 && dm_name_of(name, dmname, sizeof(dmname))) {
        char path[160]; snprintf(path, sizeof(path), "/sys/class/block/%s/slaves", name); DIR* d = opendir(path); struct dirent* e;
        while (d && (e = readdir(d))) if (e->d_name[0] != '.' && name_safe(e->d_name)) { closedir(d); drive_of(e->d_name, out, size, depth + 1); return; }
        if (d) closedir(d);
    }
    disk_of(name, out, size);
}
struct sysmount { const struct disks* disks; bool root, found; };
static bool in_use_by_system(const char* source, const struct disks* disks, bool unknown) {   /* SOURCE (a /dev path) lies on one of the disks */
    char name[64], path[160]; struct disks own = {0};
    if (!strncmp(source, "/dev/mapper/", 12)) { if (!dm_by_name(source + 12, name, sizeof(name))) return unknown; } else snprintf(name, sizeof(name), "%s", source + 5);
    snprintf(path, sizeof(path), "/sys/class/block/%s", name); if (!name_safe(name) || access(path, F_OK)) return unknown;
    disks_below(name, &own, 0); return own.partial || share_disk(&own, disks);
}
static bool system_visit(const char* source, const char* point, const char* type, void* context) {
    (void)type; struct sysmount* s = context; bool root = !strcmp(point, "/"); s->root |= root;
    if (strncmp(source, "/dev/", 5) || media_point(point) || !strncmp(point, STATE_DIR "/", sizeof(STATE_DIR))) return false;
    return s->found = in_use_by_system(source, s->disks, root);   /* a root device that cannot be told: every disk may be it */
}
static bool swap_on(const struct disks* disks) {
    FILE* f = fopen("/proc/swaps", "re"); if (!f) return errno != ENOENT; char line[1024]; bool found = false;
    while (!found && fgets(line, sizeof(line), f)) { char path[512]; if (strncmp(line, "/dev/", 5) || sscanf(line, "%511s", path) != 1) continue; unescape(path); canonical(path, sizeof(path), "swap", ""); found = in_use_by_system(path, disks, false); }
    fclose(f); return found;
}
static bool holds_system(const struct disks* disks) {
    struct sysmount s = {disks, false, false}; each_mount(system_visit, &s);
    return s.found || !s.root || !mounts_read || disks->partial || swap_on(disks);
}
/* every drive below is on USB or removable: a volume that also lies on an internal disk is an internal one */
static bool all_removable(const struct disks* b) {
    for (unsigned i = 0; i < b->count; i++) if (b->drive[i]) {
        char bus[16], path[160], text[16]; uevent_value(b->name[i], "ID_BUS", bus, sizeof(bus)); snprintf(path, sizeof(path), "/sys/block/%s/removable", b->name[i]); read_attr(path, text, sizeof(text));
        if (strcmp(bus, "usb") && text[0] != '1') return false;
    }
    return b->count && !b->partial;
}
static const char* probe_type(const char* node) {   /* blkid's common cases, when the kernel's properties are empty */
    static unsigned char block[4096]; int fd = open(node, O_RDONLY | O_CLOEXEC); if (fd < 0) return NULL;
    const char* type = NULL;
    if (pread(fd, block, sizeof(block), 0) == (ssize_t)sizeof(block)) {
        if (!memcmp(block, "LUKS\xba\xbe", 6)) type = "crypto_LUKS";
        else if (!memcmp(block + 3, "EXFAT   ", 8)) type = "exfat";
        else if (!memcmp(block + 3, "NTFS    ", 8)) type = "ntfs";
        else if (block[510] == 0x55 && block[511] == 0xAA && (!memcmp(block + 54, "FAT", 3) || !memcmp(block + 82, "FAT32", 5))) type = "vfat";
        else if (block[1024 + 56] == 0x53 && block[1024 + 57] == 0xEF) type = "ext4";
        else { static unsigned char volume[2048]; if (pread(fd, volume, sizeof(volume), 32768) == (ssize_t)sizeof(volume) && volume[0] == 1 && !memcmp(volume + 1, "CD001", 5)) type = "iso9660"; }
    }
    close(fd); return type;
}
/* DEV argument -> device; false (with why) for names that are not plain block nodes or do not exist */
static bool lookup(const char* arg, struct dev* d, char* why, size_t size) {
    memset(d, 0, sizeof(*d));
    if (!strncmp(arg, "/dev/mapper/", 12)) {
        const char* want = arg + 12; if (!name_safe(want) || !strcmp(want, "control")) { snprintf(why, size, "not a device name"); return false; }
        if (!dm_by_name(want, d->name, sizeof(d->name))) { snprintf(why, size, "no such device"); return false; }
    } else {
        if (strncmp(arg, "/dev/", 5) || !name_safe(arg + 5) || strchr(arg + 5, '.')) { snprintf(why, size, "not a device name"); return false; }
        snprintf(d->name, sizeof(d->name), "%s", arg + 5);
        char path[160]; snprintf(path, sizeof(path), "/sys/class/block/%s", d->name);
        if (access(path, F_OK)) { snprintf(why, size, "no such device"); return false; }
    }
    char path[200], text[64];
    snprintf(path, sizeof(path), "/sys/class/block/%s/size", d->name); read_attr(path, text, sizeof(text)); d->bytes = strtoull(text, NULL, 10) * 512;
    snprintf(path, sizeof(path), "/sys/class/block/%s/partition", d->name); d->partition = !access(path, F_OK);
    d->dm = dm_name_of(d->name, d->mapper, sizeof(d->mapper));
    if (d->dm) { char m[96]; snprintf(m, sizeof(m), "%s", d->mapper); snprintf(d->node, sizeof(d->node), "/dev/mapper/%s", m); }
    else snprintf(d->node, sizeof(d->node), "/dev/%s", d->name);
    drive_of(d->name, d->disk, sizeof(d->disk), 0);
    uevent_value(d->disk, "ID_BUS", d->bus, sizeof(d->bus));
    struct disks below = {0}; disks_below(d->name, &below, 0); d->removable = all_removable(&below);
    if (!d->bus[0]) snprintf(d->bus, sizeof(d->bus), "%s", !strncmp(d->disk, "nvme", 4) ? "nvme" : !strncmp(d->disk, "loop", 4) ? "loop" : !strncmp(d->disk, "vd", 2) ? "virtio" : "ata");
    uevent_value(d->name, "ID_FS_TYPE", d->fstype, sizeof(d->fstype)); uevent_value(d->name, "ID_FS_LABEL", d->label, sizeof(d->label));
    uevent_value(d->name, "ID_FS_UUID", d->uuid, sizeof(d->uuid)); uevent_value(d->name, "ID_FS_USAGE", d->usage, sizeof(d->usage));
    if (!d->fstype[0] && d->bytes) { const char* t = probe_type(d->node); if (t) snprintf(d->fstype, sizeof(d->fstype), "%s", t); }
    d->luks = !strcmp(d->fstype, "crypto_LUKS");
    d->system = holds_system(&below);
    d->exists = true;
    return true;
}
struct find { const char* node; const char* point; char found[PATH_MAX]; char source[128]; char type[32]; };
static bool find_visit(const char* source, const char* point, const char* type, void* context) {
    struct find* f = context;
    if ((f->node && !strcmp(source, f->node)) || (f->point && !strcmp(point, f->point))) {
        snprintf(f->found, sizeof(f->found), "%s", point); snprintf(f->source, sizeof(f->source), "%s", source); snprintf(f->type, sizeof(f->type), "%s", type); return true;
    }
    return false;
}
static bool mounted(const char* node, char* point, size_t size) { struct find f = {node, NULL, "", "", ""}; if (!each_mount(find_visit, &f)) return false; if (point) snprintf(point, size, "%s", f.found); return true; }

/* ---------------------------------------------------------------- tools */
static bool tool(const char* name, char* path, size_t size) {
    static const char* const dirs[] = {"/usr/sbin/", "/sbin/", "/usr/bin/", "/bin/"};
    for (unsigned i = 0; i < 4; i++) { snprintf(path, size, "%s%s", dirs[i], name); if (!access(path, X_OK)) return true; }
    return false;
}
/* exit status; the last output line in tail; input (a passphrase) on stdin */
static int run_tool(char* const argv[], const char* input, char* tail, size_t tail_size) {
    int in[2], out[2]; if (pipe2(in, O_CLOEXEC)) return -1;
    if (pipe2(out, O_CLOEXEC)) { close(in[0]); close(in[1]); return -1; }
    pid_t pid = fork();
    if (pid < 0) { close(in[0]); close(in[1]); close(out[0]); close(out[1]); return -1; }
    if (!pid) {
        dup2(in[0], 0); dup2(out[1], 1); dup2(out[1], 2);
        char* env[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "LC_ALL=C.UTF-8", NULL};   /* names may have any letters */
        execve(argv[0], argv, env); _exit(127);
    }
    close(in[0]); close(out[1]);
    if (input) { size_t n = strlen(input); if (write(in[1], input, n) != (ssize_t)n) {} }
    close(in[1]);
    char buffer[8192]; size_t used = 0; ssize_t n;
    while ((n = read(out[0], buffer + used, sizeof(buffer) - 1 - used)) > 0) { used += (size_t)n; if (used > sizeof(buffer) - 512) { memmove(buffer, buffer + used - 1024, 1024); used = 1024; } }
    close(out[0]); buffer[used] = 0;
    int status = 0; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    while (used && (buffer[used - 1] == '\n' || buffer[used - 1] == ' ')) buffer[--used] = 0;
    char* last = strrchr(buffer, '\n'); snprintf(tail, tail_size, "%s", last ? last + 1 : buffer);
    for (char* p = tail; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* ---------------------------------------------------------------- authorization (nexus-polkitd) */
static bool broker(const char* line, char* reply, size_t size) {
    reply[0] = 0;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return false;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", BROKER);
    struct timeval tv = {15, 0}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t used = 0;
    if (!connect(s, (struct sockaddr*)&a, sizeof(a)) && write(s, line, strlen(line)) == (ssize_t)strlen(line))
        while (used + 1 < size) { ssize_t n = read(s, reply + used, size - 1 - used); if (n <= 0) break; used += (size_t)n; if (memchr(reply, '\n', used)) break; }
    close(s); reply[used] = 0; reply[strcspn(reply, "\n")] = 0;
    return used > 0;
}
/* 1 authorized, 0 authentication required, -1 denied (why). pid: the client; what the user allowed is remembered for that process */
static int authorize(unsigned uid, pid_t pid, const char* action, const char* password, char* why, size_t size) {
    if (uid == 0) return 1;
    char line[512], reply[128];
    if (password) snprintf(line, sizeof(line), "CHECK %u:%d %s %s\n", uid, (int)pid, action, password);
    else snprintf(line, sizeof(line), "QUERY %u:%d %s\n", uid, (int)pid, action);
    bool ok = broker(line, reply, sizeof(reply)); wipe(line, sizeof(line));
    if (!ok) { snprintf(why, size, "no-broker"); return -1; }
    if (!strcmp(reply, "AUTHORIZED")) return 1;
    if (!strcmp(reply, "CHALLENGE")) return 0;
    snprintf(why, size, "%s", !strncmp(reply, "DENIED ", 7) ? reply + 7 : "not-authorized");
    return -1;
}

/* ---------------------------------------------------------------- the request being served */
static int client = -1; static unsigned peer_uid; static pid_t peer_pid; static gid_t peer_gid; static char peer_name[64];
static const char* password; static const char* passphrase;
static char op[16], arg1[128];
static bool interactive; static char app_name[64];         /* the client waits while the user answers a dialog; its name */
static char sentence[200], agreed[200], wanted[128];       /* what this request does, what the user allowed, the action to ask for */
static void reply(const char* format, ...) __attribute__((format(printf, 1, 2)));
static void reply(const char* format, ...) {
    char text[1024]; va_list list; va_start(list, format); vsnprintf(text, sizeof(text), format, list); va_end(list);
    size_t n = strlen(text); if (n + 1 < sizeof(text)) { text[n++] = '\n'; text[n] = 0; }
    if (write(client, text, n) < 0) {}
    printf("[64] DISKD %s uid=%u dev=%s -> %s", op, peer_uid, arg1[0] ? arg1 : "-", text); fflush(stdout);
}
/* 1 go on; 0 replied (AUTH-REQUIRED / DENIED) */
static int gate(const char* action) {
    if (agreed[0] && strcmp(agreed, sentence)) { reply("BUSY the drive has changed while the password dialog was open"); return 0; }
    char why[96]; int a = authorize(peer_uid, peer_pid, action, password, why, sizeof(why));
    if (a == 1) return 1;
    if (a == 0 && interactive) { snprintf(wanted, sizeof(wanted), "%s", action); return 0; }   /* serve() asks once the drive's lock is free, then starts over */
    if (a == 0) reply("AUTH-REQUIRED %s", action); else reply("DENIED %s", why);
    return 0;
}
/* The request in words, for the dialog: "erase /dev/sdb1 (STICK, 16 GB) and format it as exFAT" */
static void describe(const struct dev* d, const char* type) {
    static const struct { const char* op; const char* what; } WORDS[] = {{"MOUNT", "mount"}, {"UNMOUNT", "unmount"}, {"EJECT", "eject"}, {"POWEROFF", "switch off"},
        {"FORMAT", "erase"}, {"LUKSFORMAT", "erase"}, {"PARTITION", "erase"}, {"CHECK", "check and repair"}, {"UNLOCK", "unlock"}, {"LOCK", "lock"}, {"HEALTH", "read the health data of"}};
    const char* what = op; for (unsigned i = 0; i < sizeof(WORDS) / sizeof(*WORDS); i++) if (!strcmp(WORDS[i].op, op)) what = WORDS[i].what;
    char model[64], name[80] = ""; uevent_value(d->disk, "ID_MODEL", model, sizeof(model));
    if (d->label[0] || model[0]) snprintf(name, sizeof(name), "%.30s, ", d->label[0] ? d->label : model);
    for (char* p = name; *p; p++) if ((unsigned char)*p < 32 || *p == 127 || *p == '"') *p = '_';
    unsigned long long mb = d->bytes / 1000000; char size[32]; snprintf(size, sizeof(size), mb < 10000 ? "%llu MB" : "%llu GB", mb < 10000 ? mb : (mb + 500) / 1000);
    const char* kind = !strcmp(type, "fat32") ? "FAT32" : !strcmp(type, "exfat") ? "exFAT" : "ext4";
    const char* after = !strcmp(op, "FORMAT") ? " and format it as " : !strcmp(op, "LUKSFORMAT") ? " and encrypt it, inside: " : !strcmp(op, "PARTITION") ? " and make a new partition table" : "";
    snprintf(sentence, sizeof(sentence), "%s %s (%s%s)%s%s", what, d->node, name, size, after, strstr(op, "FORMAT") ? kind : "");
}
/* Aurora's password dialog in the caller's session, as the caller, started by this service with a socket of its own: the
 * dialog hands the password to root only (aurora_authdialog.c). true: out holds it (or nothing, when none is needed);
 * false: the client has its answer. One dialog per user at a time; it ends with the client, or after two minutes. */
static bool ask_user(char* out, size_t size) {
    struct passwd* pw = getpwuid(peer_uid); char runtime[64], path[128], home[300], user[96], logname[96], xdg[96], trace[64], program[80]; struct stat st;
    snprintf(runtime, sizeof(runtime), "/run/user/%u", peer_uid); snprintf(path, sizeof(path), "%s/wayland-0", runtime);
    if (lstat(path, &st) || !S_ISSOCK(st.st_mode) || st.st_uid != peer_uid || access(AUTH_DIALOG, X_OK)) { reply("AUTH-REQUIRED %s", wanted); return false; }   /* no desktop session to ask in */
    snprintf(path, sizeof(path), STATE_DIR "/ask-%u", peer_uid); int one = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600), pair[2];
    if (one < 0 || flock(one, LOCK_EX | LOCK_NB)) { if (one >= 0) close(one); reply("BUSY another password dialog is open"); return false; }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) { close(one); reply("ERROR socketpair: %s", strerror(errno)); return false; }
    snprintf(program, sizeof(program), "%s", app_name[0] ? app_name : "A program"); const char* test = getenv("AURORA_UI_TRACE");
    snprintf(home, sizeof(home), "HOME=%s", pw ? pw->pw_dir : "/home/nexus"); snprintf(user, sizeof(user), "USER=%s", peer_name); snprintf(logname, sizeof(logname), "LOGNAME=%s", peer_name);
    snprintf(xdg, sizeof(xdg), "XDG_RUNTIME_DIR=%s", runtime); snprintf(trace, sizeof(trace), "AURORA_UI_TRACE=%s", test ? test : "0");
    char* env[] = {"PATH=/usr/bin:/bin", "LC_ALL=C.UTF-8", home, user, logname, xdg, "WAYLAND_DISPLAY=wayland-0", test ? trace : NULL, NULL};
    char* argv[] = {"aurora-app", "authenticate", wanted, "--app", program, "--description", sentence, "--passfd", "3", NULL};
    fflush(NULL); pid_t pid = fork();
    if (!pid) {
        int null = open("/dev/null", O_RDONLY); if (null >= 0) dup2(null, 0);
        if (pair[1] == 3 ? fcntl(3, F_SETFD, 0) != 0 : dup2(pair[1], 3) != 3) _exit(127);
        sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL); signal(SIGPIPE, SIG_DFL); setsid();
        if ((pw ? initgroups(pw->pw_name, pw->pw_gid) : setgroups(0, NULL)) || setresgid(peer_gid, peer_gid, peer_gid) || setresuid(peer_uid, peer_uid, peer_uid)) _exit(126);
        execve(AUTH_DIALOG, argv, env); _exit(127);
    }
    close(pair[1]); if (pid < 0) { close(pair[0]); close(one); reply("ERROR fork: %s", strerror(errno)); return false; }
    printf("[64] DISKD ASKS uid=%u action=%s: %s wants to %s\n", peer_uid, wanted, program, sentence); fflush(stdout);
    size_t used = 0; const char* why = NULL; struct timespec start, now; clock_gettime(CLOCK_MONOTONIC, &start);
    while (used + 1 < size) {
        clock_gettime(CLOCK_MONOTONIC, &now); long left = ANSWER_SECONDS * 1000 - ((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000);
        struct pollfd p[2] = {{pair[0], POLLIN, 0}, {client, 0, 0}}; if (left <= 0) { why = "DENIED no answer to the password dialog"; break; }
        int r = poll(p, 2, (int)left); if (r < 0 && errno != EINTR) { why = "ERROR poll"; break; }
        if (r <= 0) continue;
        if (p[1].revents & (POLLHUP | POLLERR | POLLNVAL)) { why = "DENIED cancelled"; break; }   /* the client has gone: nobody wants it any more */
        if (!p[0].revents) continue;
        ssize_t n = read(pair[0], out + used, size - 1 - used); if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(pair[0]); out[used] = 0; out[strcspn(out, "\n")] = 0;
    /* It is the user's process: it may be stopped, so the wait has an end. */
    int status = 0; pid_t got = 0; if (why) kill(pid, SIGKILL);
    for (int i = 0; i < 300 && !(got = waitpid(pid, &status, WNOHANG)); i++) usleep(10000);
    if (!got) { kill(pid, SIGKILL); while ((got = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {} }
    close(one); int code = got == pid && WIFEXITED(status) ? WEXITSTATUS(status) : 2;
    if (!why && code) why = code == 1 ? "DENIED cancelled" : code == 3 ? "DENIED not-authorized" : code == 4 ? "DENIED throttled" : "DENIED no-authentication-agent";
    if (why) { wipe(out, size); reply("%s", why); return false; }
    snprintf(agreed, sizeof(agreed), "%s", sentence); return true;
}
/* The system's own disk counts as internal even on USB: its other partitions may hold the boot files */
static const char* scoped(const char* base, const struct dev* d) { static char text[128]; snprintf(text, sizeof(text), A "%s%s", base, d->removable && !d->system ? "" : "-system"); return text; }
static bool own_point(const char* point) {   /* below /media/<peer>/ (or root) */
    if (peer_uid == 0) return true;
    char base[128]; int n = snprintf(base, sizeof(base), "/media/%s/", peer_name);
    return n > 0 && !strncmp(point, base, (size_t)n) && point[n] && !strchr(point + n, '/');
}
/* serialize operations on one drive: flock on /run/nexus-diskd/lock-<drive> (waits up to seconds). -1: still taken, -2: no lock */
static int lock_drive(const char* drive, unsigned seconds) {
    char path[160]; snprintf(path, sizeof(path), STATE_DIR "/lock-%s", drive);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600); if (fd < 0) return -2;
    for (unsigned i = 0; i < seconds * 10; i++) { if (!flock(fd, LOCK_EX | LOCK_NB)) return fd; if (errno != EWOULDBLOCK && errno != EINTR) { close(fd); return -2; } usleep(100000); }
    close(fd); return -1;
}

/* ---------------------------------------------------------------- operations */
static void volume_name(const struct dev* d, char* out, size_t size) {
    const char* from = d->label[0] ? d->label : d->uuid[0] ? d->uuid : "disk"; size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)from; *p && n + 1 < size && n < 64; p++) out[n++] = *p == '/' || *p < 32 || *p == 127 ? '_' : (char)*p;
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0; if (!n || !strcmp(out, ".") || !strcmp(out, "..")) snprintf(out, size, "disk");
}
static bool point_used(const char* point) { struct find f = {NULL, point, "", "", ""}; return each_mount(find_visit, &f); }
/* A FUSE driver (fuse2fs for ext2/3/4 - the kernel mounts ext4 only as its root - , ntfs-3g) run as root on the mount
 * point with nosuid,nodev, set once more on the mount whatever the driver made of that: a stick's set-user-ID root shell
 * must stay harmless. The mount is verified in /proc/self/mounts. */
static int fuse_mount(const char* name, const char* node, const char* point, const char* options, char* msg, size_t msize) {
    char helper[64], tail[256];
    if (!tool(name, helper, sizeof(helper))) { snprintf(msg, msize, "this file system needs %s (not installed)", name); return -1; }
    char* argv[] = {helper, (char*)node, (char*)point, "-o", (char*)options, NULL};
    int s = run_tool(argv, NULL, tail, sizeof(tail)); if (s) { snprintf(msg, msize, "%s: %s", name, tail); return -1; }
    struct find f = {NULL, point, "", "", ""};
    bool mounted_now = false; for (int i = 0; i < 50 && !(mounted_now = each_mount(find_visit, &f)); i++) usleep(100000);
    if (!mounted_now) { snprintf(msg, msize, "%s did not mount it", name); return -1; }
    if (mount(NULL, point, NULL, MS_REMOUNT | MS_BIND | MS_NOSUID | MS_NODEV, NULL)) {
        int e = errno; umount2(point, MNT_DETACH); snprintf(msg, msize, "cannot make it nosuid,nodev: %s", strerror(e)); return -1;
    }
    FILE* m = fopen("/proc/self/mounts", "re"); char line[1024]; bool safe = false;
    while (m && fgets(line, sizeof(line), m)) { char src[256], pt[512], type[64], opts[512]; if (sscanf(line, "%255s %511s %63s %511s", src, pt, type, opts) == 4) { unescape(pt); if (!strcmp(pt, point)) safe = strstr(opts, "nosuid") && strstr(opts, "nodev"); } }
    if (m) fclose(m);
    if (!safe) { umount2(point, MNT_DETACH); snprintf(msg, msize, "the mount is not nosuid,nodev"); return -1; }
    return 0;
}
/* A folder that only root changes: made when missing, a link refused, an older one of the user's taken back. FAT32 keeps no
 * owners (the kernel lets only root write below /media there). */
static bool root_folder(const char* path, gid_t gid, mode_t mode, char* msg, size_t msize) {
    if (mkdir(path, mode) && errno != EEXIST) { snprintf(msg, msize, "cannot create %s: %s", path, strerror(errno)); return false; }
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); struct stat st; struct statfs fs;
    bool ok = fd >= 0 && !fstat(fd, &st) && !fstatfs(fd, &fs);
    if (ok && fs.f_type != 0x4d44 && (st.st_uid || st.st_gid != gid || (st.st_mode & 07777) != mode)) ok = !fchown(fd, 0, gid) && !fchmod(fd, mode);
    if (!ok) snprintf(msg, msize, "%s is not a folder of the system: %s", path, strerror(errno));
    if (fd >= 0) close(fd);
    return ok;
}
static int mount_at(const struct dev* d, const char* base, char* point, size_t size, char* msg, size_t msize) {
    char name[80]; volume_name(d, name, sizeof(name)); bool chosen = false;
    for (int i = 0; i < 20 && !chosen; i++) {
        if (i) snprintf(point, size, "%s/%s%d", base, name, i); else snprintf(point, size, "%s/%s", base, name);
        struct stat st; if (!lstat(point, &st) && (!S_ISDIR(st.st_mode) || point_used(point) || rmdir(point))) continue;   /* a stale empty folder goes */
        chosen = !mkdir(point, 0700);
    }
    if (!chosen) { snprintf(msg, msize, "no free mount point in %s", base); return -1; }
    unsigned long flags = MS_NOSUID | MS_NODEV; char options[200] = ""; const char* type = d->fstype;   /* no owners on the disk: the masks keep everybody else out */
    if (!strcmp(type, "vfat")) snprintf(options, sizeof(options), "uid=%u,gid=%u,umask=0077,shortname=mixed,utf8,showexec,flush,errors=remount-ro", peer_uid, (unsigned)peer_gid);
    else if (!strcmp(type, "exfat")) snprintf(options, sizeof(options), "uid=%u,gid=%u,umask=0077,iocharset=utf8,errors=remount-ro", peer_uid, (unsigned)peer_gid);
    else if (!strcmp(type, "iso9660") || !strcmp(type, "udf")) { flags |= MS_RDONLY; snprintf(options, sizeof(options), "uid=%u,gid=%u,mode=0500,dmode=0500,iocharset=utf8", peer_uid, (unsigned)peer_gid); }
    else if (!strcmp(type, "ext4") || !strcmp(type, "ext3") || !strcmp(type, "ext2")) {   /* POSIX ownership on disk (take-ownership at format) */
        if (fuse_mount("fuse2fs", d->node, point, "allow_other,nosuid,nodev", msg, msize)) { rmdir(point); return -1; }
        return 0;
    } else if (!strcmp(type, "ntfs") || !strcmp(type, "ntfs3")) {
        snprintf(options, sizeof(options), "uid=%u,gid=%u,umask=0077,windows_names,allow_other,nosuid,nodev", peer_uid, (unsigned)peer_gid);
        if (fuse_mount("ntfs-3g", d->node, point, options, msg, msize)) { rmdir(point); return -1; }
        return 0;
    } else { rmdir(point); snprintf(msg, msize, "cannot mount a %s file system", type[0] ? type : "unknown"); return -1; }
    if (mount(d->node, point, type, flags, options[0] ? options : NULL)) { int e = errno; rmdir(point); snprintf(msg, msize, "%s", strerror(e)); return -1; }
    return 0;
}
static int mount_volume(const struct dev* d, char* point, size_t size, char* msg, size_t msize) {
    char base[128]; snprintf(base, sizeof(base), "/media/%s", peer_name);
    if (!root_folder("/media", 0, 0755, msg, msize) || !root_folder(base, peer_gid, 0750, msg, msize)) return -1;
    int points = lock_drive("mount-points", 20); if (points < 0) { snprintf(msg, msize, "another volume is being mounted"); return -1; }   /* two sticks with one name */
    int result = mount_at(d, base, point, size, msg, msize); close(points); return result;
}
/* After a FUSE volume is unmounted its daemon still writes (fuse2fs marks the file system clean on DESTROY) and then
 * exits: wait for that (at most 10 s), so a power-off or the next mount of the partition sees a clean file system. */
static void fuse_settle(const char* point) {
    for (int round = 0; round < 100; round++) {
        bool busy = false; DIR* proc = opendir("/proc"); struct dirent* e;
        while (proc && !busy && (e = readdir(proc))) {
            if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
            char path[64], comm[32] = "", cmd[1024]; snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name); read_attr(path, comm, sizeof(comm));
            if (strcmp(comm, "fuse2fs") && strcmp(comm, "ntfs-3g")) continue;
            snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
            int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) continue;
            ssize_t n = read(fd, cmd, sizeof(cmd) - 1); close(fd); if (n <= 0) continue; cmd[n] = 0;
            for (ssize_t i = 0; i < n; i += (ssize_t)strlen(cmd + i) + 1) if (!strcmp(cmd + i, point)) busy = true;
        }
        if (proc) closedir(proc);
        if (!busy) return;
        usleep(100000);
    }
    printf("[64] DISKD the FUSE daemon of %s did not exit in 10 s\n", point); fflush(stdout);
}
/* every mount of one node: unmounted (own ones, or all when others_ok); 0 / -1 (msg) */
static int unmount_node(const char* node, bool others_ok, char* msg, size_t msize) {
    for (int guard = 0; guard < 16; guard++) {
        char point[PATH_MAX]; if (!mounted(node, point, sizeof(point))) { if (mounts_read) return 0; snprintf(msg, msize, "the mounts cannot be read"); return -1; }
        if (!media_point(point)) { snprintf(msg, msize, "%s is in use by the system (%s)", node, point); return -1; }
        if (!others_ok && !own_point(point)) { snprintf(msg, msize, "%s is mounted by another user", point); return -1; }
        sync();
        if (umount2(point, 0)) { snprintf(msg, msize, "%s is in use (%s)", point, strerror(errno)); return -1; }
        fuse_settle(point); rmdir(point);
        printf("[64] DISKD unmounted %s from %s\n", node, point); fflush(stdout);
    }
    snprintf(msg, msize, "%s: too many mounts", node); return -1;
}
/* The block devices on DRIVE (a disk, or an unlocked volume): itself, its partitions, and what encryption, a volume group or
 * a RAID puts on top of any of them. -1: more than fit. */
#define VOLUMES_MAX 160
static int volumes_of(const char* drive, char names[VOLUMES_MAX][64]) {
    int n = 0; DIR* dir = opendir("/sys/class/block"); struct dirent* e; if (!dir) return -1;
    while (n >= 0 && (e = readdir(dir))) {
        if (e->d_name[0] == '.' || !name_safe(e->d_name)) continue;
        struct disks below = {0}; disks_below(e->d_name, &below, 0);
        if (!has_disk(&below, drive)) continue;
        if (n == VOLUMES_MAX) n = -1; else snprintf(names[n++], 64, "%s", e->d_name);
    }
    closedir(dir); return n;
}
static long unlocked_by(const char* mapper);
static bool foreign_visit(const char* source, const char* point, const char* type, void* context) { (void)type; return !strcmp(source, (const char*)context) && !own_point(point); }
/* The caller may take the drive's volumes away: another user's mount or unlocked volume on it needs its own authorization */
static bool gate_others(const char* drive) {
    static char names[VOLUMES_MAX][64]; int n = volumes_of(drive, names); bool mounts = n < 0, unlocks = n < 0;
    for (int i = 0; i < n; i++) {
        char node[160], mapper[96]; bool dm = dm_name_of(names[i], mapper, sizeof(mapper)); snprintf(node, sizeof(node), dm ? "/dev/mapper/%s" : "/dev/%s", dm ? mapper : names[i]);
        if (each_mount(foreign_visit, node)) mounts = true;
        if (dm && peer_uid && unlocked_by(mapper) != (long)peer_uid) unlocks = true;
    }
    return (!mounts || gate(A "filesystem-unmount-others")) && (!unlocks || gate(A "encrypted-lock-others"));
}
static int close_mapping(const char* mapper, char* msg, size_t msize) {
    char path[64], tail[256], record[200]; if (!tool("cryptsetup", path, sizeof(path))) { snprintf(msg, msize, "/dev/mapper/%s is open and cryptsetup is not installed", mapper); return -1; }
    char* a[] = {path, "close", (char*)mapper, NULL}; if (run_tool(a, NULL, tail, sizeof(tail))) { snprintf(msg, msize, "cannot close /dev/mapper/%s: %s", mapper, tail); return -1; }
    snprintf(record, sizeof(record), STATE_DIR "/unlocked/%s", mapper); unlink(record); return 0;
}
/* Unmounts everything on DRIVE and closes the encrypted volumes on it, the uppermost first (one that another still uses is
 * tried again in the next round), then DRIVE itself when it is one. */
static int release_drive(const char* drive, char* msg, size_t msize) {
    static char names[VOLUMES_MAX][64]; char mapper[96], node[160], disk[64]; bool open = true; int n = 0;
    for (int round = 0; round < 6 && open; round++) {
        if ((n = volumes_of(drive, names)) < 0) { snprintf(msg, msize, "the volumes on %s cannot be listed", drive); return -1; }
        open = false;
        for (int i = 0; i < n; i++) if (dm_name_of(names[i], mapper, sizeof(mapper))) {
            snprintf(node, sizeof(node), "/dev/mapper/%s", mapper); if (unmount_node(node, true, msg, msize)) return -1;
            if (close_mapping(mapper, msg, msize)) open = true;
        }
    }
    if (open) return -1;
    for (int i = 0; i < n; i++) if (!dm_name_of(names[i], mapper, sizeof(mapper))) {
        disk_of(names[i], disk, sizeof(disk)); if (strcmp(disk, drive) && !strncmp(names[i], "md", 2)) { snprintf(msg, msize, "the RAID %s uses this drive: stop it first", names[i]); return -1; }
        snprintf(node, sizeof(node), "/dev/%s", names[i]); if (unmount_node(node, true, msg, msize)) return -1;
    }
    return 0;
}
/* Nothing holds the device any more: the kernel refuses an exclusive open while a mount, a mapping, a RAID or swap uses it */
static bool device_free(const char* node, char* msg, size_t msize) {
    for (int i = 0; i < 30; i++) {
        int fd = open(node, O_RDONLY | O_EXCL | O_CLOEXEC); if (fd >= 0) { close(fd); return true; }
        if (errno != EBUSY) { snprintf(msg, msize, "%s: %s", node, strerror(errno)); return false; }
        usleep(100000);
    }
    snprintf(msg, msize, "%s is in use (a volume group, a RAID or another encrypted volume is open on it)", node); return false;
}
static bool partition_node(const char* drive, unsigned number, char* out, size_t size) {   /* waits for the kernel's rescan */
    size_t n = strlen(drive); bool digit = n && isdigit((unsigned char)drive[n - 1]);
    snprintf(out, size, "/dev/%s%s%u", drive, digit ? "p" : "", number);
    char sys[160]; snprintf(sys, sizeof(sys), "/sys/class/block/%s%s%u", drive, digit ? "p" : "", number);
    for (int i = 0; i < 100; i++) { if (!access(out, F_OK) && !access(sys, F_OK)) return true; usleep(100000); }
    return false;
}
static int new_table(const char* drive, const char* scheme, const char* kind, char* part, size_t psize, char* msg, size_t msize) {
    char path[64], node[96], tail[512]; snprintf(node, sizeof(node), "/dev/%s", drive);
    if (!tool("sfdisk", path, sizeof(path))) { snprintf(msg, msize, "sfdisk is not installed"); return -1; }
    const char* type = !strcmp(scheme, "gpt") ? (!strcmp(kind, "linux") ? "0FC63DAF-8483-4772-8E79-3D69D8477DE4" : "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")
                                              : (!strcmp(kind, "linux") ? "83" : !strcmp(kind, "exfat") ? "7" : "c");
    char script[160]; snprintf(script, sizeof(script), "label: %s\n,,%s\n", scheme, type);
    char* a[] = {path, "--wipe", "always", "--wipe-partitions", "always", "-q", node, NULL};
    if (run_tool(a, script, tail, sizeof(tail))) { snprintf(msg, msize, "sfdisk: %s", tail); return -1; }
    if (!partition_node(drive, 1, part, psize)) { snprintf(msg, msize, "the new partition did not appear"); return -1; }
    printf("[64] DISKD PARTITIONED dev=%s scheme=%s part=%s\n", node, scheme, part); fflush(stdout);
    return 0;
}
static int mkfs(const char* node, const char* type, const char* label, char* msg, size_t msize) {
    char path[64], tail[512]; int s;
    if (!strcmp(type, "fat32")) { if (!tool("mkfs.fat", path, sizeof(path))) { snprintf(msg, msize, "mkfs.fat is not installed"); return -1; }
        char* a[] = {path, "-F", "32", "-n", (char*)label, (char*)node, NULL}; s = run_tool(a, NULL, tail, sizeof(tail)); }
    else if (!strcmp(type, "exfat")) { if (!tool("mkfs.exfat", path, sizeof(path))) { snprintf(msg, msize, "mkfs.exfat is not installed"); return -1; }
        char* a[] = {path, "-L", (char*)label, (char*)node, NULL}; s = run_tool(a, NULL, tail, sizeof(tail)); }
    else { if (!tool("mkfs.ext4", path, sizeof(path))) { snprintf(msg, msize, "mkfs.ext4 is not installed"); return -1; }
        char* a[] = {path, "-F", "-q", "-L", (char*)label, (char*)node, NULL}; s = run_tool(a, NULL, tail, sizeof(tail)); }
    if (s) { snprintf(msg, msize, "mkfs: %s", tail); return -1; }
    printf("[64] DISKD FORMATTED dev=%s type=%s label=%s\n", node, type, label); fflush(stdout);
    return 0;
}
/* udisks' take-ownership: a fresh ext4 root directory belongs to the caller */
static void take_ownership(const char* node) {
    if (!peer_uid) return;
    char point[96], msg[200]; snprintf(point, sizeof(point), STATE_DIR "/own-%d", (int)getpid()); mkdir(point, 0700);
    if (!fuse_mount("fuse2fs", node, point, "nosuid,nodev", msg, sizeof(msg))) { if (chown(point, peer_uid, peer_gid) || chmod(point, 0755)) {} sync(); if (!umount2(point, 0)) fuse_settle(point); }
    else { printf("[64] DISKD take-ownership of %s: %s\n", node, msg); fflush(stdout); }
    rmdir(point);
}
static void record_unlock(const char* mapper) {
    mkdir(STATE_DIR "/unlocked", 0700); char path[200]; snprintf(path, sizeof(path), STATE_DIR "/unlocked/%s", mapper);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600); if (fd < 0) return;
    char text[24]; int n = snprintf(text, sizeof(text), "%u\n", peer_uid); if (write(fd, text, (size_t)n) != n) {} close(fd);
}
static long unlocked_by(const char* mapper) {
    char path[200], text[24]; snprintf(path, sizeof(path), STATE_DIR "/unlocked/%s", mapper); read_attr(path, text, sizeof(text));
    if (!text[0]) return -1; char* end; long v = strtol(text, &end, 10); return *end ? -1 : v;
}
static int luks_open(const char* node, const char* name, char* msg, size_t msize) {
    char path[64], tail[256];
    if (!tool("cryptsetup", path, sizeof(path))) { snprintf(msg, msize, "cryptsetup is not installed"); return -1; }
    char* a[] = {path, "open", "--type", "luks", "--key-file=-", (char*)node, (char*)name, NULL};
    int s = run_tool(a, passphrase, tail, sizeof(tail));
    if (s) { snprintf(msg, msize, "%s", s == 2 ? "wrong passphrase" : tail); return -1; }
    record_unlock(name);
    return 0;
}
static void op_health(const struct dev* d) {
    if (strncmp(d->disk, "nvme", 4)) { reply("UNSUPPORTED %s reports no health data (NVMe drives do)", d->disk); return; }
    char node[96]; snprintf(node, sizeof(node), "/dev/%s", d->disk);
    int fd = open(node, O_RDONLY | O_CLOEXEC); if (fd < 0) { reply("ERROR %s: %s", node, strerror(errno)); return; }
    struct { uint8_t opcode, flags; uint16_t rsvd1; uint32_t nsid, cdw2, cdw3; uint64_t metadata, addr; uint32_t metadata_len, data_len, cdw10, cdw11, cdw12, cdw13, cdw14, cdw15, timeout_ms, result; } cmd;
    static uint8_t log[512], id[4096];
    memset(&cmd, 0, sizeof(cmd)); cmd.opcode = 0x02; cmd.nsid = 0xFFFFFFFF; cmd.addr = (uint64_t)(uintptr_t)log; cmd.data_len = sizeof(log); cmd.cdw10 = 0x02 | (uint32_t)(sizeof(log) / 4 - 1) << 16;
    int r = ioctl(fd, 0xC0484E41, &cmd);
    memset(&cmd, 0, sizeof(cmd)); cmd.opcode = 0x06; cmd.addr = (uint64_t)(uintptr_t)id; cmd.data_len = sizeof(id); cmd.cdw10 = 1;   /* Identify Controller */
    int r2 = ioctl(fd, 0xC0484E41, &cmd);
    close(fd);
    if (r) { reply("UNSUPPORTED the health log could not be read (%s)", r < 0 ? strerror(errno) : "command error"); return; }
    char model[41] = "?"; if (!r2) { memcpy(model, id + 24, 40); model[40] = 0; for (int i = 39; i >= 0 && (model[i] == ' ' || !model[i]); i--) model[i] = 0; for (char* p = model; *p; p++) if (*p == ' ') *p = '_'; }
    uint64_t v[2]; memcpy(&v[0], log + 32, 8); memcpy(&v[1], log + 48, 8);   /* data units read/written: low 64 bits of the 128-bit counters */
    uint64_t cycles, hours, unsafe, media; memcpy(&cycles, log + 112, 8); memcpy(&hours, log + 128, 8); memcpy(&unsafe, log + 144, 8); memcpy(&media, log + 160, 8);
    unsigned kelvin = log[1] | log[2] << 8, warning = log[0];
    reply("OK model=%s assessment=%s critical_warning=0x%02x temperature_c=%d available_spare=%u%% spare_threshold=%u%% percentage_used=%u%% "
          "data_units_read=%llu data_units_written=%llu power_cycles=%llu power_on_hours=%llu unsafe_shutdowns=%llu media_errors=%llu",
          model, warning ? "FAILING" : "PASSED", warning, (int)kelvin - 273, log[3], log[4], log[5], (unsigned long long)v[0], (unsigned long long)v[1],
          (unsigned long long)cycles, (unsigned long long)hours, (unsigned long long)unsafe, (unsigned long long)media);
}
static void list_devices(void) {
    DIR* dir = opendir("/sys/class/block"); struct dirent* e; char line[2048];
    while (dir && (e = readdir(dir))) {
        if (e->d_name[0] == '.' || !name_safe(e->d_name) || !strncmp(e->d_name, "ram", 3) || !strncmp(e->d_name, "zram", 4)) continue;
        struct dev d; char why[64], node[128]; snprintf(node, sizeof(node), "/dev/%s", e->d_name);
        if (!lookup(node, &d, why, sizeof(why)) || !d.bytes) continue;
        char point[PATH_MAX] = ""; mounted(d.node, point, sizeof(point));
        char label[200] = ""; size_t k = 0; for (const char* p = d.label; *p && k + 4 < sizeof(label); p++) { unsigned char c = (unsigned char)*p; if (c <= ' ' || c == '%' || c == '=' || c >= 127) k += (size_t)snprintf(label + k, sizeof(label) - k, "%%%02X", c); else label[k++] = (char)c; } label[k] = 0;
        char pt[600] = ""; k = 0; for (const char* p = point; *p && k + 4 < sizeof(pt); p++) { unsigned char c = (unsigned char)*p; if (c <= ' ' || c == '%' || c == '=' || c >= 127) k += (size_t)snprintf(pt + k, sizeof(pt) - k, "%%%02X", c); else pt[k++] = (char)c; } pt[k] = 0;
        char model[96] = "", text[96]; char path[200]; snprintf(path, sizeof(path), "/sys/block/%s/device/model", d.disk); read_attr(path, text, sizeof(text));
        k = 0; for (const char* p = text; *p && k + 1 < sizeof(model); p++) model[k++] = *p == ' ' ? '_' : *p; model[k] = 0;
        int n = snprintf(line, sizeof(line), "name=%s node=%s drive=%s part=%d dm=%d size=%llu bus=%s removable=%d system=%d fstype=%s label=%s uuid=%s mount=%s model=%s\n",
                         d.name, d.node, d.disk, d.partition, d.dm, d.bytes, d.bus, d.removable, d.system, d.fstype[0] ? d.fstype : "-", label[0] ? label : "-",
                         d.uuid[0] ? d.uuid : "-", pt[0] ? pt : "-", model[0] ? model : "-");
        if (n > 0 && (size_t)n < sizeof(line) && write(client, line, (size_t)n) < 0) break;
    }
    if (dir) closedir(dir);
    if (write(client, "END\n", 4) < 0) {}
}

/* ---------------------------------------------------------------- one request */
static int read_request(int c, char* buffer, size_t size) {   /* until EOF / the client's shutdown, 4 KiB, 5 s; NUL refused */
    size_t used = 0; struct timespec start; clock_gettime(CLOCK_MONOTONIC, &start);
    while (used + 1 < size) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        int left = 5000 - (int)((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000);
        if (left <= 0) return -ETIMEDOUT;
        struct pollfd p = {c, POLLIN, 0}; if (poll(&p, 1, left) <= 0) return -ETIMEDOUT;
        ssize_t n = read(c, buffer + used, size - 1 - used);
        if (n < 0) { if (errno == EINTR) continue; return -errno; }
        if (n == 0) break;
        if (memchr(buffer + used, 0, (size_t)n)) return -EINVAL;
        used += (size_t)n;
    }
    if (used + 1 >= size) return -E2BIG;
    buffer[used] = 0; return (int)used;
}
/* the device a request names: DEV, the one mounted at POINT, or LOCK's NAME. 1 found, 0 answered already, 2 a mount without one */
static int target_of(const char* point, struct dev* d) {
    char why[96], node[160]; struct find f = {NULL, point, "", "", ""};
    if (point) {
        if (!each_mount(find_visit, &f)) { reply("ERROR %s is not mounted", point); return 0; }
        return lookup(f.source, d, why, sizeof(why)) ? 1 : 2;   /* 2: a FUSE program's, or its device is gone */
    }
    if (!strcmp(op, "LOCK") && strncmp(arg1, "/dev/", 5) && name_safe(arg1)) snprintf(node, sizeof(node), "/dev/mapper/%s", arg1); else snprintf(node, sizeof(node), "%s", arg1);
    if (lookup(node, d, why, sizeof(why))) return 1;
    reply("INVALID %s", why); return 0;
}
static bool readable(const char* node) {   /* an unlocked volume whose drive was pulled out cannot be read any more */
    static unsigned char block[4096] __attribute__((aligned(4096))); int fd = open(node, O_RDONLY | O_DIRECT | O_CLOEXEC); if (fd < 0) return false;
    bool ok = pread(fd, block, sizeof(block), 0) == (ssize_t)sizeof(block); close(fd); return ok;
}
static void handle(const char* first);
static void serve(int c) {
    static char request[DISKD_REQUEST_MAX], answer[256];
    client = c;
    struct ucred peer; socklen_t len = sizeof(peer);
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &peer, &len)) return;
    peer_uid = peer.uid; peer_pid = peer.pid; struct passwd* pw = getpwuid(peer.uid);
    peer_gid = pw ? pw->pw_gid : peer.gid; snprintf(peer_name, sizeof(peer_name), "%s", pw ? pw->pw_name : peer.uid == 1000 ? "nexus" : "");
    snprintf(op, sizeof(op), "request"); arg1[0] = 0;
    int got = read_request(c, request, sizeof(request));
    if (got < 0) { reply("INVALID %s", got == -E2BIG ? "request too large" : got == -ETIMEDOUT ? "timeout" : "malformed"); return; }
    /* lines: the request, then INTERACTIVE / AUTH / KEY */
    char* save = NULL; char* first = strtok_r(request, "\n", &save);
    password = passphrase = NULL; interactive = false; app_name[0] = agreed[0] = 0;
    for (char* l = strtok_r(NULL, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        size_t n = strlen(l); if (n && l[n - 1] == '\r') l[--n] = 0;
        if (!strncmp(l, "AUTH ", 5) && !password) password = l + 5;
        else if (!strncmp(l, "KEY ", 4) && !passphrase) passphrase = l + 4;
        else if (!strncmp(l, "INTERACTIVE", 11) && (!l[11] || l[11] == ' ')) { interactive = true; snprintf(app_name, sizeof(app_name), "%s", l[11] ? l + 12 : ""); }
        else if (n) { reply("INVALID unexpected line"); goto done; }
    }
    if (password && !password[0]) password = NULL;
    for (char* p = app_name; *p; p++) if ((unsigned char)*p < 32 || *p == 127) *p = ' ';
    if (!first) { reply("INVALID empty"); goto done; }
    { size_t n = strlen(first); if (n && first[n - 1] == '\r') first[n - 1] = 0; }
    for (const char* p = first; *p; p++) if ((unsigned char)*p < 32) { reply("INVALID control characters"); goto done; }
    for (int round = 0;; round++) {   /* a request the user has to allow first ends without an answer: ask, then start over, for the state may be another one now */
        wanted[0] = 0; handle(first); if (!wanted[0]) break;
        if (round) { reply("DENIED not-authorized"); break; }
        if (!ask_user(answer, sizeof(answer))) break;
        password = answer[0] ? answer : NULL;   /* (none: the broker needed no password) */
    }
done:
    wipe(request, sizeof(request)); wipe(answer, sizeof(answer)); password = passphrase = NULL;
}
/* Mounts that left with their drive in the last minute: the desktop asks DETACH when it hears of the removal, maybe after
 * this service did it, and warns only when the drive had not been ejected before. */
static struct { char point[PATH_MAX]; time_t when; } pulled[8];
static time_t seconds_now(void) { struct timespec t; clock_gettime(CLOCK_BOOTTIME, &t); return t.tv_sec; }
static void pulled_note(const char* point) {
    unsigned oldest = 0; for (unsigned i = 1; i < 8; i++) if (pulled[i].when < pulled[oldest].when) oldest = i;
    snprintf(pulled[oldest].point, sizeof(pulled[oldest].point), "%s", point); pulled[oldest].when = seconds_now() + 1;
}
static bool was_pulled(const char* point) {
    for (unsigned i = 0; i < 8; i++) if (pulled[i].when && seconds_now() - pulled[i].when < 60 && !strcmp(pulled[i].point, point)) return true;
    return false;
}
static void handle(const char* first) {
    char a2[32] = "", a3[64] = ""; int fields = sscanf(first, "%15s %127s %31s %63s", op, arg1, a2, a3); snprintf(sentence, sizeof(sentence), "perform %s", op);
    if (fields < 1) { reply("INVALID empty"); return; }
    if (!peer_name[0]) { reply("DENIED unknown-user"); return; }
    if (!strcmp(op, "PING")) { reply("OK nexus-diskd 1"); return; }
    if (!strcmp(op, "LIST")) { list_devices(); return; }
    if (fields < 2) { reply("INVALID missing device"); return; }
    if (!strcmp(op, "AUTOMOUNT")) {   /* from here on this is MOUNT, asked by the user who has the screen */
        if (peer_pid != 1) { reply("DENIED only the desktop can ask for another user"); return; }
        char* end; errno = 0; unsigned long uid = strtoul(a2, &end, 10); if (fields != 3 || a2[0] < '0' || a2[0] > '9' || *end || errno) { reply("INVALID usage: AUTOMOUNT DEV UID"); return; }
        long seat = prctl(PR_NEXUS_SEAT, 0, 0, 0, 0); if (seat < 0 || uid != (unsigned long)seat) { reply("DENIED user %lu does not have the screen", uid); return; }
        struct passwd* pw = getpwuid((uid_t)uid); if (!pw) { reply("DENIED unknown-user"); return; }
        peer_uid = pw->pw_uid; peer_gid = pw->pw_gid; snprintf(peer_name, sizeof(peer_name), "%s", pw->pw_name); snprintf(op, sizeof(op), "MOUNT");
    }
    /* LABEL may contain spaces: the rest of the line after the type */
    const char* label_text = a3;
    if (fields >= 4) { const char* p = first; for (int f = 0; f < 3; f++) { while (*p && *p != ' ') p++; while (*p == ' ') p++; } label_text = p; }
    /* a mount POINT is the rest of the line: volume names have spaces */
    const char* point_arg = NULL; bool detach = !strcmp(op, "DETACH");
    if (detach || !strcmp(op, "UNMOUNT")) { const char* p = first; while (*p && *p != ' ') p++; while (*p == ' ') p++; if (detach || strncmp(p, "/dev/", 5)) point_arg = p; }
    if (point_arg && !media_point(point_arg)) { reply(point_arg[0] == '/' ? "DENIED not-a-removable-media-mount" : "INVALID not a mount point"); return; }
    if (point_arg) snprintf(sentence, sizeof(sentence), "unmount %.100s", point_arg);
    if (detach) {   /* a mount whose device left: lazily unmounted (the owner, or root) */
        struct find f = {NULL, point_arg, "", "", ""};
        if (!each_mount(find_visit, &f)) { reply(own_point(point_arg) && was_pulled(point_arg) ? "OK detached" : "OK not mounted"); return; }
        if (!own_point(point_arg) && !gate(A "filesystem-unmount-others")) return;
        struct stat st; if (!strncmp(f.source, "/dev/", 5) && !stat(f.source, &st)) { reply("INVALID the device is still present: use UNMOUNT"); return; }
        if (umount2(point_arg, MNT_DETACH)) { reply("ERROR %s", strerror(errno)); return; }
        rmdir(point_arg); reply("OK detached"); return;
    }
    struct dev d; int kind = target_of(point_arg, &d); if (!kind) return;
    if (kind == 2) {   /* a mount that is no block device's: only the point itself */
        if (!own_point(point_arg) && !gate(A "filesystem-unmount-others")) return;
        if (umount2(point_arg, 0)) { reply("ERROR %s is in use (%s)", point_arg, strerror(errno)); return; }
        fuse_settle(point_arg); rmdir(point_arg); reply("OK"); return;
    }
    char locked[64]; snprintf(locked, sizeof(locked), "%s", d.disk);
    int lock = lock_drive(locked, !strcmp(op, "FORMAT") || !strcmp(op, "LUKSFORMAT") || !strcmp(op, "PARTITION") || !strcmp(op, "CHECK") ? 2 : 15);
    if (lock == -1) { reply("BUSY another operation is running on %s", locked); return; }
    if (lock < 0) { reply("ERROR %s cannot be locked: %s", locked, strerror(errno)); return; }
    /* While it waited the disk may have been changed, mounted by the system or replaced: only what is true now counts. */
    kind = target_of(point_arg, &d); if (!kind) goto unlock;
    if (kind == 2 || strcmp(d.disk, locked)) { reply("BUSY %s has changed", arg1); goto unlock; }
    if (!point_arg) describe(&d, a2);
    char msg[512] = "";
    if (!strcmp(op, "MOUNT")) {
        char point[PATH_MAX];
        if (mounted(d.node, point, sizeof(point))) { if (own_point(point)) reply("OK %s", point); else reply("ERROR already mounted at %s", point); goto unlock; }
        if (d.luks) { reply("ERROR %s is encrypted: unlock it first", d.node); goto unlock; }
        if (!d.fstype[0] || (d.usage[0] && strcmp(d.usage, "filesystem"))) { reply("ERROR %s has no file system", d.node); goto unlock; }
        bool foreign = d.dm && peer_uid && unlocked_by(d.mapper) != (long)peer_uid;   /* another user's passphrase opened it */
        if (!gate(foreign ? A "filesystem-mount-system" : scoped("filesystem-mount", &d))) goto unlock;
        if (mount_volume(&d, point, sizeof(point), msg, sizeof(msg))) reply("ERROR %s", msg); else reply("OK %s", point);
    } else if (!strcmp(op, "UNMOUNT")) {
        char point[PATH_MAX]; const char* where = point_arg ? point_arg : point;
        if (!point_arg && !mounted(d.node, point, sizeof(point))) { reply("ERROR %s is not mounted", d.node); goto unlock; }
        if (!media_point(where)) { reply("DENIED not-a-removable-media-mount"); goto unlock; }
        bool own = own_point(where);
        if (!own && !gate(A "filesystem-unmount-others")) goto unlock;
        sync();
        if (umount2(where, 0)) { reply("ERROR %s is in use (%s)", where, strerror(errno)); goto unlock; }
        fuse_settle(where); rmdir(where);
        reply("OK");
    } else if (!strcmp(op, "EJECT") || !strcmp(op, "POWEROFF")) {
        bool poweroff = op[0] == 'P';
        if (d.system) { reply("DENIED this disk holds the running system"); goto unlock; }
        if (!gate(scoped(poweroff ? "power-off-drive" : "eject-media", &d)) || !gate_others(d.disk)) goto unlock;
        if (release_drive(d.disk, msg, sizeof(msg))) { reply("ERROR %s", msg); goto unlock; }
        sync();
        char node[96]; snprintf(node, sizeof(node), "/dev/%s", d.disk);
        int fd = open(node, O_RDONLY | O_NONBLOCK | O_CLOEXEC); int error = fd < 0 || ioctl(fd, CDROMEJECT, 0) ? errno : 0; if (fd >= 0) close(fd);
        if (error) { reply("OK unmounted; the drive could not be stopped (%s) but is safe to remove", strerror(error)); goto unlock; }
        if (poweroff) { char sys[160]; snprintf(sys, sizeof(sys), "/sys/class/block/%s", d.disk); for (int i = 0; i < 50 && !access(sys, F_OK); i++) usleep(100000);
            reply(access(sys, F_OK) ? "OK powered off" : "OK stopped; it can be removed"); }
        else reply("OK ejected");
    } else if (!strcmp(op, "FORMAT") || !strcmp(op, "LUKSFORMAT") || !strcmp(op, "PARTITION")) {
        bool luks = op[0] == 'L', partition_only = op[0] == 'P';
        if (partition_only ? (fields < 3 || (strcmp(a2, "gpt") && strcmp(a2, "dos"))) : (fields < 3 || (strcmp(a2, "fat32") && strcmp(a2, "exfat") && strcmp(a2, "ext4")))) {
            reply(partition_only ? "INVALID usage: PARTITION DEV gpt|dos" : "INVALID usage: %s DEV fat32|exfat|ext4 LABEL", op); goto unlock; }
        char clean[DISKD_LABEL_MAX] = ""; if (!partition_only && !diskd_label(fields >= 4 ? label_text : "", a2, clean, sizeof(clean))) { reply("INVALID the name has characters or a length this format does not allow"); goto unlock; }
        if (luks && (!passphrase || strlen(passphrase) < 8 || strlen(passphrase) > 255)) { reply("INVALID the passphrase must have 8 to 255 characters"); goto unlock; }
        if (partition_only && d.partition) { reply("INVALID PARTITION needs a whole disk"); goto unlock; }
        if (d.system) { reply("DENIED this disk holds the running system"); goto unlock; }
        if (d.dm && !luks && !partition_only) {}   /* a file system inside an unlocked volume */
        else if (d.dm) { reply("INVALID not on a mapped device"); goto unlock; }
        if (!gate(scoped("modify-device", &d))) goto unlock;
        /* what is open goes first: everything on a whole disk, or the unlocked volume inside this partition */
        bool whole = !d.partition && !d.dm; char inner[96], opened[64] = ""; snprintf(inner, sizeof(inner), "luks-%s", d.name);
        if (whole) snprintf(opened, sizeof(opened), "%s", d.disk); else if (!dm_by_name(inner, opened, sizeof(opened))) opened[0] = 0;
        if ((opened[0] && !gate_others(opened)) || (each_mount(foreign_visit, d.node) && !gate(A "filesystem-unmount-others"))) goto unlock;
        if ((opened[0] && release_drive(opened, msg, sizeof(msg))) || unmount_node(d.node, true, msg, sizeof(msg)) || !device_free(d.node, msg, sizeof(msg))) { reply("ERROR %s", msg); goto unlock; }
        char target[128]; snprintf(target, sizeof(target), "%s", d.node);
        if (whole) {
            if (new_table(d.disk, partition_only ? a2 : "gpt", partition_only ? "data" : (luks || !strcmp(a2, "ext4")) ? "linux" : "data", target, sizeof(target), msg, sizeof(msg))) { reply("ERROR %s", msg); goto unlock; }
            if (partition_only) { reply("OK %s", target); goto unlock; }
        }
        if (luks) {
            char path[64], tail[256]; if (!tool("cryptsetup", path, sizeof(path))) { reply("ERROR cryptsetup is not installed"); goto unlock; }
            char* a[] = {path, "luksFormat", "--batch-mode", "--type", "luks2", "--pbkdf", "argon2id", "--pbkdf-memory", "65536", "--iter-time", "500", "--key-file=-", target, NULL};
            if (run_tool(a, passphrase, tail, sizeof(tail))) { reply("ERROR cryptsetup: %s", tail); goto unlock; }
            char name[96]; snprintf(name, sizeof(name), "luks-%s", strrchr(target, '/') + 1);
            if (luks_open(target, name, msg, sizeof(msg))) { reply("ERROR %s", msg); goto unlock; }
            printf("[64] DISKD ENCRYPTED dev=%s mapper=/dev/mapper/%s\n", target, name); fflush(stdout);
            snprintf(target, sizeof(target), "/dev/mapper/%s", name);
        }
        if (mkfs(target, a2, clean, msg, sizeof(msg))) { char more[256]; if (luks) close_mapping(strrchr(target, '/') + 1, more, sizeof(more)); reply("ERROR %s", msg); goto unlock; }
        if (!strcmp(a2, "ext4")) take_ownership(target);
        reply("OK %s", target);
    } else if (!strcmp(op, "CHECK")) {
        if (d.system) { reply("DENIED this disk holds the running system"); goto unlock; }
        if (!gate(scoped("modify-device", &d))) goto unlock;
        if (mounted(d.node, NULL, 0)) { reply("ERROR unmount it first"); goto unlock; }
        if (!device_free(d.node, msg, sizeof(msg))) { reply("ERROR %s", msg); goto unlock; }
        char path[64], tail[512]; int s;
        if (!strcmp(d.fstype, "vfat")) { if (!tool("fsck.fat", path, sizeof(path))) { reply("ERROR fsck.fat is not installed"); goto unlock; } char* a[] = {path, "-a", "-w", d.node, NULL}; s = run_tool(a, NULL, tail, sizeof(tail)); }
        else if (!strcmp(d.fstype, "exfat")) { if (!tool("fsck.exfat", path, sizeof(path))) { reply("ERROR fsck.exfat is not installed"); goto unlock; } char* a[] = {path, "-y", d.node, NULL}; s = run_tool(a, NULL, tail, sizeof(tail)); }
        else if (!strncmp(d.fstype, "ext", 3)) { if (!tool("e2fsck", path, sizeof(path))) { reply("ERROR e2fsck is not installed"); goto unlock; } char* a[] = {path, "-f", "-p", d.node, NULL}; s = run_tool(a, NULL, tail, sizeof(tail)); }
        else { reply("ERROR %s", d.fstype[0] ? "First Aid knows FAT, exFAT and ext2/3/4" : "no file system"); goto unlock; }
        if (s == 1) s = 0;   /* errors corrected */
        if (s) reply("ERROR %s", tail); else reply("OK the volume appears to be OK");
    } else if (!strcmp(op, "UNLOCK")) {
        if (!d.luks) { reply("ERROR %s is not a LUKS volume", d.node); goto unlock; }
        if (!passphrase || !passphrase[0] || strlen(passphrase) > 255) { reply("INVALID no passphrase"); goto unlock; }
        if (!gate(scoped("encrypted-unlock", &d))) goto unlock;
        char name[96]; snprintf(name, sizeof(name), "luks-%s", d.name);
        char existing[160], open_name[64]; snprintf(existing, sizeof(existing), "/dev/mapper/%s", name);
        if (dm_by_name(name, open_name, sizeof(open_name))) {
            if (readable(existing)) {   /* open already: the caller's own only (its passphrase was not asked for) */
                if (peer_uid && unlocked_by(name) != (long)peer_uid) reply("ERROR %s was unlocked by another user", d.node); else reply("OK %s", existing);
                goto unlock;
            }
            if (release_drive(open_name, msg, sizeof(msg))) { reply("ERROR an old volume of this name is still in use: %s", msg); goto unlock; }   /* its drive is gone */
        }
        if (luks_open(d.node, name, msg, sizeof(msg))) reply("ERROR %s", msg); else reply("OK /dev/mapper/%s", name);
    } else if (!strcmp(op, "LOCK")) {
        if (!d.dm) { reply("INVALID %s is not an unlocked volume", d.node); goto unlock; }
        if (d.system && strncmp(d.mapper, "luks-", 5)) { reply("DENIED this disk holds the running system"); goto unlock; }
        if (!gate_others(d.name)) goto unlock;
        if (release_drive(d.name, msg, sizeof(msg))) reply("ERROR %s", msg); else reply("OK");
    } else if (!strcmp(op, "HEALTH")) {
        if (!gate("org.nexus.disks.health")) goto unlock;
        op_health(&d);
    } else reply("INVALID unknown request");
unlock:
    close(lock);
}

/* ---------------------------------------------------------------- removal cleanup (kernel uevents) */
struct child { pid_t pid; unsigned uid; };
static struct child children[CHILDREN_MAX + 8];   /* connections; the last 8 places are for removals */
static void detach_all(const char* node) {
    for (int guard = 0; guard < 8; guard++) {
        char point[PATH_MAX]; if (!mounted(node, point, sizeof(point)) || !media_point(point)) break;
        int r = umount2(point, MNT_DETACH) ? -errno : 0; if (!r) { rmdir(point); pulled_note(point); }
        printf("[64] DISKD UNSAFE REMOVAL source=%s point=%s detach=%d\n", node, point, r); fflush(stdout);
        if (r) break;
    }
}
static void removed(const char* name) {
    char node[160], mapper[96], open_name[64]; snprintf(node, sizeof(node), "/dev/%s", name); detach_all(node);
    snprintf(mapper, sizeof(mapper), "luks-%s", name); if (!name_safe(mapper) || !dm_by_name(mapper, open_name, sizeof(open_name))) return;
    snprintf(node, sizeof(node), "/dev/mapper/%s", mapper);   /* the unlocked volume inside */
    unsigned slot = CHILDREN_MAX; while (slot < sizeof(children) / sizeof(*children) && children[slot].pid) slot++;
    if (slot == sizeof(children) / sizeof(*children)) return;   /* UNLOCK closes a leftover of this name */
    pid_t pid = fork(); if (pid > 0) { children[slot].pid = pid; children[slot].uid = 0; } if (pid) return;
    if (readable(node)) _exit(0);   /* opened again meanwhile: a new partition table also reports the old partitions as removed */
    detach_all(node); char path[64], tail[256] = "", msg[400], record[200]; int r = close_mapping(mapper, msg, sizeof(msg));
    if (r && tool("cryptsetup", path, sizeof(path))) { char* a[] = {path, "close", "--deferred", mapper, NULL}; r = run_tool(a, NULL, tail, sizeof(tail)); snprintf(record, sizeof(record), STATE_DIR "/unlocked/%s", mapper); if (!r) unlink(record); }   /* a program still has a file open: at its last close */
    printf("[64] DISKD UNSAFE REMOVAL closed=%s result=%d %s\n", mapper, r, r ? msg : ""); fflush(stdout); _exit(0);
}
static void uevents_read(int fd) {
    for (int i = 0; i < 32; i++) {
        char buffer[8192]; struct sockaddr_nl from; socklen_t length = sizeof(from);
        ssize_t n = recvfrom(fd, buffer, sizeof(buffer) - 1, MSG_DONTWAIT, (struct sockaddr*)&from, &length);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (length != sizeof(from) || from.nl_pid != 0) continue;
        buffer[n] = 0; if (strncmp(buffer, "remove@", 7)) continue;
        const char* subsystem = NULL; const char* devname = NULL;
        for (size_t at = strlen(buffer) + 1; at < (size_t)n; at += strlen(buffer + at) + 1) {
            if (!strncmp(buffer + at, "SUBSYSTEM=", 10)) subsystem = buffer + at + 10;
            if (!strncmp(buffer + at, "DEVNAME=", 8)) devname = buffer + at + 8;
        }
        if (subsystem && devname && !strcmp(subsystem, "block") && name_safe(devname)) removed(devname);
    }
}

/* ---------------------------------------------------------------- main */
static int lifeline_fd(void) {
    const char* v = getenv("NEXUS_LIFELINE_FD"); int fd = -1;
    if (v && *v) { char* end; long n = strtol(v, &end, 10); if (!*end && n > 2 && n < 1024 && !fcntl((int)n, F_SETFD, FD_CLOEXEC)) fd = (int)n; }
    unsetenv("NEXUS_LIFELINE_FD"); return fd;
}
int main(int argc, char** argv) {
    (void)argc; (void)argv;
    signal(SIGPIPE, SIG_IGN);
    if (geteuid() != 0) { fprintf(stderr, "nexus-diskd: must run as root\n"); return 1; }
    int lifeline = lifeline_fd();
    umask(022);
    mkdir("/run", 0755); mkdir(STATE_DIR, 0700); chmod(STATE_DIR, 0700);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) { perror("nexus-diskd socket"); return 1; }
    struct sockaddr_un addr = {.sun_family = AF_UNIX}; snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", DISKD_SOCKET);
    unlink(DISKD_SOCKET);
    if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) || listen(s, 32)) { perror("nexus-diskd bind"); return 1; }
    if (chmod(DISKD_SOCKET, 0666) && errno != EROFS && errno != EPERM) perror("nexus-diskd chmod");   /* FAT32: /run sockets are connectable (kernel policy) */
    int uevents = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    struct sockaddr_nl nl = {.nl_family = AF_NETLINK, .nl_groups = 1};
    if (uevents >= 0 && bind(uevents, (struct sockaddr*)&nl, sizeof(nl))) { close(uevents); uevents = -1; }
    const char* readyfd = getenv("DISKD_READYFD");   /* test synchronisation, as nexus-polkitd's */
    if (readyfd) { int fd = atoi(readyfd); if (fd > 2) { if (write(fd, "R", 1) != 1) {} close(fd); } unsetenv("DISKD_READYFD"); }
    DIR* records = opendir(STATE_DIR "/unlocked"); struct dirent* e;   /* who unlocked what: of volumes that are still open */
    while (records && (e = readdir(records))) { char open_name[64], path[400]; if (e->d_name[0] == '.' || dm_by_name(e->d_name, open_name, sizeof(open_name))) continue; snprintf(path, sizeof(path), STATE_DIR "/unlocked/%s", e->d_name); unlink(path); }
    if (records) closedir(records);
    printf("[64] DISKD READY pid=%d\n", (int)getpid()); fflush(stdout);
    for (;;) {
        pid_t done; while ((done = waitpid(-1, NULL, WNOHANG)) > 0) for (unsigned i = 0; i < sizeof(children) / sizeof(*children); i++) if (children[i].pid == done) children[i].pid = 0;
        struct pollfd p[3] = {{s, POLLIN, 0}, {uevents, POLLIN, 0}, {lifeline, POLLIN, 0}};
        int r = poll(p, 3, 1000); if (r <= 0) continue;
        if (p[2].revents) {
            char b; ssize_t n = read(lifeline, &b, 1);
            if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) { close(s); unlink(DISKD_SOCKET); puts("[64] DISKD STOP (the session is shutting down)"); fflush(stdout); return 0; }
        }
        if (p[1].revents & POLLIN) uevents_read(uevents);
        if (!(p[0].revents & POLLIN)) continue;
        int c = accept4(s, NULL, NULL, SOCK_CLOEXEC); if (c < 0) continue;
        struct ucred peer = {0, (uid_t)-1, (gid_t)-1}; socklen_t length = sizeof(peer); unsigned free_slot = CHILDREN_MAX, same = 0;   /* one user cannot take every place */
        if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &peer, &length)) { close(c); continue; }
        for (unsigned i = CHILDREN_MAX; i--;) if (!children[i].pid) free_slot = i; else if (children[i].uid == peer.uid) same++;
        pid_t child = -1; if (free_slot < CHILDREN_MAX && (!peer.uid || same < DISKD_CLIENTS_PER_USER)) child = fork();
        if (child < 0) { const char* busy = "BUSY too many requests\n"; if (write(c, busy, strlen(busy)) < 0) {} close(c); continue; }
        if (!child) { close(s); if (uevents >= 0) close(uevents); if (lifeline >= 0) close(lifeline); serve(c); close(c); _exit(0); }
        children[free_slot].pid = child; children[free_slot].uid = peer.uid; close(c);
    }
}
