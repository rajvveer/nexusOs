/* overlayfs campaign (tests/test_x64_overlay.py, kernel campaign /nexus/test-overlay as root). The layers live on a
 * tmpfs (FAT32 root disk) or on the ext4 root itself (ext4 disk: no xattrs there, so opaque directories use the
 * ".wh..wh..opq" marker). Covers: merged lookup and readdir (whiteouts, opaque directories, two lowers), st_dev/st_ino,
 * copy-up (append, O_TRUNC, chmod, truncate, utimes, shared mmap, deep parents), whiteouts on unlink/rmdir, ENOTEMPTY,
 * create over whiteouts (opaque), rename (copy-up + whiteout, EXDEV for merged directories, upper-only directories,
 * NOREPLACE, EXCHANGE, WHITEOUT=EINVAL), hard links, xattrs (private names hidden), a container root (overlay of "/" +
 * pivot_root + exec), the new mount API (lowerdir+), an unprivileged user-namespace mount (userxattr), read-only
 * overlays, 60 layers, big merged directories, concurrent listings, busy umount, an unmounted layer, hostile options. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("[64] OVL FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); failures++; } } while (0)
#define REQUIRE(c) do { if (!(c)) { printf("[64] OVL FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); exit(1); } } while (0)
#define CHILD(c, code) do { if (!(c)) { printf("[64] OVL child check line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); _exit(code); } } while (0)
#define OVL_MAGIC 0x794c7630

static char B[64];          /* the layers' base directory */
static bool xattrs;         /* the base filesystem stores xattrs (tmpfs: yes; the ext4 root: no) */
static char P_[8][512]; static unsigned p_next;
static const char* P(const char* rel) { char* p = P_[p_next++ & 7]; snprintf(p, 512, "%s/%s", B, rel); return p; }

static int wr(const char* path, const char* text) { int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); if (fd < 0) return -errno; ssize_t n = write(fd, text, strlen(text)); int e = n < 0 ? -errno : 0; close(fd); return e; }
static int rd(const char* path, char* b, size_t size) { int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return -errno; ssize_t t = 0, n; while ((n = read(fd, b + t, size - 1 - (size_t)t)) > 0) t += n; close(fd); b[t] = 0; return (int)t; }
static bool is(const char* path, const char* text) { char b[4096]; return rd(path, b, sizeof b) >= 0 && !strcmp(b, text); }
static bool contains(const char* path, const char* text) { static char b[32768]; return rd(path, b, sizeof b) >= 0 && strstr(b, text); }
static bool absent(const char* path) { struct stat st; return lstat(path, &st) == -1 && errno == ENOENT; }
static bool is_whiteout(const char* path) { struct stat st; return lstat(path, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == 0; }
static int wait_child(pid_t pid) { int status; if (waitpid(pid, &status, 0) != pid) return -1; return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status); }
static int renameat2_(const char* x, const char* y, unsigned f) { return (int)syscall(SYS_renameat2, AT_FDCWD, x, AT_FDCWD, y, f); }
static int cmp(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
/* the sorted names of a directory, comma separated (no "." and ".."); -1: error */
static int list(const char* path, char* out, size_t size) {
    DIR* d = opendir(path); if (!d) return -1;
    char* names[2048]; int n = 0; struct dirent* e;
    while ((e = readdir(d)) && n < 2048) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names[n++] = strdup(e->d_name);
    closedir(d);
    qsort(names, (size_t)n, sizeof(char*), cmp); out[0] = 0;
    for (int i = 0; i < n; i++) { if (i) strncat(out, ",", size - strlen(out) - 1); strncat(out, names[i], size - strlen(out) - 1); free(names[i]); }
    return n;
}
static bool listed(const char* path, const char* expect) { char b[8192]; return list(path, b, sizeof b) >= 0 && !strcmp(b, expect) ? true : (printf("[64] OVL listing %s: '%s'\n", path, b), false); }
static void mkdirs(const char* path, mode_t mode) {
    char p[512]; snprintf(p, sizeof p, "%s", path);
    for (char* s = p + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    mkdir(p, mode);
}
static int rm_rf(const char* path) {
    struct stat st; if (lstat(path, &st)) return errno == ENOENT ? 0 : -1;
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path); if (!d) return -1;
        struct dirent* e; char names[512][256]; int n = 0;
        while ((e = readdir(d)) && n < 512) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) snprintf(names[n++], 256, "%s", e->d_name);
        closedir(d);
        for (int i = 0; i < n; i++) { char c[1024]; snprintf(c, sizeof c, "%s/%s", path, names[i]); rm_rf(c); }
        if (n == 512) return rm_rf(path);
        return rmdir(path);
    }
    return unlink(path);
}
static int opaque_lower(const char* dir) {   /* how containers/storage marks an opaque lower directory */
    if (!setxattr(dir, "trusted.overlay.opaque", "y", 1, 0)) return 0;
    char p[512]; snprintf(p, sizeof p, "%s/.wh..wh..opq", dir); return wr(p, "");
}
static bool opaque_upper(const char* dir, const char* prefix) {
    char name[64], v[8]; snprintf(name, sizeof name, "%s.overlay.opaque", prefix);
    if (xattrs) return getxattr(dir, name, v, sizeof v) == 1 && v[0] == 'y';
    char p[512]; snprintf(p, sizeof p, "%s/.wh..wh..opq", dir); return access(p, F_OK) == 0;
}
static char options[4200];
static const char* opts(const char* lower, const char* upper, const char* work, const char* extra) {
    snprintf(options, sizeof options, "lowerdir=%s", lower);
    if (upper) { strcat(options, ",upperdir="); strcat(options, upper); }
    if (work) { strcat(options, ",workdir="); strcat(options, work); }
    if (extra) { strcat(options, ","); strcat(options, extra); }
    return options;
}

/* 1. the merged view */
static void build_layers(void) {
    REQUIRE(mkdir(P("l1"), 0755) == 0 && mkdir(P("l2"), 0755) == 0 && mkdir(P("u"), 0755) == 0 && mkdir(P("w"), 0755) == 0 && mkdir(P("m"), 0755) == 0);
    /* lower 2 (bottom) */
    REQUIRE(mkdir(P("l2/a"), 0755) == 0 && wr(P("l2/a/x"), "l2x") == 0 && wr(P("l2/a/y"), "l2y") == 0 && wr(P("l2/b"), "l2b") == 0);
    REQUIRE(mkdir(P("l2/d"), 0755) == 0 && wr(P("l2/d/f"), "l2df") == 0 && wr(P("l2/hl1"), "hard") == 0 && link(P("l2/hl1"), P("l2/hl2")) == 0);
    REQUIRE(mkdir(P("l2/e"), 0755) == 0 && symlink("a/x", P("l2/sym")) == 0 && mkfifo(P("l2/fifo"), 0644) == 0);
    mkdirs(P("l2/deep/1/2/3"), 0755); REQUIRE(wr(P("l2/deep/1/2/3/file"), "deep") == 0);
    REQUIRE(wr(P("l2/keep"), "keep") == 0 && wr(P("l2/lf"), "LF") == 0 && wr(P("l2/lowerlink"), "LL") == 0 && wr(P("l2/xa"), "xa") == 0 && wr(P("l2/xc"), "xc") == 0);
    REQUIRE(mkdir(P("l2/big"), 0755) == 0 && mkdir(P("l1/big"), 0755) == 0);
    for (int i = 0; i < 500; i++) { char n[64]; snprintf(n, sizeof n, "l2/big/f%03d", i); REQUIRE(wr(P(n), "2") == 0); }
    for (int i = 400; i < 700; i++) { char n[64]; snprintf(n, sizeof n, "l1/big/f%03d", i); REQUIRE(wr(P(n), "1") == 0); }
    if (xattrs) CHECK(setxattr(P("l2/xc"), "user.c", "cv", 2, 0) == 0);
    /* lower 1 (top) */
    REQUIRE(mkdir(P("l1/a"), 0750) == 0 && wr(P("l1/a/x"), "l1x") == 0 && wr(P("l1/a/z"), "l1z") == 0);
    REQUIRE(mknod(P("l1/b"), S_IFCHR, makedev(0, 0)) == 0);   /* hides l2/b */
    REQUIRE(mkdir(P("l1/d"), 0755) == 0 && opaque_lower(P("l1/d")) == 0 && wr(P("l1/d/g"), "l1dg") == 0);
    REQUIRE(mkdir(P("l1/c"), 0755) == 0);
}
static void merged(void) {
    build_layers();
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(P("l1:") , NULL, NULL, NULL)) == -1 && errno == EINVAL);   /* trailing ':' */
    char lower[256]; snprintf(lower, sizeof lower, "%s:%s", P("l1"), P("l2"));
    REQUIRE(mount("overlay", P("m"), "overlay", 0, opts(lower, P("u"), P("w"), NULL)) == 0);
    CHECK(is(P("m/a/x"), "l1x") && is(P("m/a/y"), "l2y") && is(P("m/a/z"), "l1z"));
    CHECK(absent(P("m/b")) && absent(P("m/d/f")) && is(P("m/d/g"), "l1dg"));
    CHECK(listed(P("m"), "a,big,c,d,deep,e,fifo,hl1,hl2,keep,lf,lowerlink,sym,xa,xc"));
    CHECK(listed(P("m/a"), "x,y,z") && listed(P("m/d"), "g") && listed(P("m/c"), ""));
    char b[256]; CHECK(readlink(P("m/sym"), b, sizeof b) == 3 && !memcmp(b, "a/x", 3) && is(P("m/sym"), "l1x"));
    struct stat st, s2, s3; CHECK(stat(P("m/a"), &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0750);
    CHECK(lstat(P("m/fifo"), &st) == 0 && S_ISFIFO(st.st_mode));
    struct statfs fs; CHECK(statfs(P("m"), &fs) == 0 && fs.f_type == OVL_MAGIC);
    CHECK(stat(P("m/a/x"), &st) == 0 && stat(P("m/a/y"), &s2) == 0 && stat(P("l1/a/x"), &s3) == 0 && st.st_dev == s2.st_dev && st.st_dev != s3.st_dev && st.st_ino != s2.st_ino);
    CHECK(stat(P("m/hl1"), &st) == 0 && stat(P("m/hl2"), &s2) == 0 && st.st_ino == s2.st_ino && st.st_nlink == 2);
    DIR* d = opendir(P("m/a")); struct dirent* e; bool ino_ok = false;
    CHECK(stat(P("m/a/y"), &st) == 0);
    while (d && (e = readdir(d))) if (!strcmp(e->d_name, "y")) ino_ok = e->d_ino == st.st_ino && e->d_type == DT_REG;
    if (d) closedir(d);
    CHECK(ino_ok);
    CHECK(contains("/proc/self/mountinfo", " - overlay overlay ") && contains("/proc/self/mounts", "lowerdir="));
    /* a big merged directory, read in several getdents batches; two listings at once keep their own snapshots */
    char* names = malloc(16384); CHECK(names && list(P("m/big"), names, 16384) == 700); free(names);
    DIR *d1 = opendir(P("m/big")), *d2; int first = 0, total = 0, again = 0;
    for (int i = 0; d1 && i < 10 && readdir(d1); i++) first++;
    d2 = opendir(P("m/big")); while (d2 && readdir(d2)) again++;
    if (d2) closedir(d2);
    while (d1 && readdir(d1)) total++;
    if (d1) closedir(d1);
    CHECK(first == 10 && first + total == 702 && again == 702);
    puts("[64] OVL PASS: merged view (two lowers, whiteout, opaque lower dir, readdir dedup, symlink, fifo, st_dev/st_ino, hard links, statfs magic, mountinfo, 700-entry merged dir, concurrent listings)"); fflush(stdout);
}

