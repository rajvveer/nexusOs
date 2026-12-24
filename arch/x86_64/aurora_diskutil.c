/* Disk Utility (aurora-app diskutil) and its privileged half (aurora-app diskutil-helper OP ...).
 *
 * The window lists the disks of /sys/block and their partitions (/sys/class/block/X/partition), with the kernel's blkid
 * properties (uevent: ID_FS_TYPE/LABEL/UUID), the mounts of /proc/self/mounts and the space of mounted volumes, and
 * offers First Aid, Erase (a whole disk gets a GPT with one partition; FAT32, exFAT, ext4), Mount / Unmount (at
 * /media/<user>/<label> like the automounter, aurora_media.c), Eject, and LUKS2 (encrypt while erasing; Unlock / Lock).
 *
 * Who runs an operation: the root disk service nexus-diskd (nexus_diskd.h), internal disks and encryption included. The
 * helper (`aurora-app diskutil-helper OP ...`, a child of the window) is its client: it checks the arguments, sends the
 * request and, when the service answers AUTH-REQUIRED (erasing and internal disks need an administrator; the user at the
 * screen mounts, ejects and unlocks removable drives without a password), shows Aurora's password dialog and repeats the
 * request with the password. The service checks everything itself: it refuses disks that hold a system mount (anything
 * mounted outside /media), names that are not plain /dev nodes, and another user's mounts without authorization.
 * Passphrases arrive on the helper's standard input, never as arguments. The tools (dosfstools, exfatprogs, e2fsprogs,
 * fdisk, cryptsetup-bin, fuse2fs) come from media_install.py --groups disktools or the Software application.
 * Lines "[64] AURORA DISKUTIL ..." for tests. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include "aurora_apps.h"
#include "aurora_host.h"
#include "aurora_launch.h"
#include "aurora_ui.h"
#include "nexus_diskd.h"
#include "../../kernel/macui.h"
#include "../../kernel/window.h"
extern void aurora_child_disconnect(void);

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
static bool lies_on(const char* leaf, const char* disk, int depth) {   /* LEAF is on DISK, also through encryption or RAID (its slaves) */
    char other[64], path[300]; disk_of(leaf, other, sizeof(other)); if (!strcmp(other, disk)) return true; if (depth > 4) return true;
    bool found = false;
    for (int raid = 0; raid < 2 && !found; raid++) {   /* a RAID names its members in md/dev-NAME */
        snprintf(path, sizeof(path), "/sys/class/block/%s/%s", leaf, raid ? "md" : "slaves"); DIR* d = opendir(path); struct dirent* e;
        while (d && !found && (e = readdir(d))) if (e->d_name[0] != '.' && (!raid || !strncmp(e->d_name, "dev-", 4))) found = lies_on(e->d_name + (raid ? 4 : 0), disk, depth + 1);
        if (d) closedir(d);
    }
    return found;
}
static bool system_disk(const char* name) {   /* a disk (or partition of one) with a mount outside /media; every disk when the system's own is not known */
    char disk[64]; disk_of(name, disk, sizeof(disk));
    FILE* f = fopen("/proc/self/mounts", "re"); if (!f) return true; char line[2048]; bool found = false;
    while (!found && fgets(line, sizeof(line), f)) {
        char* s = NULL; char* d = strtok_r(line, " ", &s); char* p = strtok_r(NULL, " ", &s); if (!d || !p) continue; unescape(d); unescape(p);
        if (strncmp(d, "/dev/", 5) || !strncmp(p, "/media/", 7) || !strncmp(p, "/run/media/", 11)) continue;
        char real[PATH_MAX], path[300]; const char* leaf = d + 5; if (!strncmp(leaf, "mapper/", 7) && realpath(d, real) && !strncmp(real, "/dev/", 5)) leaf = real + 5;
        snprintf(path, sizeof(path), "/sys/class/block/%.200s", leaf); if (!strcmp(p, "/") && access(path, F_OK)) found = true; else if (lies_on(leaf, disk, 0)) found = true;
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

/* ---------------------------------------------------------------- the helper: a client of nexus-diskd */
static int result(bool ok, const char* op, const char* dev, const char* detail) {
    printf("[64] AURORA DISKUTIL RESULT op=%s dev=%s ok=%d detail=%s\n", op, dev, ok, detail && *detail ? detail : "-"); fflush(stdout); return ok ? 0 : 1;
}
static bool read_secret(char* out, size_t size) {   /* one line from stdin (no echo involved: a pipe) */
    size_t n = 0; char c; while (n + 1 < size && read(0, &c, 1) == 1 && c != '\n') out[n++] = c; out[n] = 0; return n > 0;
}
static bool label_ok(const char* label, const char* type, char* clean, size_t size) {   /* the service checks it again */
    bool fat = !strcmp(type, "fat32"); size_t max = fat ? 11 : !strcmp(type, "exfat") ? 15 : 16, n = 0;
    for (const char* p = label; *p && n + 1 < size && n < max; p++) {
        unsigned char c = (unsigned char)*p; if (c < 32 || c == 127 || (fat && c > 127) || strchr("\"*/:<>?\\|", c)) return false;
        clean[n++] = fat ? (char)toupper(c) : (char)c;
    }
    clean[n] = 0; if (!n) snprintf(clean, size, "%s", fat ? "UNTITLED" : "Untitled");
    return strlen(label) <= max;
}
int diskutil_helper(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: aurora-app diskutil-helper format DEV fat32|exfat|ext4 LABEL | check DEV | mount DEV | unmount DEV | eject DISK |"
                                    " poweroff DISK | partition DISK gpt|dos | health DISK | luksformat DEV fat32|exfat|ext4 LABEL | unlock DEV | lock NAME"
                                    "   (passphrases on stdin)\n"); return 2; }
    static const struct { const char* op; const char* verb; int args; bool key; } OPS[] = {
        {"format", "FORMAT", 5, false}, {"luksformat", "LUKSFORMAT", 5, true}, {"partition", "PARTITION", 4, false}, {"check", "CHECK", 3, false},
        {"mount", "MOUNT", 3, false}, {"unmount", "UNMOUNT", 3, false}, {"eject", "EJECT", 3, false}, {"poweroff", "POWEROFF", 3, false},
        {"unlock", "UNLOCK", 3, true}, {"lock", "LOCK", 3, false}, {"health", "HEALTH", 3, false}};
    const char* op = argv[1]; const char* dev = argv[2]; int which = -1; for (unsigned i = 0; i < sizeof(OPS) / sizeof(*OPS); i++) if (!strcmp(OPS[i].op, op)) which = (int)i;
    if (which < 0) return result(false, op, dev, "unknown operation");
    if (!strcmp(op, "lock") ? !(safe_name(dev) || device_ok(dev)) : !device_ok(dev)) return result(false, op, dev, !strcmp(op, "lock") ? "bad name" : "not a device name");
    if (argc != OPS[which].args) return result(false, op, dev, "wrong number of arguments");
    char request[256], clean[32] = "", secret[256] = ""; static char reply[2048];
    if (OPS[which].args == 5) {
        if (strcmp(argv[3], "fat32") && strcmp(argv[3], "exfat") && strcmp(argv[3], "ext4")) return result(false, op, dev, "usage: DEV fat32|exfat|ext4 LABEL");
        if (!label_ok(argv[4], argv[3], clean, sizeof(clean))) return result(false, op, dev, "the name has characters or a length this format does not allow");
        snprintf(request, sizeof(request), "%s %s %s %s", OPS[which].verb, dev, argv[3], clean);
    } else if (OPS[which].args == 4) {
        if (strcmp(argv[3], "gpt") && strcmp(argv[3], "dos")) return result(false, op, dev, "usage: DISK gpt|dos");
        snprintf(request, sizeof(request), "%s %s %s", OPS[which].verb, dev, argv[3]);
    } else snprintf(request, sizeof(request), "%s %s", OPS[which].verb, dev);
    if (OPS[which].key && !read_secret(secret, sizeof(secret))) return result(false, op, dev, "no passphrase");
    bool reached = diskd_request(request, OPS[which].key ? secret : NULL, reply, sizeof(reply), true, "Disk Utility"); explicit_bzero(secret, sizeof(secret)); reply[strcspn(reply, "\n")] = 0;
    if (!reached) { printf("[64] AURORA DISKUTIL REFUSED op=%s why=no-service\n", op); fflush(stdout); return result(false, op, dev, "the disk service is not running"); }
    bool ok = !strncmp(reply, "OK", 2); const char* detail = ok ? (reply[2] == ' ' ? reply + 3 : "done") : !strncmp(reply, "ERROR ", 6) ? reply + 6 : !strcmp(reply, "DENIED cancelled") ? "cancelled" : reply;
    if (ok && OPS[which].args == 5) {   /* what was done, for tests */
        if (strcmp(detail, dev) && !strncmp(detail, "/dev/", 5) && strncmp(detail, "/dev/mapper/", 12)) printf("[64] AURORA DISKUTIL PARTITIONED dev=%s part=%s\n", dev, detail);
        if (OPS[which].key) printf("[64] AURORA DISKUTIL ENCRYPTED dev=%s mapper=%s\n", dev, detail);
        printf("[64] AURORA DISKUTIL FORMATTED dev=%s type=%s label=%s\n", detail, argv[3], clean); fflush(stdout);
    }
    return result(ok, op, dev, detail);
}

