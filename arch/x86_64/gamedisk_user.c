/* Games-disk campaign (tests/test_games_disk.py): the ext4 volume beside the root (ext4_mount.c).
 *
 *   gamedisk write PATH BYTES SEED      a pseudo-random stream (splitmix64 of the word index), fsync; prints MB/s
 *   gamedisk verify PATH BYTES SEED     the same stream read back and compared
 *   gamedisk fill PATH                  write until the volume is full: "[64] GD FILL bytes=N errno=E"
 *   gamedisk saveloop DIR [COUNT]       "a game saving": save-N.dat written under a temporary name, fsync, rename,
 *                                       fsync of the folder, then "[64] GD SAVED N" - for ever, or COUNT times
 *   gamedisk savecheck DIR LAST         after a power cut: saves 1..LAST exist and are whole, later ones are absent
 *                                       or whole, no temporary file is taken for a save
 *   gamedisk posix DIR                  what programs expect of the volume as the desktop user
 *   gamedisk root                       as /sbin/init on an ext4 root: the mount(2) campaign as uid 0 (init starts
 *                                       as the desktop user and runs the set-user-ID copy /bin/gamedisk-root), then power off.
 *                                       /nexus/gamedisk-root.txt lists the devices: games=/dev/.. other=/dev/..
 *                                       fat=/dev/.. bad=/dev/..,/dev/..
 * Without arguments as process 1: "root". Lines: "[64] GD <text>"; a failure is "[64] GDTEST FAIL line=.. errno=..". */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("[64] GDTEST FAIL line=%d errno=%d (%s)\n", __LINE__, errno, #x); fflush(stdout); finish(99); } } while (0)
static bool as_init;
static void finish(int code) {
    fflush(stdout);
    if (as_init) { sync(); reboot(RB_POWER_OFF); for (;;) pause(); }
    _exit(code);
}
static void say(const char* format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char* format, ...) {
    char text[1024]; va_list list; va_start(list, format); vsnprintf(text, sizeof(text), format, list); va_end(list);
    printf("[64] GD %s\n", text); fflush(stdout);
}
static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static uint64_t mix(uint64_t x) {   /* splitmix64 finalizer */
    x += 0x9E3779B97F4A7C15ULL; x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL; x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL; return x ^ (x >> 31);
}
#define CHUNK (4u << 20)
static uint64_t* chunk;
static void stream(uint64_t word, uint64_t seed, size_t words) { for (size_t i = 0; i < words; i++) chunk[i] = mix(word + i + seed * 0x100000001B3ULL); }
static long slurp(const char* path, char* out, size_t capacity) {
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
    long total = 0; for (;;) { ssize_t n = read(fd, out + total, capacity - 1 - (size_t)total); if (n <= 0) break; total += n; }
    close(fd); out[total] = 0; return total;
}

/* ---- big files ---- */
static int do_write(const char* path, uint64_t bytes, uint64_t seed) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); CHECK(fd >= 0);
    uint64_t at = 0, start = now_ms();
    while (at < bytes) {
        size_t n = bytes - at < CHUNK ? (size_t)(bytes - at) : CHUNK; stream(at / 8, seed, (n + 7) / 8);
        size_t done = 0; while (done < n) { ssize_t w = write(fd, (char*)chunk + done, n - done); CHECK(w > 0); done += (size_t)w; }
        at += n;
    }
    CHECK(fsync(fd) == 0 && close(fd) == 0);
    uint64_t ms = now_ms() - start; if (!ms) ms = 1;
    say("WROTE %s bytes=%llu ms=%llu MBps=%llu", path, (unsigned long long)bytes, (unsigned long long)ms, (unsigned long long)(bytes / 1048576 * 1000 / ms));
    return 0;
}
static int do_verify(const char* path, uint64_t bytes, uint64_t seed) {
    int fd = open(path, O_RDONLY | O_CLOEXEC); CHECK(fd >= 0);
    struct stat st; CHECK(fstat(fd, &st) == 0);
    if ((uint64_t)st.st_size != bytes) { say("VERIFY %s FAILED size=%llu expected=%llu", path, (unsigned long long)st.st_size, (unsigned long long)bytes); return 1; }
    static uint8_t* got; if (!got) got = malloc(CHUNK); CHECK(got);
    uint64_t at = 0, start = now_ms();
    while (at < bytes) {
        size_t n = bytes - at < CHUNK ? (size_t)(bytes - at) : CHUNK; stream(at / 8, seed, (n + 7) / 8);
        size_t done = 0; while (done < n) { ssize_t r = read(fd, got + done, n - done); CHECK(r > 0); done += (size_t)r; }
        if (memcmp(got, chunk, n)) {
            size_t i = 0; while (got[i] == ((uint8_t*)chunk)[i]) i++;
            say("VERIFY %s FAILED first difference at byte %llu", path, (unsigned long long)(at + i)); return 1;
        }
        at += n;
    }
    close(fd);
    uint64_t ms = now_ms() - start; if (!ms) ms = 1;
    say("VERIFIED %s bytes=%llu ms=%llu MBps=%llu", path, (unsigned long long)bytes, (unsigned long long)ms, (unsigned long long)(bytes / 1048576 * 1000 / ms));
    return 0;
}
static int do_fill(const char* path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); CHECK(fd >= 0);
    uint64_t at = 0; int error = 0;
    for (;;) {
        stream(at / 8, 7, CHUNK / 8);
        ssize_t w = write(fd, chunk, CHUNK);
        if (w < 0) { error = errno; break; }
        at += (uint64_t)w;
        if ((size_t)w < CHUNK) { w = write(fd, chunk, 4096); error = w < 0 ? errno : 0; if (w > 0) at += (uint64_t)w; else break; }
    }
    int sync_error = fsync(fd) ? errno : 0; close(fd);
    say("FILL bytes=%llu errno=%d fsync_errno=%d", (unsigned long long)at, error, sync_error);
    return error == ENOSPC ? 0 : 1;
}