/* 2. copy-up */
static void copy_up(void) {
    struct stat st, before;
    CHECK(stat(P("m/a/y"), &before) == 0);
    int fd = open(P("m/a/y"), O_WRONLY | O_APPEND); CHECK(fd >= 0 && write(fd, "+", 1) == 1); if (fd >= 0) close(fd);
    CHECK(is(P("m/a/y"), "l2y+") && is(P("u/a/y"), "l2y+") && is(P("l2/a/y"), "l2y"));
    CHECK(stat(P("m/a/y"), &st) == 0 && st.st_ino == before.st_ino);   /* the same inode number after copy-up */
    CHECK(stat(P("u/a"), &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0750);
    CHECK(wr(P("m/a/x"), "new") == 0 && is(P("m/a/x"), "new") && is(P("l1/a/x"), "l1x"));
    CHECK(chmod(P("m/deep/1/2/3/file"), 0600) == 0 && stat(P("u/deep/1/2/3/file"), &st) == 0 && (st.st_mode & 07777) == 0600 && is(P("u/deep/1/2/3/file"), "deep"));
    CHECK(stat(P("l2/deep/1/2/3/file"), &st) == 0 && (st.st_mode & 07777) == 0644);
    CHECK(truncate(P("m/hl1"), 2) == 0 && is(P("m/hl1"), "ha") && is(P("l2/hl1"), "hard"));
    struct timespec t[2] = {{1000000000, 0}, {1200000000, 0}};
    CHECK(utimensat(AT_FDCWD, P("m/e"), t, 0) == 0 && stat(P("u/e"), &st) == 0 && S_ISDIR(st.st_mode) && st.st_mtime == 1200000000);
    CHECK(stat(P("m/e"), &st) == 0 && st.st_mtime == 1200000000);
    /* chown copies up too (nginx chowns its lower /var/cache/nginx dirs at start) */
    CHECK(chown(P("m/deep/1"), 101, 102) == 0 && stat(P("m/deep/1"), &st) == 0 && st.st_uid == 101 && st.st_gid == 102 && stat(P("u/deep/1"), &st) == 0 && st.st_uid == 101);
    CHECK(lchown(P("m/sym"), 103, 103) == 0 || errno == EPERM);
    fd = open(P("m/a/z"), O_RDWR); CHECK(fd >= 0);
    if (fd >= 0) {
        char* map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); CHECK(map != MAP_FAILED);
        if (map != MAP_FAILED) { map[0] = 'M'; map[1] = 'M'; msync(map, 4096, MS_SYNC); munmap(map, 4096); }
        close(fd);
    }
    CHECK(is(P("m/a/z"), "MMz") && is(P("u/a/z"), "MMz") && is(P("l1/a/z"), "l1z"));
    /* lower files written a moment ago (their data and size are in the page cache only) are copied and executed whole */
    static char page[9000]; memset(page, 'q', sizeof page); struct stat fresh;
    for (int i = 0; i < 8; i++) {
        char low[64], merged[64]; snprintf(low, sizeof low, "l2/big/new%d", i); snprintf(merged, sizeof merged, "m/big/new%d", i);
        int w = open(P(low), O_WRONLY | O_CREAT | O_TRUNC, 0644); CHECK(w >= 0 && write(w, page, sizeof page) == (ssize_t)sizeof page); if (w >= 0) close(w);
        CHECK(chmod(P(merged), 0600) == 0 && stat(P(merged), &fresh) == 0 && fresh.st_size == (off_t)sizeof page && unlink(P(merged)) == 0 && unlink(P(low)) == 0);
    }
    fd = open(P("m/lf"), O_RDONLY); char b[16] = {0}; CHECK(fd >= 0 && read(fd, b, 15) == 2 && !strcmp(b, "LF")); if (fd >= 0) close(fd);
    CHECK(access(P("u/lf"), F_OK) == -1);   /* reading copies nothing */
    puts("[64] OVL PASS: copy-up (append, O_TRUNC, chmod with deep parents, truncate, utimes on a directory, shared mmap; st_ino kept; reads copy nothing)"); fflush(stdout);
}

/* 3. removal and whiteouts */
static void removal(void) {
    CHECK(unlink(P("m/a/x")) == 0 && absent(P("m/a/x")) && is_whiteout(P("u/a/x")) && is(P("l1/a/x"), "l1x"));
    CHECK(unlink(P("m/hl2")) == 0 && absent(P("m/hl2")) && is_whiteout(P("u/hl2")) && is(P("m/hl1"), "ha"));
    CHECK(rmdir(P("m/c")) == 0 && absent(P("m/c")) && is_whiteout(P("u/c")));
    CHECK(rmdir(P("m/a")) == -1 && errno == ENOTEMPTY);
    CHECK(unlink(P("m/d")) == -1 && errno == EISDIR);
    CHECK(rmdir(P("m/keep")) == -1 && errno == ENOTDIR);
    CHECK(unlink(P("m/nothing")) == -1 && errno == ENOENT);
    CHECK(unlink(P("m/a/y")) == 0 && unlink(P("m/a/z")) == 0 && listed(P("m/a"), "") && rmdir(P("m/a")) == 0);
    CHECK(absent(P("m/a")) && is_whiteout(P("u/a")));
    /* open, then removed: an upper file and a lower file stay usable through the descriptor */
    int fd = open(P("m/tmpf"), O_RDWR | O_CREAT, 0600); CHECK(fd >= 0 && write(fd, "abc", 3) == 3);
    CHECK(unlink(P("m/tmpf")) == 0 && absent(P("m/tmpf")) && absent(P("u/tmpf")));
    char b[16] = {0}; CHECK(fd >= 0 && pwrite(fd, "Z", 1, 0) == 1 && pread(fd, b, 3, 0) == 3 && !strcmp(b, "Zbc")); if (fd >= 0) close(fd);
    fd = open(P("m/keep"), O_RDONLY); CHECK(fd >= 0 && unlink(P("m/keep")) == 0 && absent(P("m/keep")));
    memset(b, 0, sizeof b); CHECK(fd >= 0 && pread(fd, b, 4, 0) == 4 && !strcmp(b, "keep")); if (fd >= 0) close(fd);
    puts("[64] OVL PASS: removal (whiteouts for lower names, rmdir of lower and merged dirs, ENOTEMPTY/EISDIR/ENOTDIR, removed-while-open upper and lower files)"); fflush(stdout);
}