/* ---------------------------------------------------------------- the window */
struct vol { char name[48], dev[80], parent[48], model[64], fstype[24], label[64], uuid[64], mount[PATH_MAX], mapper[64]; unsigned long long bytes, used, total; bool disk, removable, usb, system, luks, dm; };
enum { ITEM = 1, SIDE_BAR, CHECK, ERASE, MOUNT, EJECT, UNLOCK, SHOW, SHADE, S_NAME, S_FORMAT, S_ENCRYPT, S_ONE, S_TWO, S_CANCEL, S_ERASE };
static struct vol vols[64], before[64]; static int nvol, nbefore, sel, win_w, win_h; static struct ui_scroll scroll; static uint64_t scanned_at;
static bool sheet, sheet_encrypt; static int sheet_format, sheet_focus; static struct ui_edit sheet_name, sheet_one, sheet_two; static char sheet_note[120];
static pid_t job = -1; static int job_out = -1; static char job_op[24], job_what[200], job_detail[300], job_buffer[4096], job_target[96]; static size_t job_used; static bool job_ok;

static int by_name(const void* a, const void* b) { const struct vol* x = a; const struct vol* y = b; const char* xa = x->disk ? x->name : x->parent; const char* ya = y->disk ? y->name : y->parent;
    int c = strcmp(xa, ya); if (c) return c; if (x->disk != y->disk) return x->disk ? -1 : 1; return strcmp(x->name, y->name); }