/* ---- saves: each file is "GDSAVE" + number + length + payload words derived from the number ---- */
static size_t save_image(uint64_t n, uint8_t* out) {
    size_t words = 512 + (size_t)(mix(n) % 32000);   /* 4 KiB .. 260 KiB */
    uint64_t* w = (uint64_t*)out; w[0] = 0x4556415344474447ULL; w[1] = n; w[2] = words;
    for (size_t i = 3; i < words; i++) w[i] = mix(n * 1000003ULL + i);
    return words * 8;
}
static int do_saveloop(const char* dir, uint64_t count) {
    mkdir(dir, 0755);
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC); CHECK(dfd >= 0);
    static uint8_t image[262144 + 4096]; char tmp[512], name[512];
    for (uint64_t n = 1; !count || n <= count; n++) {
        size_t size = save_image(n, image);
        snprintf(tmp, sizeof(tmp), "%s/save.tmp", dir); snprintf(name, sizeof(name), "%s/save-%llu.dat", dir, (unsigned long long)n);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); CHECK(fd >= 0);
        CHECK(write(fd, image, size) == (ssize_t)size && fsync(fd) == 0 && close(fd) == 0);
        CHECK(rename(tmp, name) == 0 && fsync(dfd) == 0);
        say("SAVED %llu", (unsigned long long)n);
    }
    return 0;
}
static int do_savecheck(const char* dir, uint64_t last) {
    static uint8_t image[262144 + 4096], got[262144 + 4096]; char name[512]; uint64_t present = 0, beyond = 0;
    for (uint64_t n = 1; n <= last + 64; n++) {
        snprintf(name, sizeof(name), "%s/save-%llu.dat", dir, (unsigned long long)n);
        int fd = open(name, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            if (n <= last) { say("SAVECHECK FAILED save %llu was reported saved and is missing (errno %d)", (unsigned long long)n, errno); return 1; }
            continue;
        }
        size_t size = save_image(n, image); ssize_t r = read(fd, got, sizeof(got)); close(fd);
        if (r != (ssize_t)size || memcmp(got, image, size)) { say("SAVECHECK FAILED save %llu is damaged (%zd of %zu bytes)", (unsigned long long)n, r, size); return 1; }
        present++; if (n > last) beyond++;
    }
    say("SAVECHECK ok reported=%llu present=%llu beyond=%llu", (unsigned long long)last, (unsigned long long)present, (unsigned long long)beyond);
    return 0;
}

/* ---- POSIX behaviour programs rely on (run as the desktop user in DIR on the games volume) ---- */
static void put(const char* path, const void* data, size_t length) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); CHECK(fd >= 0);
    CHECK(write(fd, data, length) == (ssize_t)length && close(fd) == 0);
}
/* A mounted ext4 volume (uid 0): inode flags (FS_IOC_SETFLAGS) are kept and obeyed; noatime (its fstab line) leaves access
 * times alone, relatime writes the first read after a change - and never touches the change time. */
