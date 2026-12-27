/* The root disk service nexus-diskd and the session without block devices (tests/test_x64_diskd.py, desk3b).
 * /sbin/init on a test disk (root via /nexus/init-as-root) with /usr/libexec/{nexus-diskd,nexus-polkitd,nexus-auth},
 * /usr/bin/udisksctl, accounts nexus (uid 1000, administrator, password) and alice (1001, not an administrator); QEMU
 * attaches a 64 MiB USB stick (FAT32 "TESTSTICK" in an MBR partition, /HELLO.TXT), a 32 MiB USB stick (FAT32 "SPARE",
 * pulled out by the host while mounted) and a 16 MiB second NVMe disk (FAT32 "INTERNAL"). It starts the broker and the
 * service as Aurora's root phase does, then checks:
 *   - the owner rule is gone: USB nodes root:disk 0660, uid 1000 cannot open them, mount(2) them (EPERM) or BLKRRPART
 *   - the broker's ACTIONS list the udisks2 rows with active=yes for mounting
 *   - the console user (1000) mounts the stick without a password (/media/nexus/TESTSTICK, nosuid,nodev, uid=1000),
 *     reads and writes it; alice (1001, not the console user) is denied (not an administrator)
 *   - FORMAT without authorization -> AUTH-REQUIRED modify-device, a wrong password -> DENIED, the right one -> OK (exFAT,
 *     GPT + one partition), kept 5 minutes (a second change without a password); PARTITION dos; ext4 with the root
 *     directory owned by the caller; First Aid; LUKS format/unlock(wrong key refused)/lock
 *   - an internal disk needs an administrator (filesystem-mount-system); the system disk is never formatted or ejected
 *   - HEALTH on the NVMe disk (SMART log) and UNSUPPORTED on USB; udisksctl mount/unmount/info/status
 *   - a stick pulled out while mounted is lazily unmounted by the service; power-off stops the other one
 *   - hostile requests (oversized, NUL, stalled, bad names, bad labels, extra lines, unknown verbs, too many clients)
 *   - /media/<user> is root's: a link planted there is not followed, a folder of the user's is taken back (0750, his group)
 *   - AUTOMOUNT: only pid 1 (Aurora) may ask, only for the user who has the screen; that user's drive is read by nobody else
 *   - the settings files of the desktop (aurora_conf.h; ext4 root): a FIFO, a link, a large and a foreign file are refused at
 *     once, nothing is written through a planted link or into a foreign folder
 *   - volume names with spaces and other letters; an ext4 stick is nosuid,nodev from the moment it appears
 *   - formatting a partition closes the encrypted volume that is open on it; another user cannot lock it, nor open what root
 *     unlocked; the volume of a stick that was pulled out is closed
 * Output "[64] DISKD TEST PASS ..." per group, "[64] DISKD TEST ALL PASSED" at the end. Tool-dependent groups (mkfs,
 * sfdisk, cryptsetup: media_install.py disktools) say SKIP when the tools are absent (the ext4 test image). */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/fs.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#include "aurora_conf.h"
#include "nexus_diskd.h"

#define PR_NEXUS_SEAT 0x4E585301   /* the user who has the screen (seat.c) */
#define NEXUS_PW "nexusPass1"
static int failures;
#define CHECK(c) do { if (!(c)) { printf("[64] DISKD TEST FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); failures++; } } while (0)
static char stick[16], spare[16], internal[32];   /* sda/sdb, nvme1n1 */
static bool tools;