/* 4. creation over whiteouts */
static void creation(void) {
    CHECK(mkdir(P("m/a"), 0700) == 0 && listed(P("m/a"), "") && opaque_upper(P("u/a"), "trusted"));
    CHECK(wr(P("m/a/x"), "fresh") == 0 && is(P("m/a/x"), "fresh") && listed(P("m/a"), "x"));
    CHECK(wr(P("m/c"), "file over a removed dir") == 0 && is(P("m/c"), "file over a removed dir"));
    CHECK(mkdir(P("m/newd"), 0755) == 0 && !opaque_upper(P("u/newd"), "trusted"));
    CHECK(mkdir(P("m/newd"), 0755) == -1 && errno == EEXIST && mkdir(P("m/d"), 0755) == -1 && errno == EEXIST);
    CHECK(wr(P("m/.wh..wh..opq"), "x") == -EINVAL);
    CHECK(symlink("target", P("m/newlink")) == 0 && mknod(P("m/newfifo"), S_IFIFO | 0600, 0) == 0);
    struct stat st; CHECK(lstat(P("u/newlink"), &st) == 0 && S_ISLNK(st.st_mode) && lstat(P("m/newfifo"), &st) == 0 && S_ISFIFO(st.st_mode));
    puts("[64] OVL PASS: creation (mkdir over a whiteout is opaque, files over whiteouts, EEXIST, reserved marker name, symlinks, fifos)"); fflush(stdout);
}

/* 5. rename */
static void renames(void) {
    CHECK(rename(P("m/deep/1/2/3/file"), P("m/moved")) == 0 && is(P("m/moved"), "deep") && absent(P("m/deep/1/2/3/file")) && is_whiteout(P("u/deep/1/2/3/file")));
    CHECK(rename(P("m/d"), P("m/d2")) == -1 && errno == EXDEV);       /* a lower directory: mv copies */
    CHECK(rename(P("m/big"), P("m/big2")) == -1 && errno == EXDEV);   /* merged */
    CHECK(mkdir(P("m/nd"), 0755) == 0 && wr(P("m/nd/f"), "nd") == 0 && rename(P("m/nd"), P("m/nd2")) == 0 && is(P("m/nd2/f"), "nd") && absent(P("m/nd")));
    CHECK(wr(P("m/r1"), "1") == 0 && wr(P("m/r2"), "2") == 0);
    CHECK(renameat2_(P("m/r1"), P("m/r2"), 1) == -1 && errno == EEXIST);                       /* NOREPLACE */
    CHECK(renameat2_(P("m/r1"), P("m/r2"), 2) == 0 && is(P("m/r1"), "2") && is(P("m/r2"), "1")); /* EXCHANGE */
    CHECK(renameat2_(P("m/r1"), P("m/lf"), 2) == 0 && is(P("m/r1"), "LF") && is(P("m/lf"), "2") && is(P("l2/lf"), "LF"));   /* with a lower file */
    CHECK(renameat2_(P("m/r1"), P("m/r9"), 4) == -1 && errno == EINVAL);                       /* WHITEOUT */
    CHECK(renameat2_(P("m/r1"), P("m/nothere"), 2) == -1 && errno == ENOENT);
    CHECK(rename(P("m/r2"), P("m/xa")) == 0 && is(P("m/xa"), "1") && is(P("l2/xa"), "xa"));      /* over a lower file */
    CHECK(rename(P("m/nd2"), P("m/nd2/sub")) == -1 && errno == EINVAL);
    CHECK(wr(P("m/xa2"), "xa2") == 0);
    CHECK(mkdir(P("m/nd3"), 0755) == 0 && rename(P("m/nd3"), P("m/e")) == 0 && listed(P("m/e"), ""));   /* over an empty merged dir */
    CHECK(rename(P("m/moved"), P("m/newd")) == -1 && errno == EISDIR && rename(P("m/newd"), P("m/moved")) == -1 && errno == ENOTDIR);
    puts("[64] OVL PASS: rename (copy-up + whiteout, EXDEV for lower/merged dirs, upper-only dirs, NOREPLACE, EXCHANGE with lower files, WHITEOUT EINVAL, over lower files and empty merged dirs)"); fflush(stdout);
}

/* 6. hard links and xattrs */
static void links_and_xattrs(void) {
    struct stat a, b;
    CHECK(link(P("m/lowerlink"), P("m/ll2")) == 0 && stat(P("m/lowerlink"), &a) == 0 && stat(P("m/ll2"), &b) == 0 && a.st_ino == b.st_ino && a.st_nlink == 2);
    CHECK(stat(P("u/lowerlink"), &a) == 0 && stat(P("u/ll2"), &b) == 0 && a.st_ino == b.st_ino && is(P("m/ll2"), "LL"));
    CHECK(link(P("m/lowerlink"), P("m/xa2")) == -1 && errno == EEXIST);
    if (xattrs) {
        CHECK(setxattr(P("m/xc"), "user.k", "v", 1, 0) == 0);   /* copy-up keeps user.c */
        char v[16] = {0}; CHECK(getxattr(P("m/xc"), "user.k", v, sizeof v) == 1 && v[0] == 'v');
        CHECK(getxattr(P("u/xc"), "user.c", v, sizeof v) == 2 && !memcmp(v, "cv", 2));
        CHECK(getxattr(P("l2/xc"), "user.k", v, sizeof v) == -1 && getxattr(P("u/xc"), "user.k", v, sizeof v) == 1);
        CHECK(setxattr(P("m/xc"), "trusted.overlay.foo", "1", 1, 0) == -1 && errno == EOPNOTSUPP);
        CHECK(getxattr(P("m/a"), "trusted.overlay.opaque", v, sizeof v) == -1 && errno == EOPNOTSUPP);
        char names[512]; ssize_t n = listxattr(P("m/a"), names, sizeof names); bool private_shown = false;
        for (ssize_t at = 0; at < n; at += (ssize_t)strlen(names + at) + 1) if (!strncmp(names + at, "trusted.overlay.", 16)) private_shown = true;
        CHECK(n >= 0 && !private_shown);
        CHECK(removexattr(P("m/xc"), "user.k") == 0 && getxattr(P("m/xc"), "user.k", v, sizeof v) == -1 && errno == ENODATA);
    } else {
        char v[8]; CHECK(setxattr(P("m/xc"), "user.k", "v", 1, 0) == -1 && errno == EOPNOTSUPP && getxattr(P("m/xc"), "user.k", v, sizeof v) == -1);
    }
    puts(xattrs ? "[64] OVL PASS: hard links (copy-up then link, one st_ino), xattrs (copy-up keeps them, private names hidden and refused)"
                : "[64] OVL PASS: hard links (copy-up then link, one st_ino), xattrs (EOPNOTSUPP from the ext4 upper)"); fflush(stdout);
}

