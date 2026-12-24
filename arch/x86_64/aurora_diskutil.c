/* Disk Utility (aurora-app diskutil) and its privileged half (aurora-app diskutil-helper OP ...).
 *
 * The window lists the disks of /sys/block and their partitions (/sys/class/block/X/partition), with the kernel's blkid
 * properties (uevent: ID_FS_TYPE/LABEL/UUID), the mounts of /proc/self/mounts and the space of mounted volumes, and
 * offers First Aid (fsck.fat -a / fsck.exfat -y / e2fsck -f -p), Erase (a whole disk gets a GPT with one partition through
 * sfdisk; mkfs.fat -F 32, mkfs.exfat, mkfs.ext4), Mount / Unmount (vfat and exFAT by the kernel, ext4 through fuse2fs, at
 * /media/<user>/<label> like the automounter, aurora_media.c), Eject, and LUKS2 (cryptsetup luksFormat + open + the file
 * system inside; Unlock / Lock). The tools come from media_install.py --groups disktools (Debian's dosfstools, exfatprogs,
 * e2fsprogs, fdisk, cryptsetup-bin, fuse2fs).
 *
 * Who runs an operation: the helper runs as the user when the user may do it (USB drives belong to the desktop user,
 * blkdev_node.c; user mounts of them are allowed, mount.c); otherwise - an internal disk, device-mapper (LUKS) - through
 * the authorization broker: aurora-app authenticate org.nexus.disks.manage (the Aurora password dialog, nexus-polkitd,
 * auth_admin) runs it with pkexec as root. Without the broker (FAT32 desktop disks) those operations are refused with a
 * reason. The helper refuses disks that hold a system mount (anything mounted outside /media), mounted targets, and
 * device names that are not plain /dev nodes; passphrases arrive on its standard input, never as arguments.
 * Lines "[64] AURORA DISKUTIL ..." for tests. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/cdrom.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include "aurora_apps2.h"
#include "aurora_authdialog.h"
#include "../../kernel/window.h"
#include "../../kernel/appui.h"
#include "../../kernel/macui.h"

#define ACTION_DISKS "org.nexus.disks.manage"
static const char* const SBIN[] = {"/usr/sbin/", "/sbin/", "/usr/bin/", "/bin/"};
static bool tool(const char* name, char* path, size_t size) {
    for (unsigned i = 0; i < sizeof(SBIN) / sizeof(*SBIN); i++) { snprintf(path, size, "%s%s", SBIN[i], name); if (!access(path, X_OK)) return true; }
    return false;
}

/* ---------------------------------------------------------------- shared helpers */
static void unescape(char* t) { char* o = t; for (char* i = t; *i;) { if (i[0] == '\\' && i[1] >= '0' && i[1] <= '3' && i[2] >= '0' && i[2] <= '7' && i[3] >= '0' && i[3] <= '7') { *o++ = (char)((i[1] - '0') << 6 | (i[2] - '0') << 3 | (i[3] - '0')); i += 4; } else *o++ = *i++; } *o = 0; }
static bool mount_of(const char* dev, char* point, size_t size) {   /* the first mount of dev */
    FILE* f = fopen("/proc/self/mounts", "re"); if (!f) return false; char line[2048]; bool found = false;
    while (!found && fgets(line, sizeof(line), f)) { char* s = NULL; char* d = strtok_r(line, " ", &s); char* p = strtok_r(NULL, " ", &s); if (!d || !p) continue; unescape(d); unescape(p);
        if (!strcmp(d, dev)) { if (point) snprintf(point, size, "%s", p); found = true; } }
    fclose(f); return found;
}
static void disk_of(const char* name, char* disk, size_t size) {   /* sdb1 -> sdb (the sysfs link names the parent) */
    char link[256], target[512]; snprintf(link, sizeof(link), "/sys/class/block/%s", name); ssize_t n = readlink(link, target, sizeof(target) - 1);
    if (n > 0) { target[n] = 0; char* last = strrchr(target, '/'); char part[300]; snprintf(part, sizeof(part), "/sys/class/block/%s/partition", name);
        if (last && !strcmp(last + 1, name) && !access(part, F_OK)) { *last = 0; char* parent = strrchr(target, '/'); if (parent) { snprintf(disk, size, "%s", parent + 1); return; } } }
    snprintf(disk, size, "%s", name);
}
static bool system_disk(const char* name) {   /* a disk (or partition of one) with a mount outside /media */
    char disk[64]; disk_of(name, disk, sizeof(disk));
    FILE* f = fopen("/proc/self/mounts", "re"); if (!f) return true; char line[2048]; bool found = false;
    while (!found && fgets(line, sizeof(line), f)) {
        char* s = NULL; char* d = strtok_r(line, " ", &s); char* p = strtok_r(NULL, " ", &s); if (!d || !p) continue; unescape(d); unescape(p);
        if (strncmp(d, "/dev/", 5) || !strncmp(p, "/media/", 7) || !strncmp(p, "/run/media/", 11)) continue;
        char other[64]; const char* leaf = d + 5; if (!strncmp(leaf, "mapper/", 7)) continue; disk_of(leaf, other, sizeof(other));
        if (!strcmp(other, disk)) found = true;
    }
    fclose(f); return found;
}
static void read_attr(const char* path, char* out, size_t size) {
    out[0] = 0; int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return; ssize_t n = read(fd, out, size - 1); close(fd);
    if (n > 0) { out[n] = 0; while (n && (out[n - 1] == '\n' || out[n - 1] == ' ')) out[--n] = 0; } else out[0] = 0;
}
static void uevent_value(const char* name, const char* key, char* out, size_t size) {
    char path[300], text[4096]; snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", name); read_attr(path, text, sizeof(text)); out[0] = 0;
    size_t k = strlen(key); for (char* line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) if (!strncmp(line, key, k) && line[k] == '=') { snprintf(out, size, "%s", line + k + 1); return; }
}
static bool safe_name(const char* s) { if (!*s || strlen(s) > 60) return false; for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '-' && *s != '_' && *s != '.') return false; return true; }
static bool device_ok(const char* dev) {   /* /dev/NAME or /dev/mapper/NAME */
    if (!strncmp(dev, "/dev/mapper/", 12)) return safe_name(dev + 12) && strcmp(dev + 12, "control");
    return !strncmp(dev, "/dev/", 5) && safe_name(dev + 5) && strchr(dev + 5, '.') == NULL;
}
static const char* user_home_name(char* out, size_t size) {   /* the desktop user (pkexec: the caller) */
    const char* who = getenv("PKEXEC_UID"); uid_t uid = who ? (uid_t)atoi(who) : getuid(); struct passwd* p = getpwuid(uid);
    snprintf(out, size, "%s", p ? p->pw_name : uid ? "nexus" : "root"); return out;
}