static bool opened_from(const struct vol* dm, const struct vol* luks) {   /* DM is the unlocked LUKS: the service names it luks-<device>; one opened by hand names its disk in slaves/ */
    if (!strncmp(dm->mapper, "luks-", 5)) return !strcmp(dm->mapper + 5, luks->name); if (!luks->disk) return false;
    char path[300]; snprintf(path, sizeof(path), "/sys/class/block/%s/slaves", dm->name); DIR* d = opendir(path); struct dirent* e; bool found = false;
    while (d && !found && (e = readdir(d))) found = !strcmp(e->d_name, luks->name); if (d) closedir(d); return found;
}
static bool scan(void) {   /* true: something changed */
    char keep[48]; snprintf(keep, sizeof(keep), "%s", nvol ? vols[sel].name : ""); memcpy(before, vols, sizeof(vols)); nbefore = nvol; nvol = 0; memset(vols, 0, sizeof(vols)); scanned_at = app_ms();
    DIR* d = opendir("/sys/class/block"); struct dirent* e;
    while (d && (e = readdir(d)) && nvol < 64) {
        if (e->d_name[0] == '.' || !strncmp(e->d_name, "ram", 3) || !strncmp(e->d_name, "zram", 4)) continue;
        struct vol* v = &vols[nvol]; snprintf(v->name, sizeof(v->name), "%s", e->d_name);
        char path[300], text[256]; snprintf(path, sizeof(path), "/sys/class/block/%s/size", v->name); read_attr(path, text, sizeof(text)); v->bytes = strtoull(text, NULL, 10) * 512;
        if (!v->bytes) { memset(v, 0, sizeof(*v)); continue; }
        snprintf(path, sizeof(path), "/sys/class/block/%s/partition", v->name); v->disk = access(path, F_OK) != 0;
        if (!v->disk) disk_of(v->name, v->parent, sizeof(v->parent));
        snprintf(path, sizeof(path), "/sys/class/block/%s/dm/name", v->name); read_attr(path, text, sizeof(text));
        if (text[0]) { v->dm = true; snprintf(v->dev, sizeof(v->dev), "/dev/mapper/%.60s", text); snprintf(v->mapper, sizeof(v->mapper), "%.60s", text); }
        else snprintf(v->dev, sizeof(v->dev), "/dev/%s", v->name);
        if (v->disk) { snprintf(path, sizeof(path), "/sys/block/%s/device/model", v->name); read_attr(path, v->model, sizeof(v->model)); snprintf(path, sizeof(path), "/sys/block/%s/removable", v->name); read_attr(path, text, sizeof(text)); v->removable = text[0] == '1'; }
        uevent_value(v->name, "ID_FS_TYPE", v->fstype, sizeof(v->fstype)); uevent_value(v->name, "ID_FS_LABEL", v->label, sizeof(v->label)); uevent_value(v->name, "ID_FS_UUID", v->uuid, sizeof(v->uuid));
        char bus[16]; uevent_value(v->name, "ID_BUS", bus, sizeof(bus)); v->usb = !strcmp(bus, "usb");
        v->luks = !strcmp(v->fstype, "crypto_LUKS"); v->system = !v->dm && system_disk(v->name);
        if (mount_of(v->dev, v->mount, sizeof(v->mount))) { struct statvfs s; if (!statvfs(v->mount, &s)) { v->total = (unsigned long long)s.f_blocks * s.f_frsize; v->used = v->total - (unsigned long long)s.f_bfree * s.f_frsize; } }
        nvol++;
    }
    if (d) closedir(d);
    qsort(vols, (size_t)nvol, sizeof(*vols), by_name);
    for (int i = 0; i < nvol; i++) if (vols[i].luks) for (int k = 0; k < nvol; k++) if (vols[k].dm && opened_from(&vols[k], &vols[i])) memcpy(vols[i].mapper, vols[k].mapper, sizeof(vols[i].mapper));
    sel = 0; for (int i = 0; i < nvol; i++) if (!strcmp(vols[i].name, keep)) sel = i;
    if (nvol == nbefore && !memcmp(vols, before, sizeof(vols))) return false;
    printf("[64] AURORA DISKUTIL LIST count=%d", nvol); for (int i = 0; i < nvol; i++) printf(" %s:%s:%s%s%s", vols[i].name, vols[i].fstype[0] ? vols[i].fstype : "-", vols[i].mount[0] ? "mounted" : "-", vols[i].system ? ":system" : "", vols[i].luks && vols[i].mapper[0] ? ":unlocked" : "");
    printf("\n"); fflush(stdout); return true;
}
static void size_text(unsigned long long b, char* out, size_t n) { if (b >= 1000000000000ULL) snprintf(out, n, "%.2f TB", b / 1e12); else if (b >= 1000000000ULL) snprintf(out, n, "%.1f GB", b / 1e9); else if (b >= 1000000ULL) snprintf(out, n, "%.1f MB", b / 1e6); else snprintf(out, n, "%llu KB", b / 1000); }
static const char* title_of(const struct vol* v) { return v->label[0] ? v->label : v->disk && v->model[0] ? v->model : v->name; }
static bool divided(const struct vol* v) { for (int i = 0; i < nvol; i++) if (vols[i].parent[0] && strcmp(vols[i].name, v->name) && !strcmp(vols[i].parent, v->name)) return true; return false; }   /* a disk with partitions */
static const char* kind_of(const struct vol* v) {
    static const char* const names[][2] = {{"vfat", "FAT32"}, {"exfat", "exFAT"}, {"ntfs", "NTFS"}, {"crypto_LUKS", "Encrypted (LUKS)"}, {"iso9660", "CD image"}, {"swap", "Swap space"}};
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++) if (!strcmp(names[i][0], v->fstype)) return names[i][1]; return v->fstype[0] ? v->fstype : v->disk && divided(v) ? "Disk with partitions" : "Not formatted";
}