static bool starts(const char* text, const char* prefix) { return !strncmp(text, prefix, strlen(prefix)); }
static bool raw(const void* request, size_t length, char* reply, size_t size, bool close_write, int timeout_s) {
    reply[0] = 0;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return false;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", DISKD_SOCKET);
    struct timeval tv = {timeout_s, 0}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t used = 0;
    bool ok = !connect(s, (struct sockaddr*)&a, sizeof(a)) && (length == 0 || write(s, request, length) == (ssize_t)length);
    if (ok && close_write) shutdown(s, SHUT_WR);
    while (ok && used + 1 < size) { ssize_t n = read(s, reply + used, size - 1 - used); if (n <= 0) break; used += (size_t)n; }
    reply[used] = 0; close(s); reply[strcspn(reply, "\n")] = 0;
    return ok && used > 0;
}
/* one request (+ optional AUTH / KEY lines), the first reply line */
static const char* ask(const char* request, const char* password, const char* key) {
    static char reply[4096]; char text[1024];
    snprintf(text, sizeof(text), "%s\n%s%s%s%s%s%s", request, password ? "AUTH " : "", password ? password : "", password ? "\n" : "", key ? "KEY " : "", key ? key : "", key ? "\n" : "");
    if (!raw(text, strlen(text), reply, sizeof(reply), true, 300)) snprintf(reply, sizeof(reply), "(no reply)");
    printf("[64] DISKD TEST uid=%d %s -> %s\n", (int)getuid(), request, reply); fflush(stdout);
    return reply;
}
static int as_user(unsigned uid, void (*body)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) {
        if (setgroups(0, NULL) || setresgid(uid, uid, uid) || setresuid(uid, uid, uid)) _exit(90);
        failures = 0; body(); fflush(stdout); _exit(failures ? 1 : 0);
    }
    int status = 0; waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 99;
}
static pid_t start(const char* path, const char* name, const char* socket_path) {
    pid_t pid = fork(); if (!pid) { execl(path, name, (char*)NULL); _exit(127); }
    for (int i = 0; i < 100; i++) { struct stat st; if (!stat(socket_path, &st) && S_ISSOCK(st.st_mode)) return pid; usleep(100000); }
    return -1;
}
static unsigned long long sectors(const char* name) {
    char path[128], text[32] = ""; snprintf(path, sizeof(path), "/sys/block/%s/size", name);
    int fd = open(path, O_RDONLY); if (fd < 0) return 0; ssize_t n = read(fd, text, sizeof(text) - 1); close(fd); if (n > 0) text[n] = 0;
    return strtoull(text, NULL, 10);
}
static void find_disks(void) {
    for (int i = 0; i < 100 && (!stick[0] || !spare[0] || !internal[0]); i++) {
        DIR* d = opendir("/sys/block"); struct dirent* e;
        while (d && (e = readdir(d))) {
            unsigned long long s = sectors(e->d_name);
            if (!strncmp(e->d_name, "sd", 2) && s == 131072) snprintf(stick, sizeof(stick), "%s", e->d_name);
            if (!strncmp(e->d_name, "sd", 2) && s == 65536) snprintf(spare, sizeof(spare), "%s", e->d_name);
            if (!strncmp(e->d_name, "nvme", 4) && s == 32768) snprintf(internal, sizeof(internal), "%s", e->d_name);
        }
        if (d) closedir(d);
        if (!stick[0] || !spare[0] || !internal[0]) usleep(100000);
    }
    printf("[64] DISKD TEST disks stick=%s spare=%s internal=%s\n", stick, spare, internal); fflush(stdout);
}
static bool mount_line(const char* point, char* line, size_t size) {   /* the /proc/mounts line of point */
    FILE* f = fopen("/proc/self/mounts", "re"); if (!f) return false; char l[1024]; bool found = false;
    while (fgets(l, sizeof(l), f)) { char p[512]; if (sscanf(l, "%*s %511s", p) == 1 && !strcmp(p, point)) { snprintf(line, size, "%s", l); found = true; } }
    fclose(f); return found;
}
static bool exists(const char* path) { struct stat st; return !stat(path, &st); }

/* A child that reads the mount table again and again: 0 when POINT was nosuid,nodev in every reading since it appeared */
static pid_t watch_flags(const char* point) {
    fflush(stdout); pid_t pid = fork(); if (pid) return pid;
    char line[512]; struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a); unsigned seen = 0;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &b); if (b.tv_sec - a.tv_sec > 30) break;
        if (!mount_line(point, line, sizeof(line))) { if (seen) break; continue; }
        if (!strstr(line, "nosuid") || !strstr(line, "nodev")) { printf("[64] DISKD TEST UNSAFE FLAGS reading=%u %s", seen, line); fflush(stdout); _exit(1); }
        seen++;
    }
    printf("[64] DISKD TEST flags of %s right in %u readings\n", point, seen); fflush(stdout); _exit(seen ? 0 : 2);
}
static bool watched(pid_t pid) { int status = 0; return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status); }