/* 7. mount rules: busy, read-only, layers, hostile options */
static void rules(void) {
    int fd = open(P("m/xa2"), O_RDONLY); CHECK(fd >= 0 && umount(P("m")) == -1 && errno == EBUSY); if (fd >= 0) close(fd);
    CHECK(umount(P("m")) == 0 && is(P("u/xa2"), "xa2"));
    char lower[300]; snprintf(lower, sizeof lower, "%s:%s", P("l1"), P("l2"));
    /* read-only: two lowers, no upper */
    REQUIRE(mount("overlay", P("m"), "overlay", 0, opts(lower, NULL, NULL, NULL)) == 0);
    struct statvfs v; CHECK(statvfs(P("m"), &v) == 0 && (v.f_flag & ST_RDONLY) && is(P("m/a/x"), "l1x"));
    CHECK(wr(P("m/new"), "x") == -EROFS && mkdir(P("m/nd"), 0755) == -1 && errno == EROFS && open(P("m/a/x"), O_WRONLY) == -1 && errno == EROFS);
    CHECK(umount(P("m")) == 0);
    /* hostile */
    CHECK(mount("overlay", P("m"), "overlay", 0, NULL) == -1 && errno == EINVAL);
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(P("l1"), NULL, NULL, NULL)) == -1 && errno == EINVAL);          /* one lower, no upper */
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(lower, P("u"), NULL, NULL)) == -1 && errno == EINVAL);          /* no workdir */
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(P("nope"), P("u"), P("w"), NULL)) == -1 && errno == ENOENT);
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(P("l2/lf"), P("u"), P("w"), NULL)) == -1 && errno == ENOTDIR);
    char twice[600]; snprintf(twice, sizeof twice, "%s::%s", P("l1"), P("l2"));
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(twice, P("u"), P("w"), NULL)) == -1 && errno == EINVAL);
    mkdir(P("u/wi"), 0755);
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(lower, P("u"), P("u/wi"), NULL)) == -1 && errno == EINVAL);     /* workdir inside upperdir */
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(lower, P("u"), P("w"), "bogus")) == -1 && errno == EINVAL);
    char overlap[600]; snprintf(overlap, sizeof overlap, "%s:%s", P("l2"), P("l2/a"));
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(overlap, P("u"), P("w"), NULL)) == -1 && errno == ELOOP);   /* a lower inside a lower */
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(lower, P("l2/d"), P("w"), NULL)) == -1 && errno == ELOOP);   /* the upper inside a lower */
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(lower, P("u"), P("w"), "metacopy=on")) == -1 && errno == EINVAL);
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(lower, P("u"), P("w"), "index=on")) == -1 && errno == EINVAL);
    CHECK(mount("overlay", P("m"), "overlay", 0, opts(lower, P("u"), P("w"), "redirect_dir=off,index=off,xino=off,metacopy=off,volatile")) == 0);
    CHECK(is(P("m/xa2"), "xa2") && umount(P("m")) == 0);
    char* huge = malloc(5000); memset(huge, 'a', 4999); huge[4999] = 0; memcpy(huge, "lowerdir=", 9);
    CHECK(mount("overlay", P("m"), "overlay", 0, huge) == -1 && errno == EINVAL); free(huge);
    /* an overlay is not a layer */
    REQUIRE(mount("overlay", P("m"), "overlay", 0, opts(lower, P("u"), P("w"), NULL)) == 0);
    char nested[300]; snprintf(nested, sizeof nested, "%s:%s", P("m"), P("l2")); mkdir(P("m2"), 0755);
    CHECK(mount("overlay", P("m2"), "overlay", 0, opts(nested, NULL, NULL, NULL)) == -1 && errno == EINVAL);
    CHECK(umount(P("m")) == 0);
    /* 60 layers (and 65: EINVAL) */
    mkdir(P("many"), 0755); char* layers = malloc(4200); layers[0] = 0;
    for (int i = 0; i < 65; i++) {
        char d[64], f[80]; snprintf(d, sizeof d, "many/%02d", i); mkdir(P(d), 0755); snprintf(f, sizeof f, "many/%02d/f%02d", i, i); wr(P(f), d);
        snprintf(f, sizeof f, "many/%02d/same", i); wr(P(f), d);
    }
    for (int i = 0; i < 60; i++) { if (i) strcat(layers, ":"); strcat(layers, P("")); strcat(layers, "many/"); char n[8]; snprintf(n, sizeof n, "%02d", i); strcat(layers, n); }
    CHECK(mount("overlay", P("m"), "overlay", MS_RDONLY, opts(layers, NULL, NULL, NULL)) == 0);
    char names[2048]; CHECK(list(P("m"), names, sizeof names) == 61 && is(P("m/same"), "many/00") && is(P("m/f59"), "many/59"));
    CHECK(umount(P("m")) == 0);
    for (int i = 60; i < 65; i++) { strcat(layers, ":"); strcat(layers, P("")); strcat(layers, "many/"); char n[8]; snprintf(n, sizeof n, "%02d", i); strcat(layers, n); }
    CHECK(mount("overlay", P("m"), "overlay", MS_RDONLY, opts(layers, NULL, NULL, NULL)) == -1 && errno == EINVAL);
    free(layers);
    /* a layer whose own mount goes away stays usable by the overlay */
    mkdir(P("lt"), 0755); REQUIRE(mount("tmpfs", P("lt"), "tmpfs", 0, NULL) == 0 && wr(P("lt/ltfile"), "lt") == 0);
    char two[300]; snprintf(two, sizeof two, "%s:%s", P("lt"), P("l2"));
    REQUIRE(mount("overlay", P("m"), "overlay", MS_RDONLY, opts(two, NULL, NULL, NULL)) == 0);
    CHECK(umount(P("lt")) == 0 && absent(P("lt/ltfile")) && is(P("m/ltfile"), "lt"));
    CHECK(umount(P("m")) == 0);
    puts("[64] OVL PASS: rules (EBUSY while open, read-only two-lower overlay, EINVAL/ENOENT/ENOTDIR for bad options, workdir inside upperdir, no stacking, 60 layers and 65 EINVAL, a layer outliving its unmount)"); fflush(stdout);
}

/* 8. the new mount API with lowerdir+ */
static void mount_api(void) {
    mkdir(P("u2"), 0755); mkdir(P("w2"), 0755); mkdir(P("m2"), 0755);
    int fs = (int)syscall(SYS_fsopen, "overlay", 0); CHECK(fs >= 0);
    if (fs < 0) return;
    CHECK(syscall(SYS_fsconfig, fs, 1, "lowerdir+", P("l1"), 0) == 0 && syscall(SYS_fsconfig, fs, 1, "lowerdir+", P("l2"), 0) == 0);
    CHECK(syscall(SYS_fsconfig, fs, 1, "upperdir", P("u2"), 0) == 0 && syscall(SYS_fsconfig, fs, 1, "workdir", P("w2"), 0) == 0);
    CHECK(syscall(SYS_fsconfig, fs, 6, NULL, NULL, 0) == 0);
    int mfd = (int)syscall(SYS_fsmount, fs, 0, 0); CHECK(mfd >= 0);
    CHECK(mfd >= 0 && syscall(SYS_move_mount, mfd, "", AT_FDCWD, P("m2"), 4) == 0);   /* MOVE_MOUNT_F_EMPTY_PATH */
    CHECK(is(P("m2/a/x"), "l1x") && is(P("m2/a/y"), "l2y") && wr(P("m2/api"), "api") == 0 && is(P("u2/api"), "api"));
    if (mfd >= 0) close(mfd);
    close(fs);
    CHECK(umount(P("m2")) == 0);
    /* open_tree(CLONE | AT_RECURSIVE) takes the mounts below along; mount_setattr(AT_RECURSIVE) reaches them, not the source */
    enum { CLONE_TREE = 1, RECURSIVE = 0x8000 }; struct { uint64_t set, clr, propagation, userns; } ro = {1, 0, 0, 0}, rw = {0, 1, 0, 0};
    mkdir(P("rt"), 0755); mkdir(P("rd"), 0755); CHECK(mount("tmpfs", P("rt"), "tmpfs", 0, NULL) == 0);
    mkdir(P("rt/sub"), 0755); CHECK(mount("tmpfs", P("rt/sub"), "tmpfs", 0, NULL) == 0 && wr(P("rt/sub/f"), "deep") == 0);
    int one = (int)syscall(SYS_open_tree, AT_FDCWD, P("rt"), CLONE_TREE | O_CLOEXEC); CHECK(one >= 0);
    CHECK(syscall(SYS_move_mount, one, "", AT_FDCWD, P("rd"), 4) == 0 && absent(P("rd/sub/f")) && umount(P("rd")) == 0); close(one);
    int all = (int)syscall(SYS_open_tree, AT_FDCWD, P("rt"), CLONE_TREE | RECURSIVE | O_CLOEXEC); CHECK(all >= 0);
    CHECK(syscall(SYS_move_mount, all, "", AT_FDCWD, P("rd"), 4) == 0 && is(P("rd/sub/f"), "deep")); close(all);
    CHECK(syscall(442, AT_FDCWD, P("rd"), 0, &ro, sizeof ro) == 0 && wr(P("rd/x"), "1") == -EROFS && wr(P("rd/sub/x"), "1") == 0);
    CHECK(syscall(442, AT_FDCWD, P("rd"), RECURSIVE, &ro, sizeof ro) == 0 && wr(P("rd/sub/y"), "1") == -EROFS && wr(P("rt/sub/y"), "1") == 0 && wr(P("rt/y"), "1") == 0);
    CHECK(syscall(442, AT_FDCWD, P("rd"), RECURSIVE, &rw, sizeof rw) == 0 && wr(P("rd/sub/z"), "1") == 0 && wr(P("rd/z"), "1") == 0);
    CHECK(umount(P("rd")) == -1 && errno == EBUSY && umount2(P("rd"), MNT_DETACH) == 0 && umount(P("rt/sub")) == 0 && umount(P("rt")) == 0);
    puts("[64] OVL PASS: new mount API (fsopen overlay, fsconfig lowerdir+ twice, upperdir, workdir, fsmount, move_mount, recursive open_tree and mount_setattr)"); fflush(stdout);
}
/* 8b. names made below a bind (ln, mkfifo, mknod, O_TMPFILE + linkat) land in the source directory; a read-only bind refuses them */
static void bind_names(bool ext4) {
    struct stat st; mkdir(P("rs"), 0755); mkdir(P("rb"), 0755); CHECK(wr(P("rs/a"), "a") == 0);
    CHECK(mount(P("rs"), P("rb"), NULL, MS_BIND, NULL) == 0);
    CHECK(link(P("rb/a"), P("rb/b")) == 0 && is(P("rs/b"), "a") && stat(P("rs/a"), &st) == 0 && st.st_nlink == 2);
    CHECK(mkfifo(P("rb/fifo"), 0600) == 0 && stat(P("rs/fifo"), &st) == 0 && S_ISFIFO(st.st_mode));
    CHECK(mknod(P("rb/null"), S_IFCHR | 0666, makedev(1, 3)) == 0 && stat(P("rs/null"), &st) == 0 && S_ISCHR(st.st_mode));
    CHECK(link(P("rb/a"), P("rb/b")) == -1 && errno == EEXIST && mkfifo(P("rb/fifo"), 0600) == -1 && errno == EEXIST);
    if (ext4) {
        int fd = open(P("rb"), O_TMPFILE | O_RDWR, 0600); CHECK(fd >= 0 && write(fd, "t", 1) == 1);
        char self[64]; snprintf(self, sizeof self, "/proc/self/fd/%d", fd);
        CHECK(linkat(AT_FDCWD, self, AT_FDCWD, P("rb/tmp"), AT_SYMLINK_FOLLOW) == 0 && is(P("rs/tmp"), "t")); if (fd >= 0) close(fd);
    }
    CHECK(mount(NULL, P("rb"), NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) == 0);
    CHECK(link(P("rb/a"), P("rb/c")) == -1 && errno == EROFS); CHECK(mkfifo(P("rb/p"), 0600) == -1 && errno == EROFS);
    CHECK(mkdir(P("rb/d"), 0700) == -1 && errno == EROFS && wr(P("rb/a"), "x") == -EROFS && unlink(P("rb/a")) == -1 && errno == EROFS);
    if (ext4) CHECK(open(P("rb"), O_TMPFILE | O_RDWR, 0600) == -1 && errno == EROFS);
    CHECK(umount(P("rb")) == 0 && rmdir(P("rb")) == 0 && rm_rf(P("rs")) == 0);   /* nothing was left below the mount point */
    puts("[64] OVL PASS: hard links, fifos, device nodes and unnamed files below a bind land in its source, EROFS on a read-only bind"); fflush(stdout);
}