/* ---- work: the helper, a client of the disk service ---- */
static void start_job(const char* op, char* const args[], int nargs, const char* input, const char* what) {   /* input: the passphrase or NULL */
    if (job > 0) { ui_toast("Wait until the running operation is finished"); return; }
    if (!diskd_available()) { ui_ask("Disks cannot be changed", "The disk service (nexus-diskd) does not run on this system.", "OK", 0, NULL); printf("[64] AURORA DISKUTIL REFUSED op=%s why=no-service\n", op); fflush(stdout); return; }
    int out[2], in[2]; if (pipe2(out, O_CLOEXEC)) return; if (pipe2(in, O_CLOEXEC)) { close(out[0]); close(out[1]); return; }
    char* argv[24]; int n = 0;
    argv[n++] = "/bin/aurora-app"; argv[n++] = "diskutil-helper"; argv[n++] = (char*)op; for (int i = 0; i < nargs && n < 23; i++) argv[n++] = args[i]; argv[n] = NULL;
    fflush(NULL); pid_t pid = fork(); if (pid < 0) { close(out[0]); close(out[1]); close(in[0]); close(in[1]); return; }
    if (!pid) { aurora_child_disconnect(); dup2(in[0], 0); dup2(out[1], 1); execv(argv[0], argv); _exit(127); }
    close(out[1]); close(in[0]); if (input) { size_t k = strlen(input); if (write(in[1], input, k) != (ssize_t)k || write(in[1], "\n", 1) != 1) {} }
    close(in[1]); job = pid; job_out = out[0]; fcntl(job_out, F_SETFL, O_NONBLOCK); app_watch(job_out); job_used = 0; job_detail[0] = job_target[0] = 0; job_ok = false; snprintf(job_op, sizeof(job_op), "%s", op); snprintf(job_what, sizeof(job_what), "%s", what);
    printf("[64] AURORA DISKUTIL START op=%s\n", op); fflush(stdout);
}
static void on_volume(const struct vol* v, const char* op, const char* verb) { char dev[80], what[200]; snprintf(dev, sizeof(dev), "%s", v->dev); char* a[] = {dev}; snprintf(what, sizeof(what), "%s %.60s (%s)", verb, title_of(v), v->name); start_job(op, a, 1, NULL, what); }
static const char* reason(const char* detail) {   /* the service's answer in plain words */
    static const char* const words[][2] = {{"not-an-administrator", "Only an administrator can do this."}, {"not-authorized", "You are not allowed to do this."}, {"throttled", "Too many wrong passwords. Try again later."},
        {"no-broker", "The authorization service (nexus-polkitd) is not running."}, {"no-authentication-agent", "The password window did not open."}, {"BUSY", "Another operation is running on this drive."}, {"holds the running system", "NexusOS runs from this disk."}};
    for (unsigned i = 0; i < sizeof(words) / sizeof(*words); i++) if (strstr(detail, words[i][0])) return words[i][1]; return detail;
}
static bool tick(void) {
    if (job <= 0) return !sheet && !ui_asking() && app_ms() - scanned_at > 2000 && scan();
    ssize_t n; while ((n = read(job_out, job_buffer + job_used, sizeof(job_buffer) - 1 - job_used)) > 0) { job_used += (size_t)n; if (job_used > sizeof(job_buffer) - 256) job_used = 0; } if (!n) app_watch(-1);
    job_buffer[job_used] = 0;
    for (char* nl; (nl = strchr(job_buffer, '\n'));) {   /* the helper's lines are passed on: tests read them on the console */
        *nl = 0; if (strstr(job_buffer, "[64] ")) { puts(job_buffer); fflush(stdout); }
        char* r = strstr(job_buffer, "AURORA DISKUTIL RESULT"); if (r) { char* detail = strstr(r, "detail="); job_ok = strstr(r, " ok=1") != NULL; snprintf(job_detail, sizeof(job_detail), "%s", detail ? detail + 7 : ""); if (job_ok && !strncmp(job_detail, "/dev/", 5)) snprintf(job_target, sizeof(job_target), "%.90s", job_detail); }
        size_t rest = job_used - (size_t)(nl + 1 - job_buffer); memmove(job_buffer, nl + 1, rest + 1); job_used = rest;
    }
    int status; if (waitpid(job, &status, WNOHANG) != job) return true;
    app_watch(-1); close(job_out); job_out = -1; job = -1; int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1; printf("[64] AURORA DISKUTIL DONE op=%s status=%d\n", job_op, code); fflush(stdout); scan();
    if (!job_detail[0]) ui_toast("The helper does not start"); else if (!job_ok && !strcmp(job_detail, "cancelled")) ui_toast("Cancelled"); else if (!job_ok) ui_ask("That did not work", reason(job_detail), "OK", 0, NULL);
    else if (!strcmp(job_op, "check")) ui_toast("First Aid found no problems that are left"); else if (!strcmp(job_op, "eject")) ui_toast(strstr(job_detail, "safe") ? "The drive can be unplugged" : "Ejected"); else if (!strcmp(job_op, "format") || !strcmp(job_op, "luksformat")) ui_toast("Erased"); else if (!strcmp(job_op, "unlock")) ui_toast("Unlocked"); else if (!strcmp(job_op, "lock")) ui_toast("Locked");
    if (job_ok && job_target[0] && (!strcmp(job_op, "format") || !strcmp(job_op, "luksformat") || !strcmp(job_op, "unlock"))) {   /* a new or unlocked volume is mounted at once */
        char target[96], what[140]; memcpy(target, job_target, sizeof(target)); char* a[] = {target}; snprintf(what, sizeof(what), "Mounting %s", target); start_job("mount", a, 1, NULL, what);
    }
    return true;
}
/* A missing program is offered in Software. true: it is there. */
static const char* missing; static void get_missing(bool yes) { if (yes && !app_start_aurora("software", missing)) ui_toast("Software does not start"); }
static bool have(const char* program, const char* package) {
    char path[64], text[200]; if (tool(program, path, sizeof(path))) return true; missing = package; snprintf(text, sizeof(text), "This needs the package %s, which is not on this computer yet.", package); ui_ask("One more piece is needed", text, "Open Software", UI_PRIMARY, get_missing);
    printf("[64] AURORA DISKUTIL MISSING tool=%s package=%s\n", program, package); fflush(stdout); return false;
}
static const char* const FORMATS[] = {"FAT32", "exFAT", "ext4"}; static const char* const FORMAT_ARG[] = {"fat32", "exfat", "ext4"}; static const char* const FORMAT_TOOL[] = {"mkfs.fat", "mkfs.exfat", "mkfs.ext4"}; static const char* const FORMAT_PACKAGE[] = {"dosfstools", "exfatprogs", "e2fsprogs"};
static const char* const FORMAT_TEXT[] = {"Works everywhere. Files up to 4 GB.", "Works on Windows, Mac and Linux, with files of any size.", "For NexusOS and Linux: keeps permissions and survives power cuts."};
static void wipe_sheet(void) { explicit_bzero(&sheet_one, sizeof(sheet_one)); explicit_bzero(&sheet_two, sizeof(sheet_two)); sheet = false; }
static void open_sheet(void) { const struct vol* v = &vols[sel]; sheet = true; sheet_encrypt = false; sheet_format = v->usb || v->removable ? 1 : 2; sheet_focus = S_NAME; sheet_note[0] = 0; ui_edit_set(&sheet_name, v->label[0] ? v->label : "Untitled"); ui_edit_all(&sheet_name); ui_edit_set(&sheet_one, ""); ui_edit_set(&sheet_two, ""); sheet_one.secret = sheet_two.secret = true; }
static void confirm_sheet(void) {
    struct vol* v = &vols[sel]; char what[200], clean[32]; sheet_note[0] = 0;
    if (!label_ok(sheet_name.text, FORMAT_ARG[sheet_format], clean, sizeof(clean))) { snprintf(sheet_note, sizeof(sheet_note), "The name is too long for %s or holds a character it does not allow.", FORMATS[sheet_format]); return; }
    if (sheet_encrypt && strlen(sheet_one.text) < 8) { snprintf(sheet_note, sizeof(sheet_note), "The password needs at least 8 characters."); return; } if (sheet_encrypt && strcmp(sheet_one.text, sheet_two.text)) { snprintf(sheet_note, sizeof(sheet_note), "The two passwords are not the same."); return; }
    if (!have(FORMAT_TOOL[sheet_format], FORMAT_PACKAGE[sheet_format]) || (v->disk && !have("sfdisk", "fdisk")) || (sheet_encrypt && !have("cryptsetup", "cryptsetup-bin"))) return;
    char dev[80], name[64]; snprintf(dev, sizeof(dev), "%s", v->dev); snprintf(name, sizeof(name), "%.60s", sheet_name.text); char* a[] = {dev, (char*)FORMAT_ARG[sheet_format], name}; snprintf(what, sizeof(what), "Erasing %.60s (%s) as %s%s", title_of(v), v->name, sheet_encrypt ? "encrypted " : "", FORMATS[sheet_format]);
    if (sheet_encrypt) start_job("luksformat", a, 3, sheet_one.text, what); else start_job("format", a, 3, NULL, what); wipe_sheet();
}
static void unlock_with(const char* password) { if (!password || !*password) return; struct vol* v = &vols[sel]; char dev[80], what[200]; snprintf(dev, sizeof(dev), "%s", v->dev); char* a[] = {dev}; snprintf(what, sizeof(what), "Unlocking %.60s (%s)", title_of(v), v->name); start_job("unlock", a, 1, password, what); }
static void action(int what) {
    if (!nvol) return; struct vol* v = &vols[sel];
    if (v->system && (what == ERASE || what == EJECT || what == CHECK)) { ui_toast("NexusOS runs from this disk"); printf("[64] AURORA DISKUTIL REFUSED op=%s why=system\n", what == ERASE ? "erase" : what == EJECT ? "eject" : "check"); fflush(stdout); return; }
    switch (what) {
    case CHECK: if (v->mount[0]) { ui_toast("Unmount it first"); return; } if (!strcmp(v->fstype, "vfat") ? !have("fsck.fat", "dosfstools") : !strcmp(v->fstype, "exfat") ? !have("fsck.exfat", "exfatprogs") : !strncmp(v->fstype, "ext", 3) && !have("e2fsck", "e2fsprogs")) return; on_volume(v, "check", "Checking"); break;
    case ERASE: open_sheet(); break; case MOUNT: if (v->mount[0]) on_volume(v, "unmount", "Unmounting"); else on_volume(v, "mount", "Mounting"); break; case EJECT: on_volume(v, "eject", "Ejecting"); break;
    case UNLOCK: if (v->mapper[0]) { char name[64], text[200]; memcpy(name, v->mapper, sizeof(name)); char* a[] = {name}; snprintf(text, sizeof(text), "Locking %.60s (%s)", title_of(v), v->name); start_job("lock", a, 1, NULL, text); } else if (have("cryptsetup", "cryptsetup-bin")) ui_ask_secret("Unlock this volume", "It is encrypted. Its password opens it until it is locked again or the computer is switched off.", "Unlock", 0, unlock_with); break;
    case SHOW: if (v->mount[0]) app_start_aurora("files", v->mount); break; default: break;
    }
}