/* ---- groups (run as the uid noted) ---- */
static bool posix_root;
static void planted_link(void) {   /* uid 1000; main() made /media/nexus the user's, with the stick's name a link to /etc */
    char req[128], line[512]; snprintf(req, sizeof(req), "MOUNT /dev/%s1", stick);
    CHECK(starts(ask(req, NULL, NULL), "OK /media/nexus/TESTSTICK1"));
    CHECK(!mount_line("/etc", line, sizeof(line)) && exists("/etc/passwd"));
    struct stat st; CHECK(stat("/media/nexus", &st) == 0 && st.st_uid == 0 && st.st_gid == 1000 && (st.st_mode & 07777) == 0750);
    errno = 0; CHECK(symlink("/etc", "/media/nexus/EVIL") < 0 && errno == EACCES);
    CHECK(starts(ask("UNMOUNT /media/nexus/TESTSTICK1", NULL, NULL), "OK"));
    printf("[64] DISKD TEST PASS a link in /media/nexus is not followed, the folder is root's again\n");
}
static void not_my_media(void) {   /* uid 1001, while the console user's stick is mounted */
    struct stat st; if (posix_root) { errno = 0; CHECK(stat("/media/nexus/TESTSTICK", &st) < 0 && errno == EACCES); }   /* (a FAT32 root has no permissions: there the mount's masks keep her out) */
    errno = 0; CHECK(open("/media/nexus/TESTSTICK/HELLO.TXT", O_RDONLY | O_CLOEXEC) < 0 && errno == EACCES);
    printf("[64] DISKD TEST PASS another user cannot read the console user's stick\n");
}
static void not_the_desktop(void) { char req[128]; snprintf(req, sizeof(req), "AUTOMOUNT /dev/%s1 1000", stick); CHECK(starts(ask(req, NULL, NULL), "DENIED only the desktop")); }   /* uid 1000, but not pid 1 */
static void her_drive(void) {   /* uid 1001 */
    struct stat st; CHECK(stat("/media/alice/TESTSTICK/HELLO.TXT", &st) == 0 && st.st_uid == 1001 && !(st.st_mode & 077));
    int fd = open("/media/alice/TESTSTICK/hers.txt", O_WRONLY | O_CREAT | O_CLOEXEC, 0644); CHECK(fd >= 0); if (fd >= 0) close(fd);
}
static void not_his_drive(void) { errno = 0; CHECK(open("/media/alice/TESTSTICK/HELLO.TXT", O_RDONLY | O_CLOEXEC) < 0 && errno == EACCES); }   /* uid 1000 */
static void automount(void) {   /* pid 1, as Aurora: a drive that is plugged in while alice has the screen */
    char req[128]; snprintf(req, sizeof(req), "AUTOMOUNT /dev/%s1 1001", stick);
    CHECK(as_user(1000, not_the_desktop) == 0);
    CHECK(starts(ask(req, NULL, NULL), "DENIED user 1001 does not have the screen"));
    CHECK(prctl(PR_NEXUS_SEAT, 1, 1001, 0, 0) == 0); CHECK(starts(ask(req, NULL, NULL), "OK /media/alice/TESTSTICK"));
    CHECK(as_user(1001, her_drive) == 0); CHECK(as_user(1000, not_his_drive) == 0);
    CHECK(prctl(PR_NEXUS_SEAT, 1, 1000, 0, 0) == 0); CHECK(starts(ask("UNMOUNT /media/alice/TESTSTICK", NULL, NULL), "OK"));
    snprintf(req, sizeof(req), "AUTOMOUNT /dev/%s1 -1", stick); CHECK(starts(ask(req, NULL, NULL), "INVALID usage"));
    printf("[64] DISKD TEST PASS the desktop has a drive mounted for the user at the screen, who alone can read it\n");
}
/* What Aurora reads and writes below a home folder, with what a program of the user can put there. main() made alice's things. */
#define CONF "/tmp/diskd-conf"
static bool holds(const char* path, const char* text) {
    char b[64] = ""; int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return false;
    ssize_t n = read(fd, b, sizeof(b) - 1); close(fd); return n >= 0 && !strcmp(b, text);
}
static bool refused(const char* path, int error) {
    errno = 0; FILE* f = aurora_conf_read(path); int e = errno; if (!f && e == error) return true;
    printf("[64] DISKD TEST settings file %s: %s, errno %d instead of %d\n", path, f ? "opened" : "refused", e, error); if (f) fclose(f);
    return false;
}
static void settings_files(void) {   /* uid 1000 */
    alarm(20);   /* an open that waits for a FIFO's other side ends the test */
    char line[32] = ""; struct stat st;
    CHECK(aurora_conf_save(CONF "/a.conf", "a=1\n", 4, true) && aurora_conf_save(CONF "/a.conf", "a=2\n", 4, false) && holds(CONF "/a.conf", "a=2\n"));
    FILE* f = aurora_conf_read(CONF "/a.conf"); CHECK(f && fgets(line, sizeof(line), f) && !strcmp(line, "a=2\n") && !fgets(line, sizeof(line), f)); if (f) fclose(f);
    CHECK(refused(CONF "/none.conf", ENOENT)); CHECK(refused(CONF, EINVAL)); CHECK(refused(CONF "/alice.conf", EPERM));
    int fd = open(CONF "/big.conf", O_WRONLY | O_CREAT | O_CLOEXEC, 0644); CHECK(fd >= 0 && !ftruncate(fd, AURORA_CONF_MAX + 1)); if (fd >= 0) close(fd); CHECK(refused(CONF "/big.conf", EFBIG));
    CHECK(!mkfifo(CONF "/fifo.conf", 0600) && refused(CONF "/fifo.conf", EINVAL));
    CHECK(!symlink(CONF "/a.conf", CONF "/link.conf") && refused(CONF "/link.conf", ELOOP));
    f = aurora_conf_open(CONF "/link.conf", 0); CHECK(f != NULL); if (f) fclose(f);   /* where a link is allowed (login items) */
    CHECK(aurora_conf_save(CONF "/victim", "keep\n", 5, false));
    CHECK(!symlink(CONF "/victim", CONF "/a.conf.new") && aurora_conf_save(CONF "/a.conf", "a=3\n", 4, true) && holds(CONF "/a.conf", "a=3\n") && !lstat(CONF "/a.conf", &st) && S_ISREG(st.st_mode));
    CHECK(!symlink(CONF "/victim", CONF "/b.conf") && aurora_conf_save(CONF "/b.conf", "b=1\n", 4, false) && holds(CONF "/b.conf", "b=1\n") && !lstat(CONF "/b.conf", &st) && S_ISREG(st.st_mode));
    CHECK(!mkfifo(CONF "/c.conf.new", 0600) && aurora_conf_save(CONF "/c.conf", "c=1\n", 4, false) && holds(CONF "/c.conf", "c=1\n"));
    CHECK(holds(CONF "/victim", "keep\n"));
    CHECK(!symlink(CONF, CONF "/folder") && !aurora_conf_save(CONF "/folder/a.conf", "x\n", 2, false) && holds(CONF "/a.conf", "a=3\n"));
    errno = 0; CHECK(!aurora_conf_save(CONF "-alice/a.conf", "x\n", 2, false) && errno == EPERM && !exists(CONF "-alice/a.conf") && !exists(CONF "-alice/a.conf.new"));
    alarm(0); printf("[64] DISKD TEST PASS settings files: a FIFO, a link, a folder, a large and a foreign file are refused at once; nothing is written through a link or into a foreign folder\n");
}
static void no_owner_rule(void) {   /* uid 1000 */
    char dev[64], part[64]; snprintf(dev, sizeof(dev), "/dev/%s", stick); snprintf(part, sizeof(part), "/dev/%s1", stick);
    struct stat st; CHECK(stat(dev, &st) == 0 && S_ISBLK(st.st_mode) && st.st_uid == 0 && st.st_gid == 6 && (st.st_mode & 0777) == 0660);
    errno = 0; CHECK(open(dev, O_RDONLY | O_CLOEXEC) < 0 && errno == EACCES);
    errno = 0; CHECK(open(part, O_RDWR | O_CLOEXEC) < 0 && errno == EACCES);
    mkdir("/tmp/diskdtest-mnt", 0700);
    errno = 0; CHECK(mount(part, "/media/nexus/EVIL", "vfat", MS_NOSUID | MS_NODEV, "uid=1000") < 0 && (errno == EPERM || errno == ENOENT));
    errno = 0; CHECK(mount(part, "/tmp/diskdtest-mnt", "vfat", MS_NOSUID | MS_NODEV, "uid=1000") < 0 && errno == EPERM);
    rmdir("/tmp/diskdtest-mnt");
    printf("[64] DISKD TEST PASS owner rule gone: USB nodes root:disk 0660, open EACCES, mount EPERM for uid 1000\n");
}
static void session_mount(void) {   /* uid 1000, the console user */
    char part[64], text[512]; snprintf(part, sizeof(part), "/dev/%s1", stick);
    char req[128]; snprintf(req, sizeof(req), "MOUNT %s", part);
    const char* r = ask(req, NULL, NULL); CHECK(starts(r, "OK /media/nexus/TESTSTICK"));
    char point[256]; snprintf(point, sizeof(point), "%s", starts(r, "OK ") ? r + 3 : "/media/nexus/TESTSTICK");
    CHECK(mount_line(point, text, sizeof(text)) && strstr(text, "vfat") && strstr(text, "nosuid") && strstr(text, "nodev") && strstr(text, "uid=1000") && strstr(text, "fmask=0077") && strstr(text, "dmask=0077"));
    char path[300]; snprintf(path, sizeof(path), "%s/HELLO.TXT", point);
    int fd = open(path, O_RDONLY); char buf[64] = ""; CHECK(fd >= 0 && read(fd, buf, sizeof(buf) - 1) > 0 && starts(buf, "hello from the host")); if (fd >= 0) close(fd);
    snprintf(path, sizeof(path), "%s/from-session.txt", point);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644); CHECK(fd >= 0 && write(fd, "session\n", 8) == 8); if (fd >= 0) close(fd);
    struct stat st; CHECK(stat(path, &st) == 0 && st.st_uid == 1000 && !(st.st_mode & 077));
    r = ask(req, NULL, NULL); CHECK(starts(r, "OK /media/nexus/TESTSTICK"));   /* mounting again: the same point */
    printf("[64] DISKD TEST PASS the console user mounts removable media without a password (%s)\n", point);
}
static void other_user(void) {   /* uid 1001, not the console user, not an administrator */
    char req[128]; snprintf(req, sizeof(req), "UNMOUNT /dev/%s1", stick);
    CHECK(starts(ask(req, NULL, NULL), "DENIED not-an-administrator"));
    snprintf(req, sizeof(req), "MOUNT /dev/%s1", spare);
    CHECK(starts(ask(req, NULL, NULL), "DENIED not-an-administrator"));   /* filesystem-mount: auth_admin outside the active session */
    snprintf(req, sizeof(req), "HEALTH /dev/%s", internal);
    CHECK(starts(ask(req, NULL, NULL), "DENIED not-an-administrator"));
    printf("[64] DISKD TEST PASS another (inactive, non-administrator) user is denied\n");
}
static void modify(void) {   /* uid 1000 */
    char req[160], text[512]; const char* r;
    snprintf(req, sizeof(req), "FORMAT /dev/%s exfat NEWVOL", stick);
    CHECK(starts(ask(req, NULL, NULL), "AUTH-REQUIRED org.freedesktop.udisks2.modify-device"));
    CHECK(starts(ask(req, "wrong-password", NULL), "DENIED"));
    CHECK(exists("/media/nexus/TESTSTICK"));   /* nothing happened: still mounted */
    if (!tools) { printf("[64] DISKD TEST SKIP format/partition/luks: the disk tools are not installed\n"); return; }
    r = ask(req, NEXUS_PW, NULL); CHECK(starts(r, "OK /dev/"));
    CHECK(!exists("/media/nexus/TESTSTICK"));   /* unmounted first, its directory removed */
    char part[64]; snprintf(part, sizeof(part), "%s", starts(r, "OK ") ? r + 3 : "/dev/sda1");
    snprintf(req, sizeof(req), "MOUNT %s", part); r = ask(req, NULL, NULL); CHECK(starts(r, "OK /media/nexus/NEWVOL"));
    CHECK(mount_line("/media/nexus/NEWVOL", text, sizeof(text)) && strstr(text, "exfat") && strstr(text, "fmask=0077") && strstr(text, "dmask=0077"));
    snprintf(req, sizeof(req), "UNMOUNT /media/nexus/NEWVOL"); CHECK(starts(ask(req, NULL, NULL), "OK"));
    /* names: 11 characters fit exFAT (a longer one is refused before anything is written), spaces and other letters */
    snprintf(req, sizeof(req), "FORMAT %s exfat TwelveLetter", part); CHECK(starts(ask(req, NEXUS_PW, NULL), "INVALID the name"));
    snprintf(req, sizeof(req), "MOUNT %s", part); CHECK(starts(ask(req, NULL, NULL), "OK /media/nexus/NEWVOL"));
    snprintf(req, sizeof(req), "FORMAT %s exfat Fotos \xc3\xbc 24", part); CHECK(starts(ask(req, NULL, NULL), "OK"));
    snprintf(req, sizeof(req), "MOUNT %s", part); CHECK(!strcmp(ask(req, NULL, NULL), "OK /media/nexus/Fotos \xc3\xbc 24"));
    CHECK(exists("/media/nexus/Fotos \xc3\xbc 24"));
    CHECK(starts(ask("DETACH /media/nexus/Fotos \xc3\xbc 24", NULL, NULL), "INVALID the device is still present"));
    CHECK(starts(ask("UNMOUNT /media/nexus/Fotos \xc3\xbc 24", NULL, NULL), "OK") && !exists("/media/nexus/Fotos \xc3\xbc 24"));
    /* kept (auth_admin_keep): the next change needs no password */
    snprintf(req, sizeof(req), "PARTITION /dev/%s dos", stick); r = ask(req, NULL, NULL); CHECK(starts(r, "OK /dev/"));
    snprintf(req, sizeof(req), "FORMAT %s ext4 LinuxVol", part); CHECK(starts(ask(req, NULL, NULL), "OK"));
    pid_t watcher = watch_flags("/media/nexus/LinuxVol");
    snprintf(req, sizeof(req), "MOUNT %s", part); r = ask(req, NULL, NULL); CHECK(starts(r, "OK /media/nexus/LinuxVol"));
    struct stat st; CHECK(stat("/media/nexus/LinuxVol", &st) == 0 && st.st_uid == 1000);   /* take-ownership */
    int fd = open("/media/nexus/LinuxVol/mine.txt", O_WRONLY | O_CREAT, 0644); CHECK(fd >= 0); if (fd >= 0) close(fd);
    usleep(200000); CHECK(starts(ask("UNMOUNT /media/nexus/LinuxVol", NULL, NULL), "OK")); CHECK(watched(watcher));
    snprintf(req, sizeof(req), "CHECK %s", part); CHECK(starts(ask(req, NULL, NULL), "OK"));
    snprintf(req, sizeof(req), "FORMAT %s fat32 bad/name", part); CHECK(starts(ask(req, NULL, NULL), "INVALID the name"));
    /* LUKS */
    snprintf(req, sizeof(req), "LUKSFORMAT %s fat32 SECRET", part); CHECK(starts(ask(req, NULL, "short"), "INVALID the passphrase"));
    r = ask(req, NULL, "correct horse battery"); CHECK(starts(r, "OK /dev/mapper/luks-"));
    char mapper[96]; snprintf(mapper, sizeof(mapper), "%s", starts(r, "OK ") ? r + 3 : "/dev/mapper/luks-sda1");
    snprintf(req, sizeof(req), "MOUNT %s", mapper); r = ask(req, NULL, NULL); CHECK(starts(r, "OK /media/nexus/SECRET"));
    snprintf(req, sizeof(req), "LOCK %s", mapper); CHECK(starts(ask(req, NULL, NULL), "OK"));   /* unmounts it first; own unlock: no password */
    CHECK(!exists(mapper) && !exists("/media/nexus/SECRET"));
    snprintf(req, sizeof(req), "UNLOCK %s", part); CHECK(starts(ask(req, NULL, "wrong key"), "ERROR wrong passphrase"));
    r = ask(req, NULL, "correct horse battery"); CHECK(starts(r, "OK /dev/mapper/luks-"));   /* encrypted-unlock: yes for the active session */
    r = ask(req, NULL, "correct horse battery"); CHECK(starts(r, "OK /dev/mapper/luks-"));   /* again: it is open already */
}
static void not_my_volume(void) {   /* uid 1001: the volume the console user unlocked */
    if (!tools) return;
    char req[160]; snprintf(req, sizeof(req), "LOCK /dev/mapper/luks-%s1", stick); CHECK(starts(ask(req, NULL, NULL), "DENIED not-an-administrator"));
    snprintf(req, sizeof(req), "/dev/mapper/luks-%s1", stick); CHECK(exists(req));
}
static void roots_volume(void) {   /* uid 1000: root unlocked it, so its content is not the console user's to open */
    char req[160]; snprintf(req, sizeof(req), "MOUNT /dev/mapper/luks-%s1", stick); CHECK(starts(ask(req, NULL, NULL), "AUTH-REQUIRED org.freedesktop.udisks2.filesystem-mount-system"));
    snprintf(req, sizeof(req), "LOCK /dev/mapper/luks-%s1", stick); CHECK(starts(ask(req, NULL, NULL), "AUTH-REQUIRED org.freedesktop.udisks2.encrypted-lock-others"));
    snprintf(req, sizeof(req), "UNLOCK /dev/%s1", stick); CHECK(starts(ask(req, NULL, "any passphrase"), "ERROR") && !exists("/media/nexus/SECRET"));
}
static void unlock_again(void) { char req[160]; snprintf(req, sizeof(req), "UNLOCK /dev/%s1", stick); CHECK(starts(ask(req, NULL, "correct horse battery"), "OK /dev/mapper/luks-")); }
static void modify_open_volume(void) {   /* uid 1000 */
    if (!tools) return;
    char req[160], mapper[96]; snprintf(mapper, sizeof(mapper), "/dev/mapper/luks-%s1", stick);
    snprintf(req, sizeof(req), "MOUNT %s", mapper); CHECK(starts(ask(req, NULL, NULL), "OK /media/nexus/SECRET"));
    snprintf(req, sizeof(req), "FORMAT /dev/%s1 fat32 PLAIN", stick);
    CHECK(starts(ask(req, NULL, NULL), "AUTH-REQUIRED org.freedesktop.udisks2.modify-device"));   /* what modify() may still do, another process may not */
    CHECK(starts(ask(req, NEXUS_PW, NULL), "OK"));   /* the partition below the open volume */
    CHECK(!exists(mapper) && !exists("/media/nexus/SECRET"));
    /* back to a plain FAT32 stick for the rest */
    snprintf(req, sizeof(req), "FORMAT /dev/%s fat32 TESTSTICK", stick); CHECK(starts(ask(req, NULL, NULL), "OK"));
    printf("[64] DISKD TEST PASS format/partition/check/LUKS need an administrator once (kept 5 minutes): exFAT, dos table, ext4 owned by the caller, LUKS2\n");
}
static void internal_disks(void) {   /* uid 1000 */
    char req[160]; const char* r;
    snprintf(req, sizeof(req), "MOUNT /dev/%s", internal);
    r = ask(req, NULL, NULL); CHECK(starts(r, "AUTH-REQUIRED org.freedesktop.udisks2.filesystem-mount-system"));
    r = ask(req, NEXUS_PW, NULL); CHECK(starts(r, "OK /media/nexus/INTERNAL"));
    CHECK(starts(ask("UNMOUNT /media/nexus/INTERNAL", NULL, NULL), "OK"));
    char root[64] = ""; FILE* f = fopen("/proc/self/mounts", "re"); char l[512];
    while (f && fgets(l, sizeof(l), f)) { char d[128], p[256]; if (sscanf(l, "%127s %255s", d, p) == 2 && !strcmp(p, "/")) snprintf(root, sizeof(root), "%s", d); }
    if (f) fclose(f);
    if (starts(root, "/dev/")) {
        snprintf(req, sizeof(req), "FORMAT %s fat32 X", root); CHECK(starts(ask(req, NEXUS_PW, NULL), "DENIED this disk holds the running system"));
        snprintf(req, sizeof(req), "EJECT %s", root); CHECK(starts(ask(req, NEXUS_PW, NULL), "DENIED this disk holds the running system"));
        snprintf(req, sizeof(req), "CHECK %s", root); CHECK(starts(ask(req, NEXUS_PW, NULL), "DENIED this disk holds the running system"));
        char disk[64]; snprintf(disk, sizeof(disk), "%s", root); size_t n = strlen(disk); while (n && disk[n - 1] >= '0' && disk[n - 1] <= '9') n--;   /* /dev/nvme0n1p1 -> /dev/nvme0n1 */
        if (strstr(disk, "nvme") && n && disk[n - 1] == 'p') { disk[n - 1] = 0; snprintf(req, sizeof(req), "PARTITION %s gpt", disk); CHECK(starts(ask(req, NEXUS_PW, NULL), "DENIED this disk holds the running system")); }
    } else CHECK(!"root device found");
    snprintf(req, sizeof(req), "HEALTH /dev/%s", internal); r = ask(req, NULL, NULL);
    CHECK(starts(r, "OK model=") && strstr(r, "assessment=PASSED") && strstr(r, "temperature_c="));
    snprintf(req, sizeof(req), "HEALTH /dev/%s", stick); CHECK(starts(ask(req, NULL, NULL), "UNSUPPORTED"));
    printf("[64] DISKD TEST PASS internal disks need an administrator; the system disk is refused; NVMe health log\n");
}
static int run(const char* path, char* const argv[], char* out, size_t size) {   /* exit status + output */
    int p[2]; if (pipe(p)) return -1;
    pid_t pid = fork(); if (!pid) { dup2(p[1], 1); dup2(p[1], 2); close(p[0]); execv(path, argv); _exit(127); }
    close(p[1]); size_t used = 0; ssize_t n; while ((n = read(p[0], out + used, size - 1 - used)) > 0) used += (size_t)n; out[used] = 0; close(p[0]);
    int status = 0; waitpid(pid, &status, 0); printf("[64] DISKD TEST udisksctl %s -> %d %s", argv[1], WIFEXITED(status) ? WEXITSTATUS(status) : -1, out); fflush(stdout);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
static void udisksctl(void) {   /* uid 1000 */
    char dev[64], out[4096]; snprintf(dev, sizeof(dev), "/dev/%s1", stick);
    char* m[] = {"udisksctl", "mount", "-b", dev, "--no-user-interaction", NULL}; CHECK(run("/usr/bin/udisksctl", m, out, sizeof(out)) == 0 && strstr(out, "Mounted ") && strstr(out, " at /media/nexus/TESTSTICK"));
    char* i[] = {"udisksctl", "info", "-b", dev, NULL}; CHECK(run("/usr/bin/udisksctl", i, out, sizeof(out)) == 0 && strstr(out, "IdType:                     vfat") && strstr(out, "/media/nexus/TESTSTICK"));
    char* s[] = {"udisksctl", "status", NULL}; CHECK(run("/usr/bin/udisksctl", s, out, sizeof(out)) == 0 && strstr(out, stick));
    char* u[] = {"udisksctl", "unmount", "-b", dev, NULL}; CHECK(run("/usr/bin/udisksctl", u, out, sizeof(out)) == 0 && strstr(out, "Unmounted "));
    char* b[] = {"udisksctl", "mount", "-b", "/dev/../etc/passwd", NULL}; CHECK(run("/usr/bin/udisksctl", b, out, sizeof(out)) == 1);
    printf("[64] DISKD TEST PASS udisksctl mount/info/status/unmount\n");
}
static void hostile(void) {   /* uid 1000 */
    char reply[512];
    static char big[DISKD_REQUEST_MAX + 100]; memset(big, 'A', sizeof(big) - 1); big[sizeof(big) - 1] = 0;
    CHECK(raw(big, sizeof(big) - 1, reply, sizeof(reply), true, 30) && starts(reply, "INVALID request too large"));
    CHECK(raw("MOUNT /dev/sda1\0x\n", 18, reply, sizeof(reply), true, 30) && starts(reply, "INVALID malformed"));
    CHECK(raw("MOUNT", 5, reply, sizeof(reply), false, 30) && starts(reply, "INVALID timeout"));   /* stalled: 5 s */
    CHECK(starts(ask("MOUNT /dev/../etc/passwd", NULL, NULL), "INVALID not a device name"));
    CHECK(starts(ask("MOUNT /dev/mapper/control", NULL, NULL), "INVALID not a device name"));
    CHECK(starts(ask("MOUNT /dev/nosuchdisk", NULL, NULL), "INVALID no such device"));
    CHECK(starts(ask("MOUNT /etc/shadow", NULL, NULL), "INVALID not a device name"));
    CHECK(starts(ask("FROB /dev/sda", NULL, NULL), "INVALID"));
    char req[128]; snprintf(req, sizeof(req), "FORMAT /dev/%s ntfs X", stick); CHECK(starts(ask(req, NULL, NULL), "INVALID usage"));
    CHECK(raw("PING\nGARBAGE\n", 13, reply, sizeof(reply), true, 30) && starts(reply, "INVALID unexpected line"));
    CHECK(raw("MOUNT /dev/sda1\x01\n", 17, reply, sizeof(reply), true, 30) && starts(reply, "INVALID control characters"));
    CHECK(starts(ask("DETACH /media/nexus/NOTHING", NULL, NULL), "OK not mounted"));
    CHECK(starts(ask("MOUNT /dev/-x", NULL, NULL), "INVALID not a device name"));
    CHECK(starts(ask("UNMOUNT /", NULL, NULL), "DENIED not-a-removable-media-mount"));
    CHECK(starts(ask("UNMOUNT /proc", NULL, NULL), "DENIED not-a-removable-media-mount"));
    CHECK(starts(ask("DETACH /proc", NEXUS_PW, NULL), "DENIED not-a-removable-media-mount"));
    CHECK(starts(ask("UNMOUNT /media/../etc", NULL, NULL), "ERROR /media/../etc is not mounted"));
    /* clients that say nothing: the one over the user's share is turned away, the service survives */
    enum { LAST = DISKD_CLIENTS_PER_USER }; int held[LAST + 1]; for (int k = 0; k <= LAST; k++) { held[k] = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", DISKD_SOCKET); if (connect(held[k], (struct sockaddr*)&a, sizeof(a))) {} usleep(50000); }
    struct pollfd p = {held[LAST], POLLIN, 0}; CHECK(poll(&p, 1, 3000) == 1);
    ssize_t n = read(held[LAST], reply, sizeof(reply) - 1); if (n > 0) reply[n] = 0; else reply[0] = 0; CHECK(starts(reply, "BUSY"));
    for (int k = 0; k <= LAST; k++) close(held[k]);
    sleep(6);
    CHECK(starts(ask("PING", NULL, NULL), "OK nexus-diskd 1"));
    printf("[64] DISKD TEST PASS hostile requests refused, the service survives\n");
}
static void surprise_removal(void) {   /* uid 1000 */
    char req[160], mapper[96]; snprintf(mapper, sizeof(mapper), "/dev/mapper/luks-%s1", spare);
    if (tools) { snprintf(req, sizeof(req), "LUKSFORMAT /dev/%s1 exfat SPARE", spare); CHECK(starts(ask(req, NEXUS_PW, "correct horse battery"), "OK /dev/mapper/luks-")); }   /* 32 MiB hold a LUKS2 header and a volume */
    snprintf(req, sizeof(req), "MOUNT %s%s", tools ? mapper : "/dev/", tools ? "" : spare); if (!tools) snprintf(req + strlen(req), sizeof(req) - strlen(req), "1");
    const char* r = ask(req, NULL, NULL); CHECK(starts(r, "OK /media/nexus/SPARE"));
    printf("[64] DISKD TEST REMOVE SPARE NOW\n"); fflush(stdout);
    char sys[64]; snprintf(sys, sizeof(sys), "/sys/block/%s", spare);
    for (int i = 0; i < 600 && exists(sys); i++) usleep(100000);
    CHECK(!exists(sys));
    char line[512]; bool gone = false; for (int i = 0; i < 50 && !gone; i++) { gone = !mount_line("/media/nexus/SPARE", line, sizeof(line)); if (!gone) usleep(100000); }
    CHECK(gone && !exists("/media/nexus/SPARE"));
    for (int i = 0; tools && i < 100 && exists(mapper); i++) usleep(100000);
    CHECK(!tools || !exists(mapper));
    printf("[64] DISKD TEST PASS a stick pulled out while mounted is lazily unmounted by the service%s\n", tools ? ", its encrypted volume closed" : "");
}
static void power_off(void) {   /* uid 1000 */
    char dev[64], out[1024]; snprintf(dev, sizeof(dev), "/dev/%s", stick);
    char req[128]; snprintf(req, sizeof(req), "MOUNT /dev/%s1", stick); CHECK(starts(ask(req, NULL, NULL), "OK /media/nexus/TESTSTICK"));
    char* a[] = {"udisksctl", "power-off", "-b", dev, "--no-user-interaction", NULL}; CHECK(run("/usr/bin/udisksctl", a, out, sizeof(out)) == 0);
    char sys[64]; snprintf(sys, sizeof(sys), "/sys/block/%s", stick);
    CHECK(!exists(sys) && !exists("/media/nexus/TESTSTICK"));
    printf("[64] DISKD TEST PASS power-off unmounts and stops the drive (it leaves /dev)\n");
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() == 1) { mkdir("/run", 0755); mkdir("/tmp", 01777); }
    struct statfs fs; bool fat = !statfs("/", &fs) && fs.f_type == 0x4d44;
    tools = !access("/usr/sbin/mkfs.fat", X_OK) || !access("/sbin/mkfs.fat", X_OK);
    printf("[64] DISKD TEST start root=%s uid=%d tools=%d\n", fat ? "FAT32" : "ext4", (int)getuid(), tools);
    find_disks(); CHECK(stick[0] && spare[0] && internal[0]);
    posix_root = !fat;
    if (posix_root) {   /* what an attacker could have left on the disk */
        mkdir("/media", 0755); mkdir("/media/nexus", 0777); chmod("/media/nexus", 0777); if (chown("/media/nexus", 1000, 1000)) {}
        if (symlink("/etc", "/media/nexus/TESTSTICK") && errno != EEXIST) printf("[64] DISKD TEST link: %s\n", strerror(errno));
    }
    pid_t polkitd = start("/usr/libexec/nexus-polkitd", "nexus-polkitd", "/run/nexus-polkit.sock"); CHECK(polkitd > 0);
    pid_t diskd = start("/usr/libexec/nexus-diskd", "nexus-diskd", DISKD_SOCKET); CHECK(diskd > 0);
    char reply[4096];
    { int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "/run/nexus-polkit.sock");
      size_t used = 0; if (!connect(s, (struct sockaddr*)&a, sizeof(a)) && write(s, "ACTIONS\n", 8) == 8) { ssize_t n; while (used + 1 < sizeof(reply) && (n = read(s, reply + used, sizeof(reply) - 1 - used)) > 0) { used += (size_t)n; reply[used] = 0; if (strstr(reply, "END\n")) break; } }
      reply[used] = 0; close(s);
      CHECK(strstr(reply, "org.freedesktop.udisks2.filesystem-mount auth_admin active=yes") && strstr(reply, "org.freedesktop.udisks2.modify-device auth_admin active=auth_admin_keep"));
      printf("[64] DISKD TEST PASS broker lists the udisks2 actions with their active-session rules\n"); }
    CHECK(as_user(1000, no_owner_rule) == 0);
    if (posix_root) { CHECK(as_user(1000, planted_link) == 0); CHECK(unlink("/media/nexus/TESTSTICK") == 0); }
    if (getpid() == 1) automount();
    if (posix_root) {
        CHECK(!mkdir(CONF, 0700) && !chown(CONF, 1000, 1000) && !mkdir(CONF "-alice", 0777) && !chmod(CONF "-alice", 0777) && !chown(CONF "-alice", 1001, 1001));
        int fd = open(CONF "/alice.conf", O_WRONLY | O_CREAT | O_CLOEXEC, 0644); CHECK(fd >= 0 && write(fd, "a=9\n", 4) == 4 && !fchown(fd, 1001, 1001)); if (fd >= 0) close(fd);
        CHECK(as_user(1000, settings_files) == 0);
    }
    CHECK(as_user(1000, session_mount) == 0);
    CHECK(as_user(1001, not_my_media) == 0);
    CHECK(as_user(1001, other_user) == 0);
    CHECK(as_user(1000, modify) == 0);
    CHECK(as_user(1001, not_my_volume) == 0);
    if (tools) {   /* the same volume, unlocked by root */
        char lock[96], unlock[96]; snprintf(lock, sizeof(lock), "LOCK /dev/mapper/luks-%s1", stick); snprintf(unlock, sizeof(unlock), "UNLOCK /dev/%s1", stick);
        CHECK(starts(ask(lock, NULL, NULL), "OK")); CHECK(starts(ask(unlock, NULL, "correct horse battery"), "OK")); CHECK(as_user(1000, roots_volume) == 0);
        CHECK(starts(ask(lock, NULL, NULL), "OK")); CHECK(as_user(1000, unlock_again) == 0);
    }
    CHECK(as_user(1000, modify_open_volume) == 0);
    CHECK(as_user(1000, internal_disks) == 0);
    CHECK(as_user(1000, udisksctl) == 0);
    CHECK(as_user(1000, hostile) == 0);
    CHECK(as_user(1000, surprise_removal) == 0);
    CHECK(as_user(1000, power_off) == 0);
    CHECK(diskd > 0 && waitpid(diskd, NULL, WNOHANG) == 0);   /* the service survived everything */
    printf(failures ? "[64] DISKD TEST FAILED failures=%d\n" : "[64] DISKD TEST ALL PASSED\n", failures);
    if (polkitd > 0) kill(polkitd, SIGTERM);
    if (diskd > 0) kill(diskd, SIGTERM);
    while (wait(NULL) > 0 || errno == EINTR) {}
    return failures ? 1 : 0;
}