/* 9. a container root: overlay of "/" (the root filesystem) + a tmpfs upper, pivot_root, exec inside */
static int inside(void) {
    char b[64];
    CHILD(access("/bin/overlay64", X_OK) == 0 && access("/nexus/test-overlay", F_OK) == 0, 2);
    CHILD(wr("/container-file", "inside") == 0 && is("/container-file", "inside"), 3);
    CHILD(rd("/proc/self/mounts", b, sizeof b) > 0 && contains("/proc/self/mounts", "overlay / overlay"), 4);
    struct statfs fs; CHILD(statfs("/", &fs) == 0 && fs.f_type == OVL_MAGIC, 5);
    CHILD(unlink("/nexus/test-overlay") == 0 && absent("/nexus/test-overlay"), 6);   /* a whiteout over the root fs file */
    CHILD(is("/b/h", "host-file") && wr("/b/c", "from-container") == 0 && mkdir("/b/d", 0755) == 0, 7);   /* writes into a bind (podman volumes) */
    puts("[64] OVL inside the container root: exec, writes, /proc, statfs, whiteout over the host's file"); fflush(stdout);
    return 0;
}
static void container(void) {
    mkdir("/tmp/ovc", 0755); REQUIRE(mount("tmpfs", "/tmp/ovc", "tmpfs", 0, NULL) == 0);
    REQUIRE(mkdir("/tmp/ovc/u", 0755) == 0 && mkdir("/tmp/ovc/w", 0755) == 0 && mkdir("/tmp/ovc/root", 0755) == 0);
    rm_rf("/tmp/ovc-host"); REQUIRE(mkdir("/tmp/ovc-host", 0755) == 0 && wr("/tmp/ovc-host/h", "host-file") == 0);
    pid_t pid = fork();
    if (!pid) {
        CHILD(unshare(CLONE_NEWNS) == 0 && mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0, 10);
        CHILD(mount("overlay", "/tmp/ovc/root", "overlay", 0, "lowerdir=/,upperdir=/tmp/ovc/u,workdir=/tmp/ovc/w") == 0, 11);
        mkdir("/tmp/ovc/root/proc", 0555); mkdir("/tmp/ovc/root/dev", 0755); mkdir("/tmp/ovc/root/b", 0755);
        CHILD(mount("/tmp/ovc-host", "/tmp/ovc/root/b", NULL, MS_BIND, NULL) == 0, 21);   /* a volume: a root-fs directory */
        CHILD(mount("proc", "/tmp/ovc/root/proc", "proc", 0, NULL) == 0, 12);
        /* crun's and runc's sequence: keep the old root open, pivot_root(".", "."), fchdir to the old root, make it a
         * slave, detach it, until umount2 says EINVAL */
        int oldroot = open("/", O_DIRECTORY | O_PATH | O_CLOEXEC), newroot = open("/tmp/ovc/root", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        CHILD(oldroot >= 0 && newroot >= 0 && fchdir(newroot) == 0 && syscall(SYS_pivot_root, ".", ".") == 0, 13);
        CHILD(fchdir(oldroot) == 0 && mount(NULL, ".", NULL, MS_SLAVE | MS_REC, NULL) == 0 && umount2(".", MNT_DETACH) == 0, 19);
        CHILD(umount2(".", MNT_DETACH) == -1 && errno == EINVAL && chdir("/") == 0, 20);
        close(oldroot); close(newroot);
        char* argv[] = {"overlay64", "inside", NULL};
        execv("/bin/overlay64", argv);
        _exit(14);
    }
    CHECK(wait_child(pid) == 0);
    CHECK(is("/tmp/ovc/u/container-file", "inside") && is_whiteout("/tmp/ovc/u/nexus/test-overlay") && access("/nexus/test-overlay", F_OK) == 0);
    CHECK(is("/tmp/ovc-host/c", "from-container") && rm_rf("/tmp/ovc-host") == 0);
    CHECK(umount("/tmp/ovc") == 0);
    puts("[64] OVL PASS: container root (overlay of the root filesystem, pivot_root, proc, exec inside, host files untouched)"); fflush(stdout);
}

/* 10. unprivileged: a user namespace mounts tmpfs + overlay (userxattr); without one: EPERM */
static void unprivileged(void) {
    mkdir("/tmp/ovu", 0777); chmod("/tmp/ovu", 0777);
    rmdir("/tmp/ovu-home"); CHECK(mkdir("/tmp/ovu-home", 0700) == 0 && chown("/tmp/ovu-home", 1000, 1000) == 0);
    pid_t pid = fork();
    if (!pid) {
        CHILD(setgid(1000) == 0 && setuid(1000) == 0 && prctl(PR_SET_DUMPABLE, 1) == 0, 2);
        CHILD(mount("overlay", "/tmp/ovu", "overlay", 0, "lowerdir=/bin:/etc") == -1 && errno == EPERM, 3);
        CHILD(unshare(CLONE_NEWUSER | CLONE_NEWNS) == 0, 4);
        CHILD(wr("/proc/self/uid_map", "0 1000 1") == 0 && wr("/proc/self/setgroups", "deny") == 0 && wr("/proc/self/gid_map", "0 1000 1") == 0, 5);
        /* containers/storage's rootless untar: bind a root-fs directory the user owns onto itself, enter it, pivot_root */
        CHILD(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0 && mount("/tmp/ovu-home", "/tmp/ovu-home", NULL, MS_BIND | MS_REC, NULL) == 0, 16);
        CHILD(chdir("/tmp/ovu-home") == 0 && mkdir("./.pivot_root42", 0700) == 0, 17);
        CHILD(rmdir("./.pivot_root42") == 0 && chdir("/") == 0 && umount2("/tmp/ovu-home", MNT_DETACH) == 0, 18);
        /* util-linux 2.39+ mounts through the new API: a user namespace's root may use it in its own mount namespace */
        struct { uint64_t set, clr, propagation, userns; } sa = {0, 0, MS_SLAVE, 0};
        CHILD(syscall(442, AT_FDCWD, "/", 0x8000 /* AT_RECURSIVE */, &sa, sizeof sa) == 0, 19);
        int tree = (int)syscall(428, AT_FDCWD, "/tmp/ovu-home", 1 /* OPEN_TREE_CLONE */ | O_CLOEXEC); CHILD(tree >= 0, 20);
        CHILD(syscall(429, tree, "", AT_FDCWD, "/tmp/ovu", 4 /* MOVE_MOUNT_F_EMPTY_PATH */) == 0 && umount2("/tmp/ovu", MNT_DETACH) == 0, 21);
        close(tree);
        /* crun (rootless): /dev as an fsmount tmpfs moved into place, device files created through that fd, each host
         * device bound onto its file through /proc/self/fd, propagation set through the mount fd */
        int fsfd = (int)syscall(430, "tmpfs", 1); CHILD(fsfd >= 0, 22);
        CHILD(syscall(431, fsfd, 6 /* FSCONFIG_CMD_CREATE */, NULL, NULL, 0) == 0, 23);
        int mfd = (int)syscall(432, fsfd, 1, 0); CHILD(mfd >= 0, 24);
        CHILD(syscall(429, mfd, "", AT_FDCWD, "/tmp/ovu", 4) == 0, 25);
        char fdpath[64]; snprintf(fdpath, sizeof fdpath, "/proc/self/fd/%d", mfd);
        CHILD(mount(NULL, fdpath, NULL, MS_REC | MS_PRIVATE, NULL) == 0, 26);
        int dev = openat(mfd, "full", O_CREAT | O_WRONLY | O_CLOEXEC, 0700); CHILD(dev >= 0, 27);
        snprintf(fdpath, sizeof fdpath, "/proc/self/fd/%d", dev);
        if (mount("/dev/full", fdpath, NULL, MS_BIND, NULL)) {
            struct stat a, b; int ea = stat("/dev/full", &a) ? errno : 0, eb = stat("/tmp/ovu/full", &b) ? errno : 0, ec = fstat(dev, &b) ? errno : 0;
            printf("[64] OVL bind /dev/full onto %s: errno %d (stat source %d, target %d, fstat %d)\n", fdpath, errno, ea, eb, ec); fflush(stdout); _exit(28);
        }
        struct stat ds; CHILD(stat("/tmp/ovu/full", &ds) == 0 && S_ISCHR(ds.st_mode) && ds.st_rdev == makedev(1, 7), 29);
        close(dev); close(mfd); close(fsfd);
        CHILD(umount2("/tmp/ovu/full", MNT_DETACH) == 0 && umount2("/tmp/ovu", MNT_DETACH) == 0, 30);
        CHILD(mount("tmpfs", "/tmp/ovu", "tmpfs", 0, NULL) == 0, 6);
        CHILD(mkdir("/tmp/ovu/l", 0755) == 0 && mkdir("/tmp/ovu/u", 0755) == 0 && mkdir("/tmp/ovu/w", 0755) == 0 && mkdir("/tmp/ovu/m", 0755) == 0, 7);
        CHILD(mkdir("/tmp/ovu/l/dir", 0755) == 0 && wr("/tmp/ovu/l/dir/f", "u") == 0, 8);
        CHILD(mount("overlay", "/tmp/ovu/m", "overlay", 0, "lowerdir=/tmp/ovu/l,upperdir=/tmp/ovu/u,workdir=/tmp/ovu/w,userxattr") == 0, 9);
        CHILD(is("/tmp/ovu/m/dir/f", "u") && wr("/tmp/ovu/m/dir/g", "g") == 0 && is("/tmp/ovu/u/dir/g", "g"), 10);
        CHILD(unlink("/tmp/ovu/m/dir/f") == 0 && is_whiteout("/tmp/ovu/u/dir/f"), 11);
        CHILD(unlink("/tmp/ovu/m/dir/g") == 0 && rmdir("/tmp/ovu/m/dir") == 0 && mkdir("/tmp/ovu/m/dir", 0755) == 0, 12);
        char v[4]; CHILD(getxattr("/tmp/ovu/u/dir", "user.overlay.opaque", v, sizeof v) == 1 && v[0] == 'y' && listed("/tmp/ovu/m/dir", ""), 13);
        CHILD(getxattr("/tmp/ovu/m/dir", "user.overlay.opaque", v, sizeof v) == -1 && errno == EOPNOTSUPP, 14);
        CHILD(umount("/tmp/ovu/m") == 0 && umount("/tmp/ovu") == 0, 15);
        _exit(0);
    }
    CHECK(wait_child(pid) == 0);
    rmdir("/tmp/ovu"); rmdir("/tmp/ovu-home");
    puts("[64] OVL PASS: unprivileged (EPERM without a user namespace; tmpfs + overlay with userxattr inside one: whiteouts, user.overlay.opaque, private names hidden)"); fflush(stdout);
}

/* rootless containers: the root of a user namespace holds its capabilities over files whose owner and group are mapped
 * into it (Linux capable_wrt_inode_uidgid): DAC override, chown between its ids, chmod; never over the host's files */
static void userns_caps(void) {
    CHECK(mkdir(P("ur"), 0755) == 0 && chown(P("ur"), 1000, 1000) == 0);
    CHECK(mkdir(P("ur/sub"), 0700) == 0 && chown(P("ur/sub"), 100005, 100005) == 0);
    CHECK(wr(P("ur/sub/f"), "x") == 0 && chown(P("ur/sub/f"), 100005, 100005) == 0 && chmod(P("ur/sub/f"), 0600) == 0);
    CHECK(mkdir(P("ur/host"), 0700) == 0);
    int go[2], ready[2]; CHECK(pipe(go) == 0 && pipe(ready) == 0);
    pid_t c = fork();
    if (!c) {
        char b; CHILD(unshare(CLONE_NEWUSER) == 0, 2);
        CHILD(write(ready[1], "u", 1) == 1 && read(go[0], &b, 1) == 1, 3);
        CHILD(setresgid(0, 0, 0) == 0 && setresuid(0, 0, 0) == 0, 4);
        CHILD(is(P("ur/sub/f"), "x"), 5);                                   /* read a 0600 file of its uid 6 (kernel 100005) */
        CHILD(wr(P("ur/sub/g"), "y") == 0, 6);                              /* create in a 0700 directory of uid 5 */
        CHILD(chown(P("ur/sub/g"), 7, 7) == 0 && chown(P("ur/sub/f"), 0, 0) == 0 && chown(P("ur/sub/f"), 6, 6) == 0, 7);   /* inside 6 = 100005 */
        CHILD(chmod(P("ur/sub/f"), 0640) == 0, 8);                          /* CAP_FOWNER over uid 5's file */
        CHILD(opendir(P("ur/host")) == NULL && errno == EACCES, 9);         /* the host's root: not mapped */
        CHILD(chown(P("ur/host"), 0, 0) == -1 && errno == EPERM && chmod(P("ur/host"), 0777) == -1 && errno == EPERM, 10);
        CHILD(chown(P("ur/sub/g"), 70000, 0) == -1 && errno == EINVAL, 11); /* an id outside its maps */
        _exit(0);
    }
    char b, path[64]; CHECK(read(ready[0], &b, 1) == 1);
    snprintf(path, sizeof path, "/proc/%d/uid_map", (int)c); CHECK(wr(path, "0 1000 1\n1 100000 65536\n") == 0);
    snprintf(path, sizeof path, "/proc/%d/gid_map", (int)c); CHECK(wr(path, "0 1000 1\n1 100000 65536\n") == 0);
    CHECK(write(go[1], "g", 1) == 1);
    CHECK(wait_child(c) == 0);
    struct stat st; CHECK(stat(P("ur/sub/g"), &st) == 0 && st.st_uid == 100006 && st.st_gid == 100006);   /* inside 7 */
    CHECK(stat(P("ur/sub/f"), &st) == 0 && st.st_uid == 100005 && (st.st_mode & 0777) == 0640);
    close(go[0]); close(go[1]); close(ready[0]); close(ready[1]);
    unlink(P("ur/sub/f")); unlink(P("ur/sub/g")); rmdir(P("ur/sub")); rmdir(P("ur/host")); rmdir(P("ur"));
    puts("[64] OVL PASS: user-namespace root over its mapped ids (DAC override, chown, chmod) and not over the host's"); fflush(stdout);
}

/* 0. the ext4 root's own xattrs (in the inode body and one more block): what overlayfs and container image layers rely on */
static void ext4_xattrs(void) {
    char f[600], v[300]; snprintf(f, sizeof f, "%s/xattr-file", B); REQUIRE(wr(f, "x") == 0);
    CHECK(setxattr(f, "user.a", "alpha", 5, 0) == 0 && getxattr(f, "user.a", v, sizeof v) == 5 && !memcmp(v, "alpha", 5));
    CHECK(setxattr(f, "user.a", "beta", 4, XATTR_CREATE) == -1 && errno == EEXIST && setxattr(f, "user.zz", "1", 1, XATTR_REPLACE) == -1 && errno == ENODATA);
    CHECK(setxattr(f, "trusted.overlay.opaque", "y", 1, 0) == 0 && setxattr(f, "user.a", "gamma!", 6, XATTR_REPLACE) == 0 && getxattr(f, "user.a", v, sizeof v) == 6);
    char list[256]; ssize_t n = listxattr(f, list, sizeof list);
    CHECK(n == (ssize_t)(sizeof("user.a") + sizeof("trusted.overlay.opaque")) && getxattr(f, "user.a", v, 2) == -1 && errno == ERANGE);
    memset(v, 'v', 200); CHECK(setxattr(f, "user.big", v, 200, 0) == 0 && getxattr(f, "user.big", v, sizeof v) == 200 && v[199] == 'v');   /* beyond the inode body */
    static char huge[5000]; CHECK(setxattr(f, "user.huge", huge, sizeof huge, 0) == -1 && errno == ENOSPC);   /* beyond the block */
    CHECK(setxattr(f, "system.posix_acl_access", v, 4, 0) == -1 && errno == EINVAL);   /* not an ACL */
    CHECK(removexattr(f, "trusted.overlay.opaque") == 0 && removexattr(f, "user.a") == 0 && removexattr(f, "user.big") == 0 && listxattr(f, list, sizeof list) == 0);
    CHECK(removexattr(f, "user.a") == -1 && errno == ENODATA && unlink(f) == 0);
    /* left on the disk for tests/ext4_linux_validator.py (e2fsck, debugfs ea_list): a file and a directory with xattrs */
    unlink("/xattr-keep"); rmdir("/xattr-keep-dir");
    CHECK(wr("/xattr-keep", "kept") == 0 && setxattr("/xattr-keep", "user.keep", "kept-value", 10, 0) == 0 && setxattr("/xattr-keep", "security.selinux", "x", 1, 0) == 0);
    CHECK(mkdir("/xattr-keep-dir", 0755) == 0 && setxattr("/xattr-keep-dir", "trusted.overlay.opaque", "y", 1, 0) == 0);
    puts("[64] OVL PASS: ext4 root xattrs (user./trusted., CREATE/REPLACE, list, ERANGE, inode body and block, ENOSPC beyond them, EINVAL for a broken ACL)"); fflush(stdout);
}
/* 11. container runtime plumbing: crun/runc re-execute themselves from a sealed memfd copy (fexecve), then check through
 * /proc/self/exe that they run from it (F_GET_SEALS); conmon is a child subreaper. */
#include <sys/sendfile.h>
static int memfd_child(void) {
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC); char link[256] = {0};
    if (fd < 0) { printf("[64] OVL memfd child: open /proc/self/exe errno %d\n", errno); return 3; }
    int seals = fcntl(fd, F_GET_SEALS);
    ssize_t n = readlink("/proc/self/exe", link, sizeof(link) - 1);
    printf("[64] OVL memfd child: seals=%d exe=%s env=%s\n", seals, n > 0 ? link : "?", getenv("_LIBCONTAINER_CLONED_BINARY") ? "set" : "unset"); fflush(stdout);
    return seals == (F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) && n > 0 && !strncmp(link, "/memfd:runc_cloned:", 19) ? 0 : 4;
}
/* an AppImage runtime's keep-alive: a thread writes into a pipe until the reading process is gone (EPIPE), then
 * SIGTERMs its own process; Linux gives the signal to the leader, whose blocked read (the FUSE loop) returns EINTR */