enum { FS_IMMUTABLE_FL = 0x10, FS_APPEND_FL = 0x20 };   /* <linux/fs.h> does not mix with glibc's <sys/mount.h> */
#define FS_IOC_GETFLAGS 0x80086601UL
#define FS_IOC_SETFLAGS 0x40086602UL
static void do_flags(const char* volume) {
    char path[300]; snprintf(path, sizeof(path), "%s/flagged", volume); int flags = 0; char c;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); CHECK(fd >= 0 && write(fd, "flags", 5) == 5);
    CHECK(ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0);
    int immutable = flags | FS_IMMUTABLE_FL, append = flags | FS_APPEND_FL; CHECK(ioctl(fd, FS_IOC_SETFLAGS, &immutable) == 0);
    CHECK(unlink(path) == -1 && errno == EPERM); CHECK(open(path, O_WRONLY | O_CLOEXEC) == -1 && errno == EPERM);
    CHECK(chmod(path, 0600) == -1 && errno == EPERM); CHECK(truncate(path, 0) == -1 && errno == EPERM);
    CHECK(ioctl(fd, FS_IOC_SETFLAGS, &append) == 0 && open(path, O_WRONLY | O_CLOEXEC) == -1 && errno == EPERM);
    int tail = open(path, O_WRONLY | O_APPEND | O_CLOEXEC); CHECK(tail >= 0 && write(tail, "+", 1) == 1); close(tail);
    CHECK(ioctl(fd, FS_IOC_SETFLAGS, &flags) == 0);
    struct stat a, b; struct timespec wait = {1, 100000000}; CHECK(fstat(fd, &a) == 0 && a.st_size == 6); nanosleep(&wait, NULL);
    CHECK(pread(fd, &c, 1, 0) == 1 && fstat(fd, &b) == 0 && b.st_atime == a.st_atime);                       /* noatime */
    CHECK(mount(NULL, volume, NULL, MS_REMOUNT | MS_RELATIME, NULL) == 0);
    CHECK(pread(fd, &c, 1, 0) == 1 && fstat(fd, &b) == 0 && b.st_atime > a.st_atime && b.st_ctime == a.st_ctime && b.st_mtime == a.st_mtime);
    nanosleep(&wait, NULL); CHECK(pread(fd, &c, 1, 0) == 1 && fstat(fd, &a) == 0 && a.st_atime == b.st_atime);   /* newer than the last change: not again */
    CHECK(mount(NULL, volume, NULL, MS_REMOUNT | MS_NOATIME, NULL) == 0);
    close(fd); CHECK(unlink(path) == 0);
}
static int do_posix(const char* dir) {
    char a[768], b[768], text[4096]; struct stat st; struct statfs fs;
    CHECK(mkdir(dir, 0755) == 0 || errno == EEXIST); CHECK(chdir(dir) == 0);
    CHECK(statfs(".", &fs) == 0 && fs.f_type == 0xEF53 && fs.f_bsize == 4096 && fs.f_namelen == 255 && fs.f_bfree > 0);
    CHECK(stat(".", &st) == 0 && st.st_uid == geteuid() && (st.st_mode & 0777) == 0755);
    /* names: case-sensitive, long, with blanks and UTF-8 */
    put("Save.dat", "upper", 5); put("save.dat", "lower", 5);
    CHECK(slurp("Save.dat", text, sizeof(text)) == 5 && !strcmp(text, "upper") && slurp("save.dat", text, sizeof(text)) == 5 && !strcmp(text, "lower"));
    memset(a, 'n', 255); a[255] = 0; put(a, "x", 1); CHECK(stat(a, &st) == 0 && st.st_size == 1);
    memset(a, 'n', 256); a[256] = 0; CHECK(open(a, O_WRONLY | O_CREAT, 0644) == -1 && errno == ENAMETOOLONG);
    put("Program Files \xc3\xa9t\xc3\xa9 (x86).txt", "name", 4); CHECK(access("Program Files \xc3\xa9t\xc3\xa9 (x86).txt", R_OK) == 0);
    /* links */
    CHECK(symlink("Save.dat", "soft") == 0 && readlink("soft", text, sizeof(text)) == 8 && !strncmp(text, "Save.dat", 8));
    CHECK(lstat("soft", &st) == 0 && S_ISLNK(st.st_mode) && slurp("soft", text, sizeof(text)) == 5 && !strcmp(text, "upper"));
    CHECK(symlink("/nowhere/at/all", "dangling") == 0 && stat("dangling", &st) == -1 && errno == ENOENT && lstat("dangling", &st) == 0);
    CHECK(mkdir("sub", 0755) == 0 && symlink("../sub", "sub/loop") == 0 && stat("sub/loop/loop/loop", &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(link("Save.dat", "hard") == 0 && stat("hard", &st) == 0 && st.st_nlink == 2);
    CHECK(unlink("Save.dat") == 0 && stat("hard", &st) == 0 && st.st_nlink == 1 && slurp("hard", text, sizeof(text)) == 5);
    /* modes, owners, times */
    CHECK(chmod("hard", 0600) == 0 && stat("hard", &st) == 0 && (st.st_mode & 07777) == 0600);
    CHECK(chmod("hard", 0755) == 0 && stat("hard", &st) == 0 && (st.st_mode & 07777) == 0755);
    if (geteuid()) CHECK(chown("hard", 0, 0) == -1 && errno == EPERM);
    struct timespec times[2] = {{.tv_sec = 1600000000, .tv_nsec = 5}, {.tv_sec = 1700000000, .tv_nsec = 123456789}};
    CHECK(utimensat(AT_FDCWD, "hard", times, 0) == 0 && stat("hard", &st) == 0 && st.st_mtime == 1700000000 && st.st_mtim.tv_nsec == 123456789 && st.st_atime == 1600000000);
    /* rename: replace a file, move a directory, never into itself */
    put("old", "old", 3); put("new", "new", 3);
    CHECK(rename("new", "old") == 0 && slurp("old", text, sizeof(text)) == 3 && !strcmp(text, "new") && access("new", F_OK) == -1);
    CHECK(mkdir("sub/inner", 0755) == 0 && rename("sub", "moved") == 0 && stat("moved/inner", &st) == 0 && rename("moved", "moved/inner/x") == -1 && errno == EINVAL);
    CHECK(rmdir("moved") == -1 && errno == ENOTEMPTY);
    /* a file beyond 4 GiB: sparse, data at 5 GiB, holes read as zeros */
    int fd = open("sparse.bin", O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); CHECK(fd >= 0);
    CHECK(ftruncate(fd, 6LL << 30) == 0 && fstat(fd, &st) == 0 && st.st_size == 6LL << 30);
    stream(1, 3, 131072 / 8); CHECK(pwrite(fd, chunk, 131072, 5LL << 30) == 131072 && fsync(fd) == 0);
    static uint8_t got[131072];
    CHECK(pread(fd, got, 131072, 5LL << 30) == 131072 && !memcmp(got, chunk, 131072));
    CHECK(pread(fd, got, 4096, (4LL << 30) + 12345) == 4096); for (int i = 0; i < 4096; i++) CHECK(got[i] == 0);
    CHECK(fstat(fd, &st) == 0 && st.st_blocks >= 256 && st.st_blocks < 4096 && lseek(fd, 0, SEEK_END) == 6LL << 30 && close(fd) == 0);
    /* shared mapping, append, truncate */
    fd = open("map.bin", O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); CHECK(fd >= 0 && ftruncate(fd, 262144) == 0);
    uint8_t* map = mmap(NULL, 262144, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); CHECK(map != MAP_FAILED);
    stream(9, 4, 262144 / 8); memcpy(map, chunk, 262144);
    CHECK(msync(map, 262144, MS_SYNC) == 0 && munmap(map, 262144) == 0 && close(fd) == 0);
    fd = open("map.bin", O_RDONLY | O_CLOEXEC); CHECK(fd >= 0); map = mmap(NULL, 262144, PROT_READ, MAP_PRIVATE, fd, 0); CHECK(map != MAP_FAILED);
    CHECK(!memcmp(map, chunk, 262144) && munmap(map, 262144) == 0 && close(fd) == 0);
    fd = open("log.txt", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644); CHECK(fd >= 0 && write(fd, "one\n", 4) == 4 && close(fd) == 0);
    fd = open("log.txt", O_WRONLY | O_APPEND | O_CLOEXEC); CHECK(fd >= 0 && write(fd, "two\n", 4) == 4 && close(fd) == 0);
    CHECK(slurp("log.txt", text, sizeof(text)) == 8 && !strcmp(text, "one\ntwo\n") && truncate("log.txt", 4) == 0 && slurp("log.txt", text, sizeof(text)) == 4);
    /* unlinked while open */
    put("orphan", "still here", 10); fd = open("orphan", O_RDONLY | O_CLOEXEC); CHECK(fd >= 0 && unlink("orphan") == 0 && access("orphan", F_OK) == -1);
    CHECK(pread(fd, text, 10, 0) == 10 && !strncmp(text, "still here", 10) && close(fd) == 0);
    /* a folder with many entries (hashed directory): create, list, find, delete */
    CHECK(mkdir("many", 0755) == 0);
    for (int i = 0; i < 3000; i++) { snprintf(a, sizeof(a), "many/texture_%04d_with_a_longer_name.dds", i); put(a, &i, sizeof(i)); }
    DIR* d = opendir("many"); CHECK(d); int seen = 0; struct dirent* e; while ((e = readdir(d))) if (e->d_name[0] != '.') seen++; closedir(d);
    CHECK(seen == 3000);
    for (int i = 0; i < 3000; i += 7) { int v = -1; snprintf(a, sizeof(a), "many/texture_%04d_with_a_longer_name.dds", i); fd = open(a, O_RDONLY | O_CLOEXEC); CHECK(fd >= 0 && read(fd, &v, sizeof(v)) == sizeof(v) && v == i); close(fd); }
    for (int i = 0; i < 3000; i++) { snprintf(a, sizeof(a), "many/texture_%04d_with_a_longer_name.dds", i); CHECK(unlink(a) == 0); }
    CHECK(rmdir("many") == 0);
    /* across filesystems */
    snprintf(b, sizeof(b), "/tmp/gamedisk-%d", (int)getpid());
    CHECK(rename("old", b) == -1 && errno == EXDEV);
    say("POSIX ok dir=%s uid=%d", dir, (int)geteuid());
    return 0;
}

/* ---- the mount(2) campaign, as root on an ext4 root filesystem ---- */
static bool value_of(const char* text, const char* key, char* out, size_t capacity) {
    const char* p = strstr(text, key); if (!p) return false;
    p += strlen(key); size_t n = 0; while (p[n] && p[n] != ' ' && p[n] != '\n' && p[n] != '\r' && n + 1 < capacity) { out[n] = p[n]; n++; }
    out[n] = 0; return n > 0;
}
static int do_root(void) {
    char config[2048], games[128], other[128], fat[128], bad[1024], text[16384]; struct stat st; struct statfs fs;
    CHECK(geteuid() == 0);
    CHECK(slurp("/nexus/gamedisk-root.txt", config, sizeof(config)) > 0);
    CHECK(value_of(config, "games=", games, sizeof(games)) && value_of(config, "other=", other, sizeof(other)) && value_of(config, "fat=", fat, sizeof(fat)));
    if (!value_of(config, "bad=", bad, sizeof(bad))) bad[0] = 0;
    /* 1. /etc/fstab mounted the games volume at boot, beside an ext4 root: two instances of the driver at work */
    CHECK(statfs("/", &fs) == 0 && fs.f_type == 0xEF53);
    CHECK(slurp("/proc/mounts", text, sizeof(text)) > 0);
    if (!strstr(text, " /games ext4 rw,noatime")) say("mounts: %s", text);   /* the source is the device fstab's LABEL= resolved to */
    CHECK(strstr(text, " /games ext4 rw,noatime"));
    CHECK(statfs("/games", &fs) == 0 && fs.f_type == 0xEF53 && stat("/games", &st) == 0 && st.st_uid == 1000 && st.st_gid == 1000);
    struct stat root; CHECK(stat("/", &root) == 0 && root.st_dev != st.st_dev);
    CHECK(stat("/games/incoming", &st) == 0 && S_ISDIR(st.st_mode));
    do_write("/games/root-data.bin", 24u << 20, 11);
    CHECK(mkdir("/games/kept", 0755) == 0 && symlink("root-data.bin", "/games/kept/link") == 0);
    do_posix("/games/posix-root"); do_flags("/games");
    CHECK(chdir("/") == 0);
    say("ROOT fstab mount, two instances: ok");
    /* 2. one ext4 volume beside the root: the same device again and another volume are refused */
    mkdir("/mnt", 0755); mkdir("/mnt/a", 0755); mkdir("/mnt/b", 0755);
    CHECK(mount(games, "/mnt/a", "ext4", 0, NULL) == -1 && errno == EBUSY);
    CHECK(mount(other, "/mnt/b", "ext4", 0, NULL) == -1 && errno == EBUSY);
    /* 3. busy while a file is open or a process stands in it */
    int fd = open("/games/root-data.bin", O_RDONLY | O_CLOEXEC); CHECK(fd >= 0 && umount("/games") == -1 && errno == EBUSY); close(fd);
    CHECK(chdir("/games/kept") == 0 && umount("/games") == -1 && errno == EBUSY && chdir("/") == 0);
    /* 4. unmount; the other volume takes the instance: its own files, nothing of the first one */
    CHECK(umount("/games") == 0 && stat("/games/root-data.bin", &st) == -1 && errno == ENOENT);
    CHECK(mount(other, "/mnt/b", "ext4", MS_NOATIME, "errors=remount-ro,data=ordered") == 0);
    CHECK(stat("/mnt/b/root-data.bin", &st) == -1 && errno == ENOENT && stat("/mnt/b/kept", &st) == -1 && errno == ENOENT);
    CHECK(stat("/mnt/b/incoming/other-marker.txt", &st) == 0 && st.st_size == 12);
    do_write("/mnt/b/other-data.bin", 8u << 20, 12); do_verify("/mnt/b/other-data.bin", 8u << 20, 12);
    /* a full volume is ENOSPC ("disk full") and nothing worse; deleting gives the room back */
    CHECK(do_fill("/mnt/b/fill.bin") == 0);
    CHECK(statfs("/mnt/b", &fs) == 0 && fs.f_bfree < 256);
    int full = open("/mnt/b/after-full.bin", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (full >= 0) { stream(0, 1, CHUNK / 8); ssize_t w = write(full, chunk, CHUNK); CHECK(w < (ssize_t)CHUNK && (w >= 0 || errno == ENOSPC)); close(full); unlink("/mnt/b/after-full.bin"); }
    else CHECK(errno == ENOSPC);
    CHECK(mkdir("/mnt/b/dir-when-full", 0755) == 0 || errno == ENOSPC);
    CHECK(do_verify("/mnt/b/other-data.bin", 8u << 20, 12) == 0 && unlink("/mnt/b/fill.bin") == 0);
    sync(); uint64_t waited = now_ms(); bool room = false;
    while (now_ms() - waited < 60000) {   /* freed blocks are reusable once their transaction is checkpointed */
        full = open("/mnt/b/after-delete.bin", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); CHECK(full >= 0);
        stream(0, 2, CHUNK / 8); bool wrote = true;
        for (int i = 0; i < 16 && wrote; i++) wrote = write(full, chunk, CHUNK) == (ssize_t)CHUNK;
        if (wrote) wrote = fsync(full) == 0;                       /* really on the volume, not only in memory */
        int why = errno; close(full); errno = why;
        if (wrote) { room = true; break; }
        CHECK(errno == ENOSPC); unlink("/mnt/b/after-delete.bin"); sync(); usleep(500000);
    }
    say("ROOT full volume: ENOSPC, room back %s after %llu ms", room ? "yes" : "NO", (unsigned long long)(now_ms() - waited));
    CHECK(room && unlink("/mnt/b/after-delete.bin") == 0);
    CHECK(mount(games, "/games", "ext4", 0, NULL) == -1 && errno == EBUSY);
    CHECK(umount("/mnt/b") == 0);
    /* 5. back: everything written before is there */
    CHECK(mount(games, "/games", "ext4", MS_NOATIME, NULL) == 0);
    CHECK(do_verify("/games/root-data.bin", 24u << 20, 11) == 0 && readlink("/games/kept/link", text, sizeof(text)) == 13);
    CHECK(stat("/games/other-data.bin", &st) == -1 && errno == ENOENT);
    say("ROOT unmount, other volume, remount: ok");
    /* 6. not ext4, unknown options */
    CHECK(umount("/games") == 0);
    CHECK(mount(fat, "/mnt/a", "ext4", 0, NULL) == -1 && errno == EINVAL);
    CHECK(mount(games, "/games", "ext4", 0, "no_such_option") == -1 && errno == EINVAL);
    CHECK(mount(games, "/games", "ext4", 0, "errors=panic") == -1 && errno == EINVAL);
    CHECK(mount("/dev/does-not-exist", "/games", "ext4", 0, NULL) == -1 && (errno == ENOENT || errno == ENOTBLK));
    /* 7. damaged volumes: an error, never a crash, and the instance is usable afterwards */
    int refused = 0, total = 0;
    for (char* p = bad; *p;) {
        char* comma = strchr(p, ','); if (comma) *comma = 0;
        errno = 0; int r = mount(p, "/mnt/a", "ext4", 0, NULL); int e = errno; total++;
        if (r == 0) {   /* mountable although damaged: reading it must fail cleanly, not crash */
            DIR* d = opendir("/mnt/a/incoming"); int entries = 0;
            if (d) { struct dirent* x; while ((x = readdir(d))) entries++; closedir(d); }
            int fdw = open("/mnt/a/probe", O_WRONLY | O_CREAT, 0644); int we = fdw < 0 ? errno : 0; if (fdw >= 0) close(fdw);
            say("ROOT damaged %s mounted: incoming entries=%d create errno=%d", p, entries, we);
            CHECK(umount("/mnt/a") == 0);
        } else { say("ROOT damaged %s refused errno=%d", p, e); refused++; }
        if (!comma) break;
        p = comma + 1;
    }
    say("ROOT damaged volumes: %d of %d refused", refused, total);
    /* 8. read-only mount and remounts */
    CHECK(mount(games, "/games", "ext4", MS_RDONLY, NULL) == 0);
    CHECK(do_verify("/games/root-data.bin", 24u << 20, 11) == 0);
    CHECK(open("/games/ro-probe", O_WRONLY | O_CREAT, 0644) == -1 && errno == EROFS && mkdir("/games/ro-dir", 0755) == -1 && errno == EROFS);
    CHECK(mount(NULL, "/games", NULL, MS_REMOUNT, NULL) == 0);
    put("/games/rw-probe", "rw", 2);
    CHECK(mount(NULL, "/games", NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0 && unlink("/games/rw-probe") == -1 && errno == EROFS);
    CHECK(mount(NULL, "/games", NULL, MS_REMOUNT, NULL) == 0 && unlink("/games/rw-probe") == 0);
    say("ROOT read-only and remount: ok");
    /* 9. left mounted with new data: the power-off path unmounts it cleanly (the host checks the image) */
    do_write("/games/final.bin", 4u << 20, 13);
    say("ROOT ALL PASSED");
    return 0;
}

int main(int argc, char** argv) {
    as_init = getpid() == 1;
    /* /sbin/init is started as the desktop user: the campaign runs in the set-user-ID copy (still process 1) */
    if (as_init && geteuid() && argc < 2) { execl("/bin/gamedisk-root", "gamedisk", "root", (char*)NULL); printf("[64] GDTEST FAIL line=%d errno=%d (exec /bin/gamedisk-root)\n", __LINE__, errno); }
    chunk = malloc(CHUNK + 4096); if (!chunk) return 98;
    const char* mode = argc > 1 ? argv[1] : as_init ? "root" : "";
    int r = 2;
    if (!strcmp(mode, "write") && argc == 5) r = do_write(argv[2], strtoull(argv[3], NULL, 0), strtoull(argv[4], NULL, 0));
    else if (!strcmp(mode, "verify") && argc == 5) r = do_verify(argv[2], strtoull(argv[3], NULL, 0), strtoull(argv[4], NULL, 0));
    else if (!strcmp(mode, "fill") && argc == 3) r = do_fill(argv[2]);
    else if (!strcmp(mode, "saveloop") && argc >= 3) r = do_saveloop(argv[2], argc > 3 ? strtoull(argv[3], NULL, 0) : 0);
    else if (!strcmp(mode, "savecheck") && argc == 4) r = do_savecheck(argv[2], strtoull(argv[3], NULL, 0));
    else if (!strcmp(mode, "posix") && argc == 3) r = do_posix(argv[2]);
    else if (!strcmp(mode, "root")) r = do_root();
    else printf("usage: gamedisk write|verify PATH BYTES SEED | fill PATH | saveloop DIR [COUNT] | savecheck DIR LAST | posix DIR | root\n");
    finish(r);
    return r;
}