/* ---------------------------------------------------------------- the helper */
static int run_tool(char* const argv[], const char* input, char* tail, size_t tail_size) {   /* status; last output line in tail */
    int in[2], out[2]; if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC)) return -1;
    pid_t pid = fork(); if (pid < 0) return -1;
    if (!pid) { dup2(in[0], 0); dup2(out[1], 1); dup2(out[1], 2); execv(argv[0], argv); _exit(127); }
    close(in[0]); close(out[1]);
    if (input) { size_t n = strlen(input); if (write(in[1], input, n) != (ssize_t)n) {} } close(in[1]);
    char buffer[8192]; size_t used = 0; ssize_t n;
    while ((n = read(out[0], buffer + used, sizeof(buffer) - 1 - used)) > 0) { used += (size_t)n; if (used > sizeof(buffer) - 512) { memmove(buffer, buffer + used - 1024, 1024); used = 1024; } }
    close(out[0]); buffer[used] = 0;
    int status = 0; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    while (used && (buffer[used - 1] == '\n' || buffer[used - 1] == ' ')) buffer[--used] = 0;
    char* last = strrchr(buffer, '\n'); snprintf(tail, tail_size, "%s", last ? last + 1 : buffer);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
static int result(bool ok, const char* op, const char* dev, const char* detail) {
    printf("[64] AURORA DISKUTIL RESULT op=%s dev=%s ok=%d detail=%s\n", op, dev, ok, detail && *detail ? detail : "-"); fflush(stdout); return ok ? 0 : 1;
}
static bool read_secret(char* out, size_t size) {   /* one line from stdin (no echo involved: a pipe) */
    size_t n = 0; char c; while (n + 1 < size && read(0, &c, 1) == 1 && c != '\n') out[n++] = c; out[n] = 0; return n > 0;
}
static bool label_ok(const char* label, const char* type, char* clean, size_t size) {
    size_t max = !strcmp(type, "fat32") ? 11 : !strcmp(type, "exfat") ? 15 : 16, n = 0;
    for (const char* p = label; *p && n + 1 < size && n < max; p++) {
        unsigned char c = (unsigned char)*p; if (c < 32 || c == 127 || strchr("\"*/:<>?\\|", c)) return false;
        clean[n++] = !strcmp(type, "fat32") ? (char)toupper(c) : (char)c;
    }
    clean[n] = 0; if (!n) snprintf(clean, size, "%s", !strcmp(type, "fat32") ? "UNTITLED" : "Untitled");
    return strlen(label) <= max;
}
static bool partition_of(const char* disk_dev, char* out, size_t size) {   /* the first partition's node after sfdisk */
    const char* name = disk_dev + 5; size_t n = strlen(name); bool digit = n && isdigit((unsigned char)name[n - 1]);
    snprintf(out, size, "/dev/%s%s1", name, digit ? "p" : "");
    for (int i = 0; i < 100; i++) { if (!access(out, F_OK)) return true; struct timespec t = {0, 100000000}; nanosleep(&t, NULL); }
    return false;
}
static int mkfs(const char* dev, const char* type, const char* label, char* tail, size_t size) {
    char path[64];
    if (!strcmp(type, "fat32")) { if (!tool("mkfs.fat", path, sizeof(path))) { snprintf(tail, size, "mkfs.fat is not installed"); return 127; }
        char* argv[] = {path, "-F", "32", "-n", (char*)label, (char*)dev, NULL}; return run_tool(argv, NULL, tail, size); }
    if (!strcmp(type, "exfat")) { if (!tool("mkfs.exfat", path, sizeof(path))) { snprintf(tail, size, "mkfs.exfat is not installed"); return 127; }
        char* argv[] = {path, "-L", (char*)label, (char*)dev, NULL}; return run_tool(argv, NULL, tail, size); }
    if (!tool("mkfs.ext4", path, sizeof(path))) { snprintf(tail, size, "mkfs.ext4 is not installed"); return 127; }
    char* argv[] = {path, "-F", "-q", "-L", (char*)label, (char*)dev, NULL}; return run_tool(argv, NULL, tail, size);
}
static int do_mount(const char* dev, const char* type, const char* label, char* point, size_t size, char* tail, size_t tail_size) {
    char user[64], base[128], name[80]; user_home_name(user, sizeof(user)); snprintf(base, sizeof(base), "/media/%s", user);
    size_t n = 0; for (const char* p = label && *label ? label : "disk"; *p && n < 60; p++) name[n++] = *p == '/' || (unsigned char)*p < 32 ? '_' : *p; name[n] = 0;
    mkdir("/media", 0755); mkdir(base, 0755);
    for (int i = 0; i < 10; i++) { if (i) snprintf(point, size, "%s/%s%d", base, name, i); else snprintf(point, size, "%s/%s", base, name); struct stat st; if (stat(point, &st) || (S_ISDIR(st.st_mode) && !mount_of(point, NULL, 0))) break; }
    const char* who = getenv("PKEXEC_UID"); int uid = who ? atoi(who) : (int)getuid(); char options[160]; unsigned long flags = MS_NOSUID | MS_NODEV;
    if (!strcmp(type, "vfat")) snprintf(options, sizeof(options), "uid=%d,gid=%d,shortname=mixed,utf8,showexec,flush", uid, uid);
    else if (!strcmp(type, "exfat")) snprintf(options, sizeof(options), "uid=%d,gid=%d,iocharset=utf8", uid, uid);
    else if (!strncmp(type, "ext", 3)) {
        if (!geteuid()) { options[0] = 0; mkdir(point, 0755); if (mount(dev, point, type, flags, NULL)) { snprintf(tail, tail_size, "%s", strerror(errno)); return 1; } if (chown(point, (uid_t)uid, (gid_t)uid)) {} return 0; }
        char helper[64]; if (!tool("fuse2fs", helper, sizeof(helper))) { snprintf(tail, tail_size, "ext4 needs fuse2fs"); return 127; }
        mkdir(point, 0700); char* argv[] = {helper, (char*)dev, point, "-o", "fakeroot,nosuid,nodev", NULL}; int s = run_tool(argv, NULL, tail, tail_size); if (s) rmdir(point); return s;
    } else { snprintf(tail, tail_size, "cannot mount %s", type); return 1; }
    if (mount(dev, point, type, flags, options)) { snprintf(tail, tail_size, "%s", strerror(errno)); rmdir(point); return 1; }
    return 0;
}
static int unmount_dev(const char* dev, char* tail, size_t size) {
    char point[PATH_MAX]; int n = 0;
    while (mount_of(dev, point, sizeof(point))) { sync(); if (umount2(point, 0)) { snprintf(tail, size, "%s is in use (%s)", point, strerror(errno)); return 1; } rmdir(point); if (++n > 8) break; }
    return 0;
}
int aurora_diskutil_helper(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: aurora-app diskutil-helper format DEV fat32|exfat|ext4 LABEL | check DEV | mount DEV | unmount DEV | eject DISK |"
                                    " luksformat DEV fat32|exfat|ext4 LABEL | unlock DEV | lock NAME   (passphrases on stdin)\n"); return 2; }
    const char* op = argv[1]; const char* dev = argv[2]; char tail[512] = "", path[64];
    if (!strcmp(op, "lock")) {   /* NAME of /dev/mapper */
        if (!safe_name(dev)) return result(false, op, dev, "bad name");
        char mapper[128]; snprintf(mapper, sizeof(mapper), "/dev/mapper/%s", dev); if (unmount_dev(mapper, tail, sizeof(tail))) return result(false, op, dev, tail);
        if (!tool("cryptsetup", path, sizeof(path))) return result(false, op, dev, "cryptsetup is not installed");
        char* a[] = {path, "close", (char*)dev, NULL}; int s = run_tool(a, NULL, tail, sizeof(tail)); return result(!s, op, dev, s ? tail : "locked");
    }
    if (!device_ok(dev)) return result(false, op, dev, "not a device name");
    struct stat st; if (stat(dev, &st)) return result(false, op, dev, strerror(errno));
    const char* leaf = !strncmp(dev, "/dev/mapper/", 12) ? NULL : dev + 5;
    bool writes = strcmp(op, "mount") && strcmp(op, "unmount");
    if (writes && leaf && system_disk(leaf)) return result(false, op, dev, "this disk holds the running system");
    char type[32] = "", label[64] = "";
    if (leaf) { uevent_value(leaf, "ID_FS_TYPE", type, sizeof(type)); uevent_value(leaf, "ID_FS_LABEL", label, sizeof(label)); }
    else { char real[PATH_MAX]; if (realpath(dev, real)) { uevent_value(real + 5, "ID_FS_TYPE", type, sizeof(type)); uevent_value(real + 5, "ID_FS_LABEL", label, sizeof(label)); } }
    if (!strcmp(op, "format") || !strcmp(op, "luksformat")) {
        if (argc != 5 || (strcmp(argv[3], "fat32") && strcmp(argv[3], "exfat") && strcmp(argv[3], "ext4"))) return result(false, op, dev, "usage: DEV fat32|exfat|ext4 LABEL");
        char clean[32]; if (!label_ok(argv[4], argv[3], clean, sizeof(clean))) return result(false, op, dev, "the name has characters or a length this format does not allow");
        if (unmount_dev(dev, tail, sizeof(tail))) return result(false, op, dev, tail);
        char target[64]; snprintf(target, sizeof(target), "%s", dev);
        char part[300]; snprintf(part, sizeof(part), "/sys/class/block/%s/partition", leaf ? leaf : "-");
        if (leaf && access(part, F_OK)) {   /* a whole disk: a new GPT with one partition */
            DIR* d = opendir("/sys/class/block"); struct dirent* e; while (d && (e = readdir(d))) { char p2[300], dk[64]; snprintf(p2, sizeof(p2), "/sys/class/block/%s/partition", e->d_name);
                if (!access(p2, F_OK)) { disk_of(e->d_name, dk, sizeof(dk)); if (!strcmp(dk, leaf)) { char node[80]; snprintf(node, sizeof(node), "/dev/%s", e->d_name); if (unmount_dev(node, tail, sizeof(tail))) { closedir(d); return result(false, op, dev, tail); } } } }
            if (d) closedir(d);
            if (!tool("sfdisk", path, sizeof(path))) return result(false, op, dev, "sfdisk is not installed");
            const char* guid = !strcmp(argv[3], "ext4") || !strcmp(op, "luksformat") ? "0FC63DAF-8483-4772-8E79-3D69D8477DE4" : "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7";
            char script[160]; snprintf(script, sizeof(script), "label: gpt\n,,%s\n", guid);
            char* a[] = {path, "--wipe", "always", "--wipe-partitions", "always", "-q", (char*)dev, NULL};
            int s = run_tool(a, script, tail, sizeof(tail)); if (s) return result(false, op, dev, tail);
            if (!partition_of(dev, target, sizeof(target))) return result(false, op, dev, "the new partition did not appear");
            printf("[64] AURORA DISKUTIL PARTITIONED dev=%s part=%s\n", dev, target); fflush(stdout);
        }
        if (!strcmp(op, "luksformat")) {
            char secret[256]; if (!read_secret(secret, sizeof(secret))) return result(false, op, dev, "no passphrase");
            if (!tool("cryptsetup", path, sizeof(path))) return result(false, op, dev, "cryptsetup is not installed");
            char* a[] = {path, "luksFormat", "--batch-mode", "--type", "luks2", "--pbkdf", "argon2id", "--pbkdf-memory", "65536", "--iter-time", "500", "--key-file=-", target, NULL};
            int s = run_tool(a, secret, tail, sizeof(tail)); if (s) { memset(secret, 0, sizeof(secret)); return result(false, op, dev, tail); }
            char name[96]; snprintf(name, sizeof(name), "luks-%s", strrchr(target, '/') + 1);
            char* o[] = {path, "open", "--key-file=-", target, name, NULL}; s = run_tool(o, secret, tail, sizeof(tail)); memset(secret, 0, sizeof(secret));
            if (s) return result(false, op, dev, tail);
            snprintf(target, sizeof(target), "/dev/mapper/%s", name);
            printf("[64] AURORA DISKUTIL ENCRYPTED dev=%s mapper=%s\n", dev, target); fflush(stdout);
        }
        int s = mkfs(target, argv[3], clean, tail, sizeof(tail));
        if (!s) { printf("[64] AURORA DISKUTIL FORMATTED dev=%s type=%s label=%s\n", target, argv[3], clean); fflush(stdout); }
        return result(!s, op, dev, s ? tail : target);
    }
    if (!strcmp(op, "check")) {
        if (mount_of(dev, NULL, 0)) return result(false, op, dev, "unmount it first");
        int s;
        if (!strcmp(type, "vfat")) { if (!tool("fsck.fat", path, sizeof(path))) return result(false, op, dev, "fsck.fat is not installed"); char* a[] = {path, "-a", "-w", (char*)dev, NULL}; s = run_tool(a, NULL, tail, sizeof(tail)); s = s == 1 ? 0 : s; }
        else if (!strcmp(type, "exfat")) { if (!tool("fsck.exfat", path, sizeof(path))) return result(false, op, dev, "fsck.exfat is not installed"); char* a[] = {path, "-y", (char*)dev, NULL}; s = run_tool(a, NULL, tail, sizeof(tail)); s = s == 1 ? 0 : s; }
        else if (!strncmp(type, "ext", 3)) { if (!tool("e2fsck", path, sizeof(path))) return result(false, op, dev, "e2fsck is not installed"); char* a[] = {path, "-f", "-p", (char*)dev, NULL}; s = run_tool(a, NULL, tail, sizeof(tail)); s = s == 1 ? 0 : s; }
        else return result(false, op, dev, type[0] ? "First Aid knows FAT, exFAT and ext2/3/4" : "no file system");
        return result(!s, op, dev, s ? tail : "the volume appears to be OK");
    }
    if (!strcmp(op, "mount")) {
        char point[PATH_MAX]; if (mount_of(dev, point, sizeof(point))) return result(true, op, dev, point);
        if (!type[0]) return result(false, op, dev, "no file system");
        int s = do_mount(dev, type, label, point, sizeof(point), tail, sizeof(tail)); return result(!s, op, dev, s ? tail : point);
    }
    if (!strcmp(op, "unmount")) { int s = unmount_dev(dev, tail, sizeof(tail)); return result(!s, op, dev, s ? tail : "unmounted"); }
    if (!strcmp(op, "eject")) {
        DIR* d = opendir("/sys/class/block"); struct dirent* e;
        while (d && (e = readdir(d))) { char dk[64]; disk_of(e->d_name, dk, sizeof(dk)); if (strcmp(dk, leaf ? leaf : "")) continue;
            char node[80]; snprintf(node, sizeof(node), "/dev/%s", e->d_name); if (unmount_dev(node, tail, sizeof(tail))) { closedir(d); return result(false, op, dev, tail); } }
        if (d) closedir(d); sync();
        int fd = open(dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC); int error = fd < 0 || ioctl(fd, CDROMEJECT, 0) ? errno : 0; if (fd >= 0) close(fd);
        return result(true, op, dev, error ? "unmounted; the drive could not be stopped but is safe to remove" : "ejected");
    }
    if (!strcmp(op, "unlock")) {
        char secret[256]; if (!read_secret(secret, sizeof(secret))) return result(false, op, dev, "no passphrase");
        if (!tool("cryptsetup", path, sizeof(path))) return result(false, op, dev, "cryptsetup is not installed");
        char name[96]; snprintf(name, sizeof(name), "luks-%s", leaf ? leaf : "volume");
        char* a[] = {path, "open", "--key-file=-", (char*)dev, name, NULL}; int s = run_tool(a, secret, tail, sizeof(tail)); memset(secret, 0, sizeof(secret));
        char mapper[128]; snprintf(mapper, sizeof(mapper), "/dev/mapper/%s", name);
        return result(!s, op, dev, s ? (s == 2 ? "wrong passphrase" : tail) : mapper);
    }
    return result(false, op, dev, "unknown operation");
}