static volatile sig_atomic_t term_seen; static int ka_pipe[2];
static void term_handler(int s) { (void)s; term_seen = 1; }
static void* keepalive(void* arg) {
    (void)arg; char c[32]; memset(c, 'x', sizeof c);
    for (;;) if (write(ka_pipe[1], c, sizeof c) == -1) { kill(getpid(), SIGTERM); break; }
    return NULL;
}
static void runtime_plumbing(void) {
    int fd = memfd_create("runc_cloned:/proc/self/exe", MFD_CLOEXEC | MFD_ALLOW_SEALING | 0x10 /* MFD_EXEC */);
    if (fd < 0) fd = memfd_create("runc_cloned:/proc/self/exe", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0);
    int bin = open("/proc/self/exe", O_RDONLY | O_CLOEXEC); struct stat st; CHECK(bin >= 0 && fstat(bin, &st) == 0 && st.st_size > 0);
    off_t sent = 0;
    while (fd >= 0 && bin >= 0 && sent < st.st_size) {
        ssize_t n = sendfile(fd, bin, NULL, (size_t)(st.st_size - sent));
        if (n <= 0) { printf("[64] OVL sendfile into a memfd: %zd errno %d\n", n, errno); break; }
        sent += n;
    }
    CHECK(sent == st.st_size);
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) == 0);
    CHECK(fcntl(fd, F_GET_SEALS) == (F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE));
    pid_t pid = fork();
    if (!pid) {
        setenv("_LIBCONTAINER_CLONED_BINARY", "1", 1);
        char* args[] = {"overlay64", "memfd-child", NULL}; extern char** environ;
        fexecve(fd, args, environ);
        printf("[64] OVL fexecve of a memfd: errno %d\n", errno); fflush(stdout); _exit(5);
    }
    CHECK(wait_child(pid) == 0);
    if (bin >= 0) close(bin);
    if (fd >= 0) close(fd);
    /* PR_SET_CHILD_SUBREAPER: an orphaned grandchild is reparented to us, not to init */
    CHECK(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    int on = 0; CHECK(prctl(PR_GET_CHILD_SUBREAPER, &on) == 0 && on == 1);
    pid_t middle = fork();
    if (!middle) { pid_t grandchild = fork(); if (!grandchild) { usleep(200000); _exit(7); } _exit(0); }
    CHECK(wait_child(middle) == 0);
    int status; pid_t got = wait(&status);
    CHECK(got > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 7);   /* the grandchild came to us */
    CHECK(prctl(PR_SET_CHILD_SUBREAPER, 0) == 0);
    /* whiteouts need no capability (Linux 5.8): uid 1000 makes c 0 0, not c 1 3 */
    mkdir(P("wh"), 0777); chmod(P("wh"), 0777);
    pid_t w = fork();
    if (!w) {
        CHILD(setgid(1000) == 0 && setuid(1000) == 0, 2);
        CHILD(mknod(P("wh/w"), S_IFCHR | 0600, makedev(0, 0)) == 0 && is_whiteout(P("wh/w")) && unlink(P("wh/w")) == 0, 3);
        CHILD(mknod(P("wh/null"), S_IFCHR | 0600, makedev(1, 3)) == -1 && errno == EPERM, 4);
        _exit(0);
    }
    CHECK(wait_child(w) == 0 && rmdir(P("wh")) == 0);
    /* openat2: RESOLVE_IN_ROOT keeps absolute paths, ".." and absolute symlinks inside dirfd; RESOLVE_BENEATH refuses escapes */
    mkdirs(P("oroot/etc"), 0755); CHECK(wr(P("oroot/etc/f"), "inside") == 0 && symlink("/etc/f", P("oroot/link")) == 0);
    int rootfd = open(P("oroot"), O_PATH | O_DIRECTORY | O_CLOEXEC); CHECK(rootfd >= 0);
    struct { uint64_t flags, mode, resolve; } how = {O_RDONLY | O_CLOEXEC, 0, 0x10};
    char text[32] = {0}; int o2 = (int)syscall(437, rootfd, "/etc/f", &how, sizeof how);
    CHECK(o2 >= 0 && read(o2, text, sizeof text - 1) == 6 && !strcmp(text, "inside")); if (o2 >= 0) close(o2);
    memset(text, 0, sizeof text); o2 = (int)syscall(437, rootfd, "link", &how, sizeof how);
    CHECK(o2 >= 0 && read(o2, text, sizeof text - 1) == 6); if (o2 >= 0) close(o2);
    memset(text, 0, sizeof text); o2 = (int)syscall(437, rootfd, "../../../../etc/f", &how, sizeof how);
    CHECK(o2 >= 0 && read(o2, text, sizeof text - 1) == 6 && !strcmp(text, "inside")); if (o2 >= 0) close(o2);
    how.resolve = 0x08; CHECK(syscall(437, rootfd, "/etc/f", &how, sizeof how) == -1 && errno == EXDEV);
    o2 = (int)syscall(437, rootfd, "../oroot/etc/f", &how, sizeof how); CHECK(o2 >= 0 || errno == EXDEV); if (o2 >= 0) close(o2);
    CHECK(syscall(437, rootfd, "../l1", &how, sizeof how) == -1 && errno == EXDEV);
    how.resolve = 0x80; CHECK(syscall(437, rootfd, "etc/f", &how, sizeof how) == -1 && errno == EINVAL);
    how.resolve = 0; how.mode = 0644; CHECK(syscall(437, rootfd, "etc/f", &how, sizeof how) == -1 && errno == EINVAL);
    how.mode = 0; CHECK(syscall(437, rootfd, "etc/f", &how, 8) == -1 && errno == EINVAL);
    struct { uint64_t flags, mode, resolve, extra; } big = {O_RDONLY, 0, 0, 1}; CHECK(syscall(437, rootfd, "etc/f", &big, sizeof big) == -1 && errno == E2BIG);
    big.extra = 0; o2 = (int)syscall(437, rootfd, "etc/f", &big, sizeof big); CHECK(o2 >= 0); if (o2 >= 0) close(o2);
    close(rootfd);
    /* O_PATH reaches any inode: a device node, a FIFO, a symlink itself (O_NOFOLLOW) - crun fixes up its /dev so */
    CHECK(mknod(P("node"), S_IFCHR | 0666, makedev(1, 3)) == 0 && mkfifo(P("fifo2"), 0600) == 0 && symlink("node", P("lnk2")) == 0);
    struct stat ps; int pf = open(P("node"), O_PATH | O_CLOEXEC); CHECK(pf >= 0 && fstat(pf, &ps) == 0 && S_ISCHR(ps.st_mode) && read(pf, &ps, 1) == -1 && errno == EBADF); if (pf >= 0) close(pf);
    pf = open(P("fifo2"), O_PATH | O_CLOEXEC); CHECK(pf >= 0 && fstat(pf, &ps) == 0 && S_ISFIFO(ps.st_mode)); if (pf >= 0) close(pf);
    pf = open(P("lnk2"), O_PATH | O_NOFOLLOW | O_CLOEXEC); CHECK(pf >= 0 && fstat(pf, &ps) == 0 && S_ISLNK(ps.st_mode)); if (pf >= 0) close(pf);
    CHECK(unlink(P("node")) == 0 && unlink(P("fifo2")) == 0 && unlink(P("lnk2")) == 0);
    /* the init of a new pid namespace starts its own session (crun's container init calls setsid); a proc it mounts
     * shows its namespace: /proc/self = 1, /proc/1 = itself, only its tasks listed, the host's pids absent */
    mkdir(P("pproc"), 0755);
    pid_t outer = getpid();
    pid_t sp = fork();
    if (!sp) {
        if (setsid() < 0) _exit(2);   /* like conmon: a session leader, whose children then make a pid namespace */
        pid_t mine = getpid();        /* a host pid above 2 (pids grow), invisible in the new namespace */
        if (unshare(CLONE_NEWPID)) _exit(3);
        pid_t init = fork();
        if (!init) {
            pid_t s = setsid(); printf("[64] OVL pidns init setsid=%d errno=%d getpid=%d\n", s, errno, getpid()); fflush(stdout);
            if (s != 1) _exit(4);
            CHILD(unshare(CLONE_NEWNS) == 0 && mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0, 10);
            CHILD(mount("proc", P("pproc"), "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0, 11);
            pid_t helper = fork(); if (!helper) { pause(); _exit(0); }   /* pid 2 */
            char link[32] = {0}, path[96]; struct stat ls;
            CHILD(readlink(P("pproc/self"), link, sizeof link - 1) == 1 && !strcmp(link, "1"), 12);
            memset(link, 0, sizeof link); CHILD(readlink(P("pproc/thread-self"), link, sizeof link - 1) > 0 && !strcmp(link, "1/task/1"), 13);
            snprintf(path, sizeof path, "%s/%d", P("pproc"), (int)helper); CHILD(helper == 2 && stat(path, &ls) == 0, 14);
            printf("[64] OVL pidns host pids outer=%d parent=%d\n", (int)outer, (int)mine); fflush(stdout);
            snprintf(path, sizeof path, "%s/%d", P("pproc"), (int)mine); CHILD(mine <= 2 || (stat(path, &ls) == -1 && errno == ENOENT), 15);   /* the host's */
            FILE* f = fopen(P("pproc/1/stat"), "r"); int first = 0; CHILD(f && fscanf(f, "%d", &first) == 1 && first == 1, 16); fclose(f);
            DIR* d = opendir(P("pproc")); struct dirent* e; int numbers = 0, seen = 0; CHILD(d, 17);
            while ((e = readdir(d))) if (e->d_name[0] >= '0' && e->d_name[0] <= '9') { numbers++; seen |= !strcmp(e->d_name, "1") | !strcmp(e->d_name, "2") << 1; }
            closedir(d);
            printf("[64] OVL pidns proc entries=%d seen=%d\n", numbers, seen); fflush(stdout);
            CHILD(numbers == 2 && seen == 3, 18);
            CHILD(opendir(P("pproc/1/task")) != NULL, 19);
            snprintf(path, sizeof path, "%s/1/task/1", P("pproc")); CHILD(stat(path, &ls) == 0, 20);
            memset(link, 0, sizeof link); CHILD(readlink("/proc/self", link, sizeof link - 1) > 0 && strcmp(link, "1"), 21);   /* the host's proc: global ids */
            kill(helper, SIGKILL); waitpid(helper, NULL, 0);
            CHILD(umount(P("pproc")) == 0, 22);
            _exit(0);
        }
        int st; if (waitpid(init, &st, 0) != init) _exit(5);
        _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 6);
    }
    CHECK(wait_child(sp) == 0); rmdir(P("pproc"));
    /* a network namespace has its own loopback (net3b: its own lo, down until brought up, as on Linux): it reaches its
     * own loopback services, never the host's */
    int lst = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); struct sockaddr_in la = {.sin_family = AF_INET, .sin_port = htons(5557), .sin_addr.s_addr = htonl(0x7F000001)};
    CHECK(lst >= 0 && bind(lst, (struct sockaddr*)&la, sizeof la) == 0 && listen(lst, 4) == 0);
    pid_t nn = fork();
    if (!nn) {
        if (unshare(CLONE_NEWNET)) _exit(2);
        int c = socket(AF_INET, SOCK_STREAM, 0); if (c < 0) _exit(3);
        struct ifreq up; memset(&up, 0, sizeof up); strcpy(up.ifr_name, "lo"); up.ifr_flags = IFF_UP;
        if (ioctl(c, SIOCSIFFLAGS, &up)) _exit(7);
        if (connect(c, (struct sockaddr*)&la, sizeof la) != -1 || errno != ECONNREFUSED) _exit(4);   /* the host's 127.0.0.1:5557 */
        int own = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in oa = la; oa.sin_port = htons(5558);
        if (own < 0 || bind(own, (struct sockaddr*)&oa, sizeof oa) || listen(own, 2)) _exit(5);
        int c2 = socket(AF_INET, SOCK_STREAM, 0); if (connect(c2, (struct sockaddr*)&oa, sizeof oa)) _exit(6);   /* its own service */
        _exit(0);
    }
    CHECK(wait_child(nn) == 0);
    int hc = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); struct sockaddr_in oa = la; oa.sin_port = htons(5558);
    CHECK(hc >= 0 && connect(hc, (struct sockaddr*)&la, sizeof la) == 0); if (hc >= 0) close(hc);   /* the host reaches its own */
    close(lst);
    /* clone(2) ignores CLONE_DETACHED (musl's pthread_create sets it: threaded programs in Alpine images), clone3 refuses it */
    long dk = syscall(SYS_clone, 0x00400000L | SIGCHLD, 0L, 0L, 0L, 0L);
    if (dk == 0) _exit(0);
    CHECK(dk > 0 && wait_child((pid_t)dk) == 0);
    struct { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls; } c3 = {.flags = 0x00400000ULL, .exit_signal = SIGCHLD};
    CHECK(syscall(435, &c3, sizeof c3) == -1 && errno == EINVAL);
    pid_t ka = fork();
    if (!ka) {
        int idle[2]; if (pipe(idle) || pipe(ka_pipe)) _exit(2);   /* idle: never written (stands for /dev/fuse) */
        pid_t reader = fork();
        if (!reader) { close(ka_pipe[1]); char b; if (read(ka_pipe[0], &b, 1) != 1) _exit(1); usleep(200000); _exit(0); }
        close(ka_pipe[0]);
        signal(SIGPIPE, SIG_IGN);
        struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = term_handler; sigaction(SIGTERM, &sa, NULL);   /* no SA_RESTART */
        pthread_t th; if (pthread_create(&th, NULL, keepalive, NULL)) _exit(3);
        char b; ssize_t n = read(idle[0], &b, 1);
        int saved = errno; waitpid(reader, NULL, 0);   /* reaped here: no orphan for the tests below */
        printf("[64] OVL keep-alive: read=%zd errno=%d term=%d\n", n, saved, (int)term_seen); fflush(stdout);
        _exit(n == -1 && saved == EINTR && term_seen ? 0 : 4);
    }
    CHECK(wait_child(ka) == 0);
    /* clone(CLONE_PARENT) (runc's nsexec stages): the new process is a child of the caller's parent - here, of us */
    pid_t mid = fork();
    if (!mid) { long c = syscall(SYS_clone, 0x8000L | SIGCHLD, 0L, 0L, 0L, 0L); if (c == 0) { usleep(100000); _exit(9); } _exit(c > 0 ? 0 : 3); }
    CHECK(wait_child(mid) == 0);
    { int st2; pid_t sibling = wait(&st2); CHECK(sibling > 0 && WIFEXITED(st2) && WEXITSTATUS(st2) == 9); }
    /* binds of /proc/self/exe are refused, so runtimes take the memfd path above */
    mkdir(P("exe-target"), 0755); CHECK(wr(P("exe-file"), "") == 0);
    CHECK(mount("/proc/self/exe", P("exe-file"), NULL, MS_BIND, NULL) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_open_tree, AT_FDCWD, "/proc/self/exe", 1 /* OPEN_TREE_CLONE */ | O_CLOEXEC) == -1 && errno == EINVAL);
    CHECK(unlink(P("exe-file")) == 0 && rmdir(P("exe-target")) == 0);
    puts("[64] OVL PASS: runtime plumbing (fexecve of a sealed memfd, /proc/self/exe reopens it, child subreaper, unprivileged whiteouts, openat2 IN_ROOT/BENEATH, no /proc/self/exe binds)"); fflush(stdout);
}
int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "inside")) return inside();
    if (argc > 1 && !strcmp(argv[1], "memfd-child")) return memfd_child();
    struct statfs root; REQUIRE(statfs("/", &root) == 0);
    bool ext4 = root.f_type == 0xEF53;
    mkdir("/tmp", 0777);
    if (ext4) { strcpy(B, "/tmp/ovt"); rm_rf(B); REQUIRE(mkdir(B, 0755) == 0); }
    else { strcpy(B, "/tmp/ov"); mkdir(B, 0755); REQUIRE(mount("tmpfs", B, "tmpfs", 0, NULL) == 0); }
    xattrs = setxattr(B, "user.probe", "1", 1, 0) == 0 && removexattr(B, "user.probe") == 0;
    printf("[64] OVL layers on %s (%s, xattrs %s)\n", B, ext4 ? "the ext4 root" : "tmpfs", xattrs ? "yes" : "no"); fflush(stdout);
    if (ext4) { CHECK(xattrs); if (xattrs) ext4_xattrs(); }
    merged(); copy_up(); removal(); creation(); renames(); links_and_xattrs();
    rules(); mount_api(); bind_names(ext4); container(); unprivileged(); userns_caps(); runtime_plumbing();
    if (ext4) CHECK(rm_rf(B) == 0); else CHECK(umount(B) == 0);
    if (failures) { printf("[64] OVL FAILED: %d checks\n", failures); return 1; }
    puts("[64] OVL ALL PASSED: overlayfs merged view, copy-up, whiteouts, rename, links, xattrs, rules, mount API, container root, user namespaces");
    return 0;
}