/* ---- drawing ---- */
#define SIDE 236
static void draw_sheet(void) {
    const struct vol* v = &vols[sel]; char text[200]; int w = 440, h = sheet_encrypt ? 420 : 340, x = (win_w - w) / 2, y = (win_h - h) / 2; if (y < 20) y = 20; ui_hot(UI_ID(SHADE, 0), 0, 0, win_w, win_h); ui_tint(0, 0, win_w, win_h, 0, 0, 130);
    ui_shadow(x, y, w, h, 16, 24, 130, 10); ui_box(x, y, w, h, 16, 0x2A2B30); ui_stroke(x, y, w, h, 16, 34); int fx = x + 24, fw = w - 48; y += 34; snprintf(text, sizeof(text), "Erase \"%.60s\"?", title_of(v)); ui_txt_fit(fx, y, fw, text, 17, 1, UI_TEXT);
    char size[32]; size_text(v->bytes, size, sizeof(size)); snprintf(text, sizeof(text), "Everything on %s (%s%s) is lost. This cannot be undone.", v->name, size, v->usb ? ", USB" : ""); y = ui_para(fx, y + 14, fw, text, 13, 18, UI_SUB, 2) + 14;
    ui_entry(UI_ID(S_NAME, 0), fx, y, fw, 34, &sheet_name, sheet_focus == S_NAME, "Name", G_NONE, 0); y += 46; ui_segments(UI_ID(S_FORMAT, 0), fx, y, fw, 32, FORMATS, 3, sheet_format); y += 42; ui_txt_fit(fx, y + 6, fw, FORMAT_TEXT[sheet_format], 12, 0, UI_FAINT); y += 28;
    ui_txt(fx, y + 11, "Encrypt with a password", 13, 0, UI_TEXT); ui_switch(UI_ID(S_ENCRYPT, 0), fx + fw - 38, y, sheet_encrypt, 0); y += 36;
    if (sheet_encrypt) { ui_entry(UI_ID(S_ONE, 0), fx, y, fw, 34, &sheet_one, sheet_focus == S_ONE, "Password", G_LOCK, UI_SECRET); y += 40; ui_entry(UI_ID(S_TWO, 0), fx, y, fw, 34, &sheet_two, sheet_focus == S_TWO, "The same password again", G_LOCK, UI_SECRET); y += 40; }
    if (sheet_note[0]) ui_txt_fit(fx, y + 6, fw, sheet_note, 12, 0, UI_RED);
    y = (win_h - h) / 2; if (y < 20) y = 20; y += h - 54; ui_button(UI_ID(S_ERASE, 0), x + w - 24 - 96, y, 96, 32, "Erase", G_NONE, UI_DANGER); ui_button(UI_ID(S_CANCEL, 0), x + w - 24 - 96 - 10 - 90, y, 90, 32, "Cancel", G_NONE, 0);
}
static void fact(int x, int* y, int w, const char* label, const char* value, bool last) { ui_txt(x + 16, *y + 20, label, 13, 0, UI_SUB); ui_txt_fit(x + 150, *y + 20, w - 166, value, 13, 0, UI_TEXT); *y += 40; if (!last) ui_hair(x + 16, *y, w - 32); }
static void draw(int id, int a, int b, int c, int d) {
    (void)a; (void)b; (void)c; (void)d; window_content_px(id, NULL, NULL, &win_w, &win_h); int w = win_w, h = win_h, left = SIDE + 1; char text[300], size[32]; bool busy = job > 0;
    ui_fill(0, 0, SIDE, h, UI_SIDE); ui_vhair(SIDE, 0, h); ui_scroll_range(&scroll, h - UI_HEADER, nvol * 34 + 12); ui_clip(0, UI_HEADER, SIDE, h - UI_HEADER); int y = UI_HEADER + 4 - (int)scroll.pos;
    for (int i = 0; i < nvol; i++, y += 34) { const struct vol* v = &vols[i]; int in = v->disk ? 0 : 16; size_text(v->bytes, size, sizeof(size)); ui_side_item(UI_ID(ITEM, i), 8 + in, y, SIDE - 16 - in, v->luks ? G_LOCK : v->disk ? (v->usb ? G_EJECT : G_DISK) : G_LAYERS, v->system ? 0x8E8E93 : v->usb ? UI_ORANGE : ui_accent, title_of(v), size, i == sel); }
    ui_unclip(); ui_scrollbar(UI_ID(SIDE_BAR, 0), SIDE - 9, UI_HEADER, h - UI_HEADER, &scroll);
    if (!nvol) { ui_txt(left + 20, 26, "Disk Utility", 15, 1, UI_TEXT); ui_empty(left + (w - left) / 2, h / 2 - 20, G_DISK, "No disks", "Drives appear here when they are plugged in."); return; }
    const struct vol* v = &vols[sel]; bool volume = v->fstype[0] && !v->luks; int right = w - 14, off = busy ? UI_OFF : 0; ui_hair(left, UI_HEADER - 1, w - left);
#define TOOL(ID, LABEL, GLYPH, FLAGS) do { int bw = w > 760 ? ui_button_w(LABEL, GLYPH) : 34; right -= bw; if (w > 760) ui_button(UI_ID(ID, 0), right, 11, bw, 30, LABEL, GLYPH, (FLAGS) | off); else ui_icon_button(UI_ID(ID, 0), right, 9, 34, GLYPH, (FLAGS) | off, LABEL); right -= 8; } while (0)
    if (v->usb || v->removable) TOOL(EJECT, "Eject", G_EJECT, 0); if (v->luks) TOOL(UNLOCK, v->mapper[0] ? "Lock" : "Unlock", G_LOCK, 0); if (volume && !v->system) TOOL(MOUNT, v->mount[0] ? "Unmount" : "Mount", v->mount[0] ? G_CLOSE : G_OPEN, 0); TOOL(ERASE, "Erase", G_TRASH, v->system ? UI_OFF : 0); if (volume) TOOL(CHECK, "First Aid", G_SHIELD, v->system || v->mount[0] ? UI_OFF : 0);
#undef TOOL
    if (right - left > 100) ui_txt_fit(left + 20, 26, right - left - 30, "Disk Utility", 15, 1, UI_TEXT);
    int x = left + 28, pw = w - left - 56; y = UI_HEADER + 26; if (pw > 720) { x += (pw - 720) / 2; pw = 720; } ui_icon(v->disk ? ICON_DISKUTIL : ICON_FOLDER, x, y, 64); ui_txt_fit(x + 82, y + 20, pw - 82, title_of(v), 22, 1, UI_TEXT); size_text(v->bytes, size, sizeof(size));
    snprintf(text, sizeof(text), "%s, %s%s%s", kind_of(v), size, v->usb ? ", USB" : "", v->system ? ", NexusOS runs from it" : ""); ui_txt_fit(x + 82, y + 46, pw - 82, text, 13, 0, UI_SUB); y += 88;
    if (v->total) {
        char used[32], room[32]; size_text(v->used, used, sizeof(used)); size_text(v->total - v->used, room, sizeof(room)); ui_card(x, y, pw, 92); ui_txt(x + 16, y + 24, "Space", 13, 1, UI_TEXT); int part = (int)(v->used * 1000 / v->total); ui_progress(x + 16, y + 42, pw - 32, 10, part, part > 900 ? UI_RED : ui_accent);
        snprintf(text, sizeof(text), "%s used", used); ui_dot(x + 20, y + 71, 4, part > 900 ? UI_RED : ui_accent); ui_txt(x + 32, y + 71, text, 12, 0, UI_SUB); snprintf(text, sizeof(text), "%s free", room); ui_txt_r(x + pw - 16, y + 71, text, 12, 0, UI_SUB); y += 106;
    }
    bool place = v->mount[0] || v->fstype[0]; int rows = 2 + place + (v->uuid[0] != 0) + (v->mapper[0] && v->luks); ui_card(x, y, pw, rows * 40); int row = 0;
    fact(x, &y, pw, "Device", v->dev, ++row == rows); fact(x, &y, pw, "Format", kind_of(v), ++row == rows);
    if (v->mount[0]) { ui_button(UI_ID(SHOW, 0), x + pw - 76, y + 7, 64, 26, "Show", G_NONE, UI_SMALL); fact(x, &y, pw - 76, "Mounted at", v->mount, true); row++; if (row < rows) ui_hair(x + 16, y, pw - 32); } else if (place) fact(x, &y, pw, "Mounted at", v->luks ? "It is locked or its volume is listed on its own" : "Not mounted", ++row == rows);
    if (v->uuid[0]) fact(x, &y, pw, "Identifier", v->uuid, ++row == rows); if (v->mapper[0] && v->luks) fact(x, &y, pw, "Unlocked as", v->mapper, true);
    if (busy) { int bw = 380 < pw ? 380 : pw, bx = left + (w - left - bw) / 2, by = h - 72; ui_tint(bx, by, bw, 52, 14, 0x2F3036, 245); ui_stroke(bx, by, bw, 52, 14, 34); ui_txt_fit(bx + 18, by + 20, bw - 36, job_what, 13, 1, UI_TEXT); int at = (int)(app_ms() / 3 % 1300) - 300, from = at < 0 ? 0 : at, to = at + 300 > 1000 ? 1000 : at + 300; ui_box(bx + 18, by + 34, bw - 36, 4, 2, UI_FIELD); if (to > from) ui_box(bx + 18 + (bw - 36) * from / 1000, by + 34, (bw - 36) * (to - from) / 1000 + 1, 4, 2, ui_accent); app_animate(); }
    if (sheet) draw_sheet();
}