/* ---------------------------------------------------------------- the window */
struct vol { char name[48], dev[80], parent[48], model[64], fstype[24], label[64], uuid[64], mount[PATH_MAX], mapper[64]; unsigned long long bytes, used, total; bool disk, removable, usb, system, luks, mine, dm; };
static struct vol vols[64]; static int nvol, sel;
static char status_text[300];
enum { SHEET_NONE, SHEET_ERASE, SHEET_ENCRYPT, SHEET_UNLOCK };
static int sheet, sheet_format; static char sheet_label[32], sheet_secret[128], sheet_secret2[128]; static int sheet_field;
static pid_t job = -1; static int job_out = -1; static char job_op[24], job_buffer[4096], job_target[96]; static size_t job_used;

static int by_name(const void* a, const void* b) { const struct vol* x = a; const struct vol* y = b; const char* xa = x->disk ? x->name : x->parent; const char* ya = y->disk ? y->name : y->parent;
    int c = strcmp(xa, ya); if (c) return c; if (x->disk != y->disk) return x->disk ? -1 : 1; return strcmp(x->name, y->name); }
static void scan(void) {
    char keep[48]; snprintf(keep, sizeof(keep), "%s", nvol ? vols[sel].name : ""); nvol = 0;
    DIR* d = opendir("/sys/class/block"); struct dirent* e;
    while (d && (e = readdir(d)) && nvol < 64) {
        if (e->d_name[0] == '.' || !strncmp(e->d_name, "ram", 3) || !strncmp(e->d_name, "zram", 4)) continue;
        struct vol* v = &vols[nvol]; memset(v, 0, sizeof(*v)); snprintf(v->name, sizeof(v->name), "%s", e->d_name);
        char path[300], text[256]; snprintf(path, sizeof(path), "/sys/class/block/%s/size", v->name); read_attr(path, text, sizeof(text)); v->bytes = strtoull(text, NULL, 10) * 512;
        if (!v->bytes) continue;
        snprintf(path, sizeof(path), "/sys/class/block/%s/partition", v->name); v->disk = access(path, F_OK) != 0;
        if (!v->disk) disk_of(v->name, v->parent, sizeof(v->parent));
        snprintf(path, sizeof(path), "/sys/class/block/%s/dm/name", v->name); read_attr(path, text, sizeof(text));
        if (text[0]) { v->dm = true; snprintf(v->dev, sizeof(v->dev), "/dev/mapper/%s", text); snprintf(v->mapper, sizeof(v->mapper), "%s", text); }
        else snprintf(v->dev, sizeof(v->dev), "/dev/%s", v->name);
        if (v->disk) { snprintf(path, sizeof(path), "/sys/block/%s/device/model", v->name); read_attr(path, v->model, sizeof(v->model)); snprintf(path, sizeof(path), "/sys/block/%s/removable", v->name); read_attr(path, text, sizeof(text)); v->removable = text[0] == '1'; }
        uevent_value(v->name, "ID_FS_TYPE", v->fstype, sizeof(v->fstype)); uevent_value(v->name, "ID_FS_LABEL", v->label, sizeof(v->label)); uevent_value(v->name, "ID_FS_UUID", v->uuid, sizeof(v->uuid));
        char bus[16]; uevent_value(v->name, "ID_BUS", bus, sizeof(bus)); v->usb = !strcmp(bus, "usb");
        v->luks = !strcmp(v->fstype, "crypto_LUKS"); v->system = !v->dm && system_disk(v->name);
        v->mine = !access(v->dev, R_OK | W_OK);
        if (mount_of(v->dev, v->mount, sizeof(v->mount))) { struct statvfs s; if (!statvfs(v->mount, &s)) { v->total = (unsigned long long)s.f_blocks * s.f_frsize; v->used = v->total - (unsigned long long)s.f_bfree * s.f_frsize; } }
        nvol++;
    }
    if (d) closedir(d);
    qsort(vols, (size_t)nvol, sizeof(*vols), by_name);
    for (int i = 0; i < nvol; i++) if (vols[i].luks) {   /* an unlocked LUKS volume: its dm device has it as slave */
        char path[300]; for (int k = 0; k < nvol; k++) if (vols[k].dm) { snprintf(path, sizeof(path), "/sys/class/block/%s/slaves/%s", vols[k].name, vols[i].name); if (!access(path, F_OK)) snprintf(vols[i].mapper, sizeof(vols[i].mapper), "%s", vols[k].mapper); }
    }
    sel = 0; for (int i = 0; i < nvol; i++) if (!strcmp(vols[i].name, keep)) sel = i;
    printf("[64] AURORA DISKUTIL LIST count=%d", nvol); for (int i = 0; i < nvol; i++) printf(" %s:%s:%s%s", vols[i].name, vols[i].fstype[0] ? vols[i].fstype : "-", vols[i].mount[0] ? "mounted" : "-", vols[i].system ? ":system" : "");
    printf("\n"); fflush(stdout);
}
static void size_text(unsigned long long b, char* out, size_t n) { if (b >= 1000000000ULL) snprintf(out, n, "%.1f GB", b / 1e9); else if (b >= 1000000ULL) snprintf(out, n, "%.1f MB", b / 1e6); else snprintf(out, n, "%llu KB", b / 1000); }
/* Start the helper: as the user, or through the broker's dialog + pkexec. input: the passphrase (or NULL). */
static void start_job(const char* op, char* const args[], int nargs, const char* input, bool as_root, const char* what) {
    if (job > 0) { snprintf(status_text, sizeof(status_text), "Wait for the running operation to finish."); return; }
    if (as_root && !aurora_authz_available()) {
        snprintf(status_text, sizeof(status_text), "%s needs an administrator, and this system has no authorization broker (nexus-polkitd).", what);
        printf("[64] AURORA DISKUTIL REFUSED op=%s why=no-broker\n", op); fflush(stdout); return;
    }
    int out[2], in[2]; if (pipe2(out, O_CLOEXEC) || pipe2(in, O_CLOEXEC)) return;
    char* argv[24]; int n = 0;
    if (as_root) { argv[n++] = "/bin/aurora-app"; argv[n++] = "authenticate"; argv[n++] = aurora_authz_known(ACTION_DISKS) ? ACTION_DISKS : AURORA_ACTION_EXEC;
        argv[n++] = "--app"; argv[n++] = "Disk Utility"; argv[n++] = "--description"; argv[n++] = (char*)what; argv[n++] = "--"; }
    argv[n++] = "/bin/aurora-app"; argv[n++] = "diskutil-helper"; argv[n++] = (char*)op; for (int i = 0; i < nargs && n < 23; i++) argv[n++] = args[i]; argv[n] = NULL;
    pid_t pid = fork();
    if (pid < 0) { close(out[0]); close(out[1]); close(in[0]); close(in[1]); return; }
    if (!pid) { aurora_child_disconnect(); dup2(in[0], 0); dup2(out[1], 1); execv(argv[0], argv); _exit(127); }
    close(out[1]); close(in[0]);
    if (input) { size_t k = strlen(input); if (write(in[1], input, k) != (ssize_t)k || write(in[1], "\n", 1) != 1) {} }
    close(in[1]); job = pid; job_out = out[0]; fcntl(job_out, F_SETFL, O_NONBLOCK); job_used = 0; snprintf(job_op, sizeof(job_op), "%s", op);
    snprintf(status_text, sizeof(status_text), "%s...", what); printf("[64] AURORA DISKUTIL START op=%s root=%d\n", op, as_root); fflush(stdout);
}
static bool tick(void) {
    if (job <= 0) return false;
    ssize_t n; while ((n = read(job_out, job_buffer + job_used, sizeof(job_buffer) - 1 - job_used)) > 0) { job_used += (size_t)n; if (job_used > sizeof(job_buffer) - 256) job_used = 0; }
    job_buffer[job_used] = 0;
    for (char* nl; (nl = strchr(job_buffer, '\n'));) {   /* pass the helper's lines on (tests read them on the console) */
        *nl = 0; if (strstr(job_buffer, "[64] ")) { puts(job_buffer); fflush(stdout); }
        char* r = strstr(job_buffer, "AURORA DISKUTIL RESULT"); if (r) { char* detail = strstr(r, "detail="); bool ok = strstr(r, " ok=1") != NULL; snprintf(status_text, sizeof(status_text), "%s: %s", ok ? "Done" : "Failed", detail ? detail + 7 : "?");
            job_target[0] = 0; if (ok && detail && !strncmp(detail + 7, "/dev/", 5)) snprintf(job_target, sizeof(job_target), "%s", detail + 7); }
        size_t rest = job_used - (size_t)(nl + 1 - job_buffer); memmove(job_buffer, nl + 1, rest + 1); job_used = rest;
    }
    int status; if (waitpid(job, &status, WNOHANG) != job) return true;
    close(job_out); job_out = -1; job = -1;
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code == 1 && !strstr(status_text, "Failed") && !strstr(status_text, "Done")) snprintf(status_text, sizeof(status_text), "Cancelled.");
    printf("[64] AURORA DISKUTIL DONE op=%s status=%d\n", job_op, code); fflush(stdout);
    scan();
    if (!code && (!strcmp(job_op, "format") || !strcmp(job_op, "luksformat")) && job_target[0]) {   /* a new volume is mounted, as macOS does */
        char target[96]; snprintf(target, sizeof(target), "%s", job_target); job_target[0] = 0; char* a[] = {target}; char what[140]; snprintf(what, sizeof(what), "mount %s", target);
        start_job("mount", a, 1, NULL, access(target, R_OK | W_OK) != 0 && geteuid() != 0, what);
    }
    return true;
}
static bool needs_root(const struct vol* v, const char* op) { if (!strcmp(op, "luksformat") || !strcmp(op, "unlock") || !strcmp(op, "lock")) return geteuid() != 0; return !v->mine && geteuid() != 0; }
static const char* const FORMATS[] = {"FAT32", "exFAT", "ext4"};
static const char* const FORMAT_ARG[] = {"fat32", "exfat", "ext4"};
static void action(const char* op) {
    if (!nvol) return; struct vol* v = &vols[sel]; char what[200];
    if (v->system && strcmp(op, "mount") && strcmp(op, "unmount")) { snprintf(status_text, sizeof(status_text), "%s holds the running system.", v->name); printf("[64] AURORA DISKUTIL REFUSED op=%s why=system\n", op); fflush(stdout); return; }
    if (!strcmp(op, "erase") || !strcmp(op, "encrypt")) { sheet = !strcmp(op, "erase") ? SHEET_ERASE : SHEET_ENCRYPT; sheet_format = 0; snprintf(sheet_label, sizeof(sheet_label), "%s", v->label[0] ? v->label : "Untitled"); sheet_secret[0] = sheet_secret2[0] = 0; sheet_field = 0; return; }
    if (!strcmp(op, "unlock")) { if (v->mapper[0]) { char* a[] = {v->mapper}; snprintf(what, sizeof(what), "lock %s", v->name); start_job("lock", a, 1, NULL, needs_root(v, "lock"), what); return; }
        sheet = SHEET_UNLOCK; sheet_secret[0] = 0; sheet_field = 1; return; }
    char* a[] = {v->dev}; snprintf(what, sizeof(what), "%s %s", !strcmp(op, "check") ? "check" : op, v->dev);
    start_job(op, a, 1, NULL, needs_root(v, op), what);
}
static void sheet_confirm(void) {
    struct vol* v = &vols[sel]; char what[200];
    if (sheet == SHEET_UNLOCK) { char* a[] = {v->dev}; snprintf(what, sizeof(what), "unlock %s", v->dev); start_job("unlock", a, 1, sheet_secret, needs_root(v, "unlock"), what); }
    else if (sheet == SHEET_ENCRYPT) {
        if (strlen(sheet_secret) < 8 || strcmp(sheet_secret, sheet_secret2)) { snprintf(status_text, sizeof(status_text), "The passphrases must match and have at least 8 characters."); return; }
        char* a[] = {v->dev, (char*)FORMAT_ARG[sheet_format], sheet_label}; snprintf(what, sizeof(what), "encrypt and erase %s", v->dev); start_job("luksformat", a, 3, sheet_secret, needs_root(v, "luksformat"), what);
    } else { char* a[] = {v->dev, (char*)FORMAT_ARG[sheet_format], sheet_label}; snprintf(what, sizeof(what), "erase %s as %s", v->dev, FORMATS[sheet_format]); start_job("format", a, 3, NULL, needs_root(v, "format"), what); }
    memset(sheet_secret, 0, sizeof(sheet_secret)); memset(sheet_secret2, 0, sizeof(sheet_secret2)); sheet = SHEET_NONE;
}
static bool key_hook(uint32_t sym, uint32_t ch, unsigned mods) {
    if (sheet) {
        char* field = sheet_field == 0 ? sheet_label : sheet_field == 1 ? sheet_secret : sheet_secret2; size_t cap = sheet_field == 0 ? sizeof(sheet_label) : sizeof(sheet_secret);
        if (sym == XKB_KEY_Escape) { sheet = SHEET_NONE; memset(sheet_secret, 0, sizeof(sheet_secret)); memset(sheet_secret2, 0, sizeof(sheet_secret2)); return true; }
        if (sym == XKB_KEY_Return) { sheet_confirm(); return true; }
        if (sym == XKB_KEY_Tab) { int fields = sheet == SHEET_ENCRYPT ? 3 : sheet == SHEET_ERASE ? 1 : 1; if (sheet == SHEET_UNLOCK) sheet_field = 1; else sheet_field = (sheet_field + 1) % fields; return true; }
        if (sym == XKB_KEY_Left || sym == XKB_KEY_Right) { if (sheet != SHEET_UNLOCK) sheet_format = (sheet_format + (sym == XKB_KEY_Left ? 2 : 1)) % 3; return true; }
        if (sym == XKB_KEY_BackSpace) { size_t n = strlen(field); if (n) field[n - 1] = 0; return true; }
        if (ch >= 32 && ch < 127 && !(mods & AURORA_APP_CTRL)) { size_t n = strlen(field); if (n + 1 < cap) { field[n] = (char)ch; field[n + 1] = 0; } return true; }
        return true;
    }
    if (sym == XKB_KEY_Up && sel > 0) { sel--; return true; }
    if (sym == XKB_KEY_Down && sel + 1 < nvol) { sel++; return true; }
    if ((mods & AURORA_APP_CTRL) && (sym == XKB_KEY_r || sym == XKB_KEY_R)) { scan(); return true; }
    if (sym == XKB_KEY_Escape) { window_destroy(0); return true; }
    return false;
}
#define SIDEBAR 250
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; int x, y, w, h; window_content_px(id, &x, &y, &w, &h); appui_px_fill(x, y, w, h, APPUI_BG);
    appui_px_fill(x, y, SIDEBAR, h, APPUI_SIDEBAR); appui_px_text(x + 12, y + 10, "Disks", APPUI_F_SMALL, APPUI_SUBTLE);
    for (int i = 0; i < nvol && 32 + i * 30 < h - 30; i++) {
        struct vol* v = &vols[i]; int ry = y + 30 + i * 30; appui_px_row(x + 6, ry, SIDEBAR - 12, 28, i == sel);
        ui_icon(v->disk ? ICON_MONITOR : ICON_FOLDER, x + (v->disk ? 12 : 28), ry + 4, 20);
        char label[96]; snprintf(label, sizeof(label), "%s%s%s", v->label[0] ? v->label : v->disk && v->model[0] ? v->model : v->name, v->label[0] || (v->disk && v->model[0]) ? " " : "", v->label[0] || (v->disk && v->model[0]) ? v->name : "");
        appui_px_text(x + (v->disk ? 38 : 54), ry + 6, label, APPUI_F_SMALL, APPUI_TEXT);
    }
    int px = x + SIDEBAR + 20, pw = w - SIDEBAR - 40;
    if (!nvol) { appui_px_text(px, y + 20, "No disks.", APPUI_F_BODY, APPUI_SUBTLE); return; }
    struct vol* v = &vols[sel]; char size[32]; size_text(v->bytes, size, sizeof(size));
    char title[160]; snprintf(title, sizeof(title), "%s", v->label[0] ? v->label : v->disk && v->model[0] ? v->model : v->name);
    appui_px_text(px, y + 14, title, APPUI_F_TITLE, APPUI_TEXT);
    char sub[200]; snprintf(sub, sizeof(sub), "%s  -  %s  -  %s%s%s", v->dev, size, v->luks ? "LUKS encrypted" : v->fstype[0] ? v->fstype : v->disk ? "disk" : "no file system", v->usb ? "  -  USB" : "", v->system ? "  -  system" : "");
    appui_px_text(px, y + 44, sub, APPUI_F_SMALL, APPUI_SUBTLE);
    static const char* const buttons[] = {"First Aid", "Erase", "Mount", "Eject", "Encrypt", "Unlock"};
    for (int i = 0; i < 6; i++) {
        const char* label = buttons[i]; if (i == 2 && v->mount[0]) label = "Unmount"; if (i == 5 && v->mapper[0]) label = "Lock";
        appui_px_button(px + i * 108, y + 70, 100, 30, label, i == 1);
    }
    int ky = y + 120;
    const char* keys[] = {"Device", "Mount point", "Type", "Label", "UUID", "Capacity", "Unlocked as"};
    char used[64] = "-"; if (v->total) { char u[32], t[32]; size_text(v->used, u, sizeof(u)); size_text(v->total, t, sizeof(t)); snprintf(used, sizeof(used), "%s used of %s", u, t); }
    const char* values[] = {v->dev, v->mount[0] ? v->mount : "not mounted", v->fstype[0] ? v->fstype : "-", v->label[0] ? v->label : "-", v->uuid[0] ? v->uuid : "-", v->total ? used : size, v->mapper[0] ? v->mapper : "-"};
    for (int i = 0; i < 7; i++) { appui_px_text(px, ky + i * 26, keys[i], APPUI_F_SMALL, APPUI_SUBTLE); appui_px_text(px + 140, ky + i * 26, values[i], APPUI_F_SMALL, APPUI_TEXT); }
    if (v->total) { int bw = pw > 500 ? 500 : pw; appui_px_card(px, ky + 196, bw, 10, 5, 0x4a4a50); appui_px_card(px, ky + 196, (int)(bw * (v->used / (double)v->total)), 10, 5, APPUI_ACCENT); }
    appui_px_sep(x + SIDEBAR, y + h - 28, w - SIDEBAR); appui_px_text(x + SIDEBAR + 12, y + h - 22, status_text, APPUI_F_SMALL, APPUI_SUBTLE);
    if (sheet) {   /* the sheet: format, name, passphrases */
        int sw = 460, sh = sheet == SHEET_ENCRYPT ? 300 : sheet == SHEET_ERASE ? 220 : 170, sx = x + (w - sw) / 2, sy = y + 60;
        ui_shadow(sx, sy, sw, sh, 12, 16, 120, 6); appui_px_card(sx, sy, sw, sh, 12, APPUI_PANEL);
        const char* head = sheet == SHEET_ERASE ? "Erase" : sheet == SHEET_ENCRYPT ? "Encrypt and Erase" : "Unlock";
        char text[200]; snprintf(text, sizeof(text), "%s \"%s\"?", head, v->label[0] ? v->label : v->name); appui_px_text(sx + 20, sy + 16, text, APPUI_F_BOLD, APPUI_TEXT);
        int fy = sy + 50;
        if (sheet != SHEET_UNLOCK) {
            appui_px_text(sx + 20, fy + 6, "Format", APPUI_F_SMALL, APPUI_SUBTLE); appui_px_segment(sx + 110, fy, 320, 28, FORMATS, 3, sheet_format); fy += 40;
            appui_px_text(sx + 20, fy + 6, "Name", APPUI_F_SMALL, APPUI_SUBTLE); appui_px_field(sx + 110, fy, 320, 28, sheet_label, sheet_field == 0); fy += 40;
        }
        if (sheet != SHEET_ERASE) {
            char mask[130]; size_t n = strlen(sheet_secret); memset(mask, '*', n); mask[n] = 0;
            appui_px_text(sx + 20, fy + 6, "Passphrase", APPUI_F_SMALL, APPUI_SUBTLE); appui_px_secret_field(sx + 110, fy, 320, 28, mask, sheet_field == 1); fy += 40;
            if (sheet == SHEET_ENCRYPT) { n = strlen(sheet_secret2); memset(mask, '*', n); mask[n] = 0; appui_px_text(sx + 20, fy + 6, "Verify", APPUI_F_SMALL, APPUI_SUBTLE); appui_px_secret_field(sx + 110, fy, 320, 28, mask, sheet_field == 2); fy += 40; }
        }
        appui_px_button(sx + sw - 220, sy + sh - 44, 96, 30, "Cancel", false); appui_px_button(sx + sw - 114, sy + sh - 44, 96, 30, sheet == SHEET_UNLOCK ? "Unlock" : "Erase", true);
    }
}
static void click(int id, int cx, int cy) {
    int x, y, w, h; window_content_px(id, &x, &y, &w, &h); int px = cx + x, py = cy + y;
    if (sheet) {
        int sw = 460, sh = sheet == SHEET_ENCRYPT ? 300 : sheet == SHEET_ERASE ? 220 : 170, sx = x + (w - sw) / 2, sy = y + 60;
        if (py >= sy + sh - 44 && py < sy + sh - 14) { if (px >= sx + sw - 220 && px < sx + sw - 124) sheet = SHEET_NONE; else if (px >= sx + sw - 114 && px < sx + sw - 18) sheet_confirm(); return; }
        if (sheet != SHEET_UNLOCK && py >= sy + 50 && py < sy + 78 && px >= sx + 110 && px < sx + 430) { sheet_format = (px - sx - 110) * 3 / 320; return; }
        int fy = sy + 50 + (sheet != SHEET_UNLOCK ? 40 : 0);
        if (sheet != SHEET_UNLOCK && py >= fy && py < fy + 28) sheet_field = 0;
        else if (sheet != SHEET_ERASE) { int f0 = sheet == SHEET_UNLOCK ? sy + 50 : fy + 40; if (py >= f0 && py < f0 + 28) sheet_field = 1; else if (py >= f0 + 40 && py < f0 + 68) sheet_field = 2; }
        return;
    }
    if (px < x + SIDEBAR) { int i = (py - y - 30) / 30; if (py >= y + 30 && i >= 0 && i < nvol) sel = i; return; }
    int bx = x + SIDEBAR + 20; if (py < y + 70 || py >= y + 100 || px < bx) return;
    int i = (px - bx) / 108; if ((px - bx) % 108 >= 100) return;
    struct vol* v = nvol ? &vols[sel] : NULL; if (!v) return;
    static const char* const ops[] = {"check", "erase", "mount", "eject", "encrypt", "unlock"};
    if (i == 2 && v->mount[0]) action("unmount"); else if (i >= 0 && i < 6) action(ops[i]);
}
static void legacy_key(int id, char k) { (void)id; (void)k; }
int aurora_diskutil_open(void) {
    aurora_app_set_key_hook(key_hook); aurora_app_set_tick(tick);
    int id = window_create("Disk Utility", 0, 0, 120, 40, draw, legacy_key); if (id < 0) return id;
    window_set_on_click(id, click); scan();
    snprintf(status_text, sizeof(status_text), aurora_authz_available() ? "Internal disks and encryption ask for an administrator's password." : "No authorization broker: internal disks and encryption are not available here.");
    return id;
}