/* ---- input ---- */
static struct ui_edit* field(void) { return sheet_focus == S_ONE ? &sheet_one : sheet_focus == S_TWO ? &sheet_two : &sheet_name; }
static void click(int id, int x, int y) {
    (void)id; int hit = ui_at(x, y), kind = UI_KIND(hit), i = UI_INDEX(hit);
    switch (kind) {
    case ITEM: if (i < nvol) sel = i; break; case CHECK: case ERASE: case MOUNT: case EJECT: case UNLOCK: case SHOW: action(kind); break;
    case S_NAME: case S_ONE: case S_TWO: sheet_focus = kind; ui_edit_click(field(), hit, x); break; case S_FORMAT: sheet_format = i; break; case S_ENCRYPT: sheet_encrypt = !sheet_encrypt; sheet_note[0] = 0; sheet_focus = sheet_encrypt ? S_ONE : S_NAME; break; case S_CANCEL: wipe_sheet(); break; case S_ERASE: confirm_sheet(); break; default: break;
    }
}
static void drag(int x, int y, int phase) { static int what; if (!phase) what = UI_KIND(ui_at(x, y)); if (what == SIDE_BAR) ui_scroll_drag(&scroll, y, UI_HEADER, win_h - UI_HEADER, phase); }
static void wheel(int x, int y, int dx, int dy) { (void)y; (void)dx; if (x < SIDE && !sheet) ui_scroll_by(&scroll, dy); }
static bool key(uint32_t sym, unsigned mods, const char* utf8) {
    if (sheet) {
        if (sym == XKB_KEY_Escape) wipe_sheet(); else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) confirm_sheet(); else if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) { if (sheet_encrypt) sheet_focus = sheet_focus == S_NAME ? S_ONE : sheet_focus == S_ONE ? S_TWO : S_NAME; }
        else if (ui_edit_key(field(), sym, mods, utf8)) sheet_note[0] = 0;
        return true;
    }
    if (mods & (APP_ALT | APP_SUPER)) return false; if (mods & APP_CTRL) { if (sym != XKB_KEY_r && sym != XKB_KEY_R) return false; scan(); return true; }
    if ((sym == XKB_KEY_Up && sel > 0) || (sym == XKB_KEY_Down && sel + 1 < nvol)) { sel += sym == XKB_KEY_Up ? -1 : 1; ui_scroll_show(&scroll, sel * 34, sel * 34 + 40); return true; }
    return false;
}
static bool closing(void) { if (job > 0) { ui_toast("Wait until the running operation is finished"); return false; } wipe_sheet(); return true; }
int diskutil_app_open(void) {
    static const struct app_hooks hooks = {.key = key, .wheel = wheel, .drag = drag, .tick = tick, .tick_ms = 250, .close = closing}; int id = window_create("Disk Utility", 0, 0, 110, 38, draw, NULL); if (id < 0) return id;
    signal(SIGPIPE, SIG_IGN); app_size(900, 580, 560, 420); app_unified(UI_HEADER); app_hooks(&hooks); window_set_on_click(id, click); scan(); return id;
}
