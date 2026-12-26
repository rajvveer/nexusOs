/* Mount namespaces, tmpfs, virtual mounts, pivot_root, UTS namespaces (tests/test_x64_mntns.py, kernel campaign
 * /nexus/test-mntns as root): tmpfs semantics and limits, xattrs, CLONE_NEWNS isolation and setns, proc/sysfs/cgroup2/
 * devpts and /dev node binds inside a namespace, pivot_root + umount of the old root (runc's and bwrap's sequences),
 * exec inside the new root, UTS namespaces, unprivileged user-namespace mounts (nodev, MNT_LOCKED, proc ownership),
 * propagation flags, mounts over /proc, /sys and /etc/resolv.conf, Android's container sequence (android_user.c, then
 * its init, apexd, vold and zygote), hostile arguments. */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <poll.h>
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
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>
#ifndef SYS_openat2
#define SYS_openat2 437
#endif

static int failures;
#define CHECK(c) do { if (!(c)) { printf("[64] MNTNS FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); failures++; } } while (0)
#define REQUIRE(c) do { if (!(c)) { printf("[64] MNTNS FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); exit(1); } } while (0)
#define CHILD(c, code) do { if (!(c)) { printf("[64] MNTNS child check line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); _exit(code); } } while (0)

static int wr(const char* path, const char* text) { int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); if (fd < 0) return -errno; ssize_t n = write(fd, text, strlen(text)); int e = n < 0 ? -errno : 0; close(fd); return e; }
static int rd(const char* path, char* b, size_t size) { int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return -errno; ssize_t t = 0, n; while ((n = read(fd, b + t, size - 1 - (size_t)t)) > 0) t += n; close(fd); b[t] = 0; return (int)t; }
static bool contains(const char* path, const char* text) { static char b[16384]; return rd(path, b, sizeof b) >= 0 && strstr(b, text); }
static int wait_child(pid_t pid) { int status; if (waitpid(pid, &status, 0) != pid) return -1; return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status); }
static int pivot(const char* a, const char* b) { return (int)syscall(SYS_pivot_root, a, b); }
static int renameat2_(int a, const char* x, int b, const char* y, unsigned f) { return (int)syscall(SYS_renameat2, a, x, b, y, f); }

/* 1. tmpfs */
static void tmpfs(void) {
    mkdir("/tmp/t", 0755);
    CHECK(mount("none", "/tmp/t", "tmpfs", 0, "size=bogus") == -1 && errno == EINVAL);
    CHECK(mount("none", "/tmp/t", "tmpfs", 0, "nosuchoption=1") == -1 && errno == EINVAL);
    CHECK(mount("none", "/tmp/t", "nosuchfs", 0, NULL) == -1 && errno == ENODEV);
    REQUIRE(mount("tmpfs", "/tmp/t", "tmpfs", MS_NOSUID, "size=1m,nr_inodes=64,mode=0750") == 0);
    struct statfs s; CHECK(statfs("/tmp/t", &s) == 0 && s.f_type == 0x01021994 && s.f_blocks == 256 && s.f_files == 64);
    struct stat st; CHECK(stat("/tmp/t", &st) == 0 && (st.st_mode & 07777) == 0750 && st.st_uid == 0);
    CHECK(contains("/proc/self/mounts", "tmpfs /tmp/t tmpfs rw,nosuid,relatime,size=1024k,nr_inodes=64,mode=750"));
    /* files, directories, links, nodes */
    CHECK(wr("/tmp/t/a", "hello tmpfs") == 0);
    char b[256]; CHECK(rd("/tmp/t/a", b, sizeof b) == 11 && !strcmp(b, "hello tmpfs"));
    CHECK(mkdir("/tmp/t/d", 0700) == 0 && mkdir("/tmp/t/d", 0700) == -1 && errno == EEXIST);
    CHECK(symlink("../a", "/tmp/t/d/l") == 0 && rd("/tmp/t/d/l", b, sizeof b) == 11);
    CHECK(readlink("/tmp/t/d/l", b, sizeof b) == 4 && !memcmp(b, "../a", 4));
    CHECK(link("/tmp/t/a", "/tmp/t/hard") == 0 && stat("/tmp/t/a", &st) == 0 && st.st_nlink == 2);
    CHECK(mkfifo("/tmp/t/fifo", 0600) == 0 && stat("/tmp/t/fifo", &st) == 0 && S_ISFIFO(st.st_mode));
    CHECK(mknod("/tmp/t/null", S_IFCHR | 0666, makedev(1, 3)) == 0);
    int fd = open("/tmp/t/null", O_RDWR); CHECK(fd >= 0 && write(fd, "x", 1) == 1 && read(fd, b, 4) == 0); if (fd >= 0) close(fd);
    CHECK(mknod("/tmp/t/zero", S_IFCHR | 0666, makedev(1, 5)) == 0);
    fd = open("/tmp/t/zero", O_RDONLY); CHECK(fd >= 0 && read(fd, b, 8) == 8 && b[0] == 0 && b[7] == 0); if (fd >= 0) close(fd);
    CHECK(stat("/tmp/t/d", &st) == 0 && st.st_nlink == 2 && stat("/tmp/t", &st) == 0 && st.st_nlink == 3);
    /* data: sparse files, truncation, shared mappings, unlinked-while-open */
    fd = open("/tmp/t/big", O_RDWR | O_CREAT, 0600); REQUIRE(fd >= 0);
    CHECK(pwrite(fd, "end", 3, 200000) == 3 && fstat(fd, &st) == 0 && st.st_size == 200003);
    CHECK(pread(fd, b, 4, 100000) == 4 && b[0] == 0 && b[3] == 0);
    CHECK(ftruncate(fd, 5000) == 0 && fstat(fd, &st) == 0 && st.st_size == 5000);
    char* map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    if (map != MAP_FAILED) { strcpy(map + 100, "mapped"); munmap(map, 8192); CHECK(pread(fd, b, 6, 100) == 6 && !memcmp(b, "mapped", 6)); }
    CHECK(unlink("/tmp/t/big") == 0 && pwrite(fd, "still", 5, 0) == 5 && pread(fd, b, 5, 0) == 5 && !memcmp(b, "still", 5));
    close(fd);
    /* rename: noreplace, exchange, whiteout, directories */
    CHECK(wr("/tmp/t/x", "X") == 0 && wr("/tmp/t/y", "Y") == 0);
    CHECK(renameat2_(AT_FDCWD, "/tmp/t/x", AT_FDCWD, "/tmp/t/y", 1) == -1 && errno == EEXIST);
    CHECK(renameat2_(AT_FDCWD, "/tmp/t/x", AT_FDCWD, "/tmp/t/y", 2) == 0 && rd("/tmp/t/x", b, sizeof b) == 1 && b[0] == 'Y');
    CHECK(renameat2_(AT_FDCWD, "/tmp/t/x", AT_FDCWD, "/tmp/t/w", 4) == 0 && stat("/tmp/t/x", &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == 0);
    CHECK(rename("/tmp/t/d", "/tmp/t/d/sub") == -1 && errno == EINVAL);
    CHECK(mkdir("/tmp/t/e", 0700) == 0 && wr("/tmp/t/e/f", "f") == 0 && rename("/tmp/t/d", "/tmp/t/e") == -1 && errno == ENOTEMPTY);
    CHECK(rename("/tmp/t/a", "/tmp/t/d") == -1 && errno == EISDIR);
    CHECK(rmdir("/tmp/t/e") == -1 && errno == ENOTEMPTY);
    /* xattrs */
    CHECK(setxattr("/tmp/t/a", "user.k", "v1", 2, 0) == 0 && getxattr("/tmp/t/a", "user.k", b, sizeof b) == 2 && !memcmp(b, "v1", 2));
    CHECK(setxattr("/tmp/t/a", "user.k", "v1", 2, XATTR_CREATE) == -1 && errno == EEXIST);
    CHECK(setxattr("/tmp/t/a", "user.none", "v", 1, XATTR_REPLACE) == -1 && errno == ENODATA);
    CHECK(setxattr("/tmp/t/a", "trusted.overlay.opaque", "y", 1, 0) == 0 && getxattr("/tmp/t/a", "trusted.overlay.opaque", b, 1) == 1);
    CHECK(getxattr("/tmp/t/a", "user.k", b, 1) == -1 && errno == ERANGE);
    CHECK(listxattr("/tmp/t/a", b, sizeof b) == (ssize_t)(strlen("user.k") + 1 + strlen("trusted.overlay.opaque") + 1));
    CHECK(removexattr("/tmp/t/a", "user.k") == 0 && getxattr("/tmp/t/a", "user.k", b, sizeof b) == -1 && errno == ENODATA);
    CHECK(setxattr("/tmp/t/a", "system.posix_acl_access", "x", 1, 0) == -1 && errno == EOPNOTSUPP);
    CHECK(setxattr("/tmp/t/fifo", "user.k", "v", 1, 0) == -1 && errno == EPERM);
    char big[70000]; memset(big, 'v', sizeof big);
    CHECK(setxattr("/tmp/t/a", "user.big", big, sizeof big, 0) == -1 && errno == E2BIG);
    /* limits: size=1m, nr_inodes=64 */
    fd = open("/tmp/t/fill", O_WRONLY | O_CREAT, 0600); REQUIRE(fd >= 0);
    static char chunk[65536]; memset(chunk, 1, sizeof chunk); ssize_t total = 0, n;
    while ((n = write(fd, chunk, sizeof chunk)) > 0) total += n;
    CHECK(n == -1 && errno == ENOSPC && total >= 900000 && total <= 1048576);
    close(fd); CHECK(unlink("/tmp/t/fill") == 0);
    CHECK(statfs("/tmp/t", &s) == 0 && s.f_bfree > 200);   /* the space came back */
    int made = 0; for (int i = 0; i < 100; i++) { char p[64]; snprintf(p, sizeof p, "/tmp/t/n%d", i); int f = open(p, O_CREAT | O_WRONLY, 0600); if (f < 0) { CHECK(errno == ENOSPC); break; } close(f); made++; }
    CHECK(made > 40 && made < 64);
    for (int i = 0; i < made; i++) { char p[64]; snprintf(p, sizeof p, "/tmp/t/n%d", i); unlink(p); }
    CHECK(mount(NULL, "/tmp/t", NULL, MS_REMOUNT, "size=2m") == 0 && statfs("/tmp/t", &s) == 0 && s.f_blocks == 512);
    CHECK(mount(NULL, "/tmp/t", NULL, MS_REMOUNT, "mode=0777") == -1 && errno == EINVAL);
    /* unmount: busy, then detach */
    fd = open("/tmp/t/a", O_RDONLY);
    CHECK(umount("/tmp/t") == -1 && errno == EBUSY);
    CHECK(umount2("/tmp/t", MNT_DETACH) == 0 && access("/tmp/t/a", F_OK) == -1);
    CHECK(read(fd, b, 5) == 5 && !memcmp(b, "hello", 5));   /* still readable through the open descriptor */
    close(fd);
    rmdir("/tmp/t");
    puts("[64] MNTNS PASS: tmpfs (files, dirs, links, fifos, device nodes, sparse/truncate/mmap, rename flags, xattrs, size/nr_inodes ENOSPC, remount, busy/detach)"); fflush(stdout);
}

/* 2. CLONE_NEWNS isolation, setns, UTS */
static void namespaces(void) {
    mkdir("/tmp/ns1", 0755);
    int ready[2], go[2]; REQUIRE(pipe(ready) == 0 && pipe(go) == 0);
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {
        CHILD(unshare(CLONE_NEWNS | CLONE_NEWUTS) == 0, 2);
        CHILD(mount("tmpfs", "/tmp/ns1", "tmpfs", 0, NULL) == 0, 3);
        CHILD(wr("/tmp/ns1/inside", "1") == 0, 4);
        CHILD(sethostname("container1", 10) == 0, 5);
        struct utsname u; CHILD(uname(&u) == 0 && !strcmp(u.nodename, "container1"), 6);
        CHILD(write(ready[1], "r", 1) == 1, 7);
        char c; CHILD(read(go[0], &c, 1) == 1, 8);
        CHILD(access("/tmp/ns1/outside", F_OK) == -1, 9);   /* the parent's later file is on the root fs below our tmpfs */
        _exit(0);
    }
    char c; REQUIRE(read(ready[0], &c, 1) == 1);
    CHECK(access("/tmp/ns1/inside", F_OK) == -1 && errno == ENOENT);   /* not in our namespace */
    CHECK(!contains("/proc/self/mountinfo", " /tmp/ns1 "));
    char path[64], b[256]; snprintf(path, sizeof path, "/proc/%d/mountinfo", child);
    CHECK(contains(path, " /tmp/ns1 "));
    struct utsname u; CHECK(uname(&u) == 0 && strcmp(u.nodename, "container1"));
    char l1[64], l2[64]; snprintf(path, sizeof path, "/proc/%d/ns/mnt", child);
    ssize_t n1 = readlink("/proc/self/ns/mnt", l1, sizeof l1 - 1), n2 = readlink(path, l2, sizeof l2 - 1);
    CHECK(n1 > 0 && n2 > 0); if (n1 > 0 && n2 > 0) { l1[n1] = 0; l2[n2] = 0; CHECK(strcmp(l1, l2) && !strncmp(l1, "mnt:[", 5)); }
    snprintf(path, sizeof path, "/proc/%d/ns/uts", child);
    CHECK(readlink(path, l2, sizeof l2) > 0 && !strncmp(l2, "uts:[", 5));
    /* setns into the child's mount + UTS namespaces from a helper */
    pid_t helper = fork(); REQUIRE(helper >= 0);
    if (!helper) {
        char p[64]; snprintf(p, sizeof p, "/proc/%d/ns/mnt", child); int fd = open(p, O_RDONLY); CHILD(fd >= 0, 2);
        snprintf(p, sizeof p, "/proc/%d/ns/uts", child); int ufd = open(p, O_RDONLY); CHILD(ufd >= 0, 3);
        CHILD(setns(fd, CLONE_NEWUTS) == -1 && errno == EINVAL, 4);   /* wrong type */
        CHILD(setns(fd, CLONE_NEWNS) == 0, 5);
        CHILD(access("/tmp/ns1/inside", F_OK) == 0, 6);
        CHILD(setns(ufd, 0) == 0, 7);
        struct utsname v; CHILD(uname(&v) == 0 && !strcmp(v.nodename, "container1"), 8);
        _exit(0);
    }
    CHECK(wait_child(helper) == 0);
    CHECK(wr("/tmp/ns1/outside", "o") == 0);
    REQUIRE(write(go[1], "g", 1) == 1);
    CHECK(wait_child(child) == 0);
    unlink("/tmp/ns1/outside"); rmdir("/tmp/ns1");
    close(ready[0]); close(ready[1]); close(go[0]); close(go[1]);
    (void)b;
    puts("[64] MNTNS PASS: CLONE_NEWNS isolation both ways, /proc/PID/mountinfo per namespace, setns(CLONE_NEWNS/NEWUTS), UTS namespaces"); fflush(stdout);
}

/* 3. a container root: runc's sequence (rbind rootfs, proc/sys/cgroup2/devpts/tmpfs dev with binds, pivot_root . .,
 * umount the old root), then exec of a program inside it */
static int in_container(void) {   /* argv[1] == "inside": runs as the container's pid after exec */
    char b[4096]; int bad = 0;
    if (rd("/marker", b, sizeof b) != 9 || strcmp(b, "container")) bad |= 1;
    if (access("/oldroot", F_OK) == 0 || access("/nexus", F_OK) == 0) bad |= 2;          /* the host tree is gone */
    if (rd("/proc/self/status", b, sizeof b) <= 0 || !strstr(b, "Name:")) bad |= 4;
    if (rd("/proc/self/mountinfo", b, sizeof b) <= 0 || !strstr(b, " / / ") || strstr(b, "/oldroot") || strstr(b, " /nexus")) bad |= 8;
    if (rd("/sys/fs/cgroup/cgroup.controllers", b, sizeof b) < 0) bad |= 16;
    int fd = open("/dev/null", O_WRONLY); if (fd < 0 || write(fd, "x", 1) != 1) bad |= 32; if (fd >= 0) close(fd);
    char cwd[256]; if (!getcwd(cwd, sizeof cwd) || strcmp(cwd, "/")) bad |= 64;
    if (chdir("/..") || !getcwd(cwd, sizeof cwd) || strcmp(cwd, "/")) bad |= 128;         /* .. at the root stays */
    if (open("/proc/sys/kernel/hostname", O_WRONLY) >= 0 || errno != EROFS) bad |= 256;  /* read-only view */
    if (rd("/proc/self/cgroup", b, sizeof b) <= 0) bad |= 512;
    if (bad) printf("[64] MNTNS inside container: failures 0x%x\n", bad);
    return bad ? 10 : 0;
}
static void container_root(void) {
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {
        CHILD(unshare(CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWCGROUP) == 0, 2);
        CHILD(mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL) == 0, 3);
        CHILD(pivot(".", ".") == -1 && errno == EBUSY, 4);                           /* cwd "/" is on the current root */
        mkdir("/tmp/c", 0755);
        CHILD(mount("tmpfs", "/tmp/c", "tmpfs", 0, "mode=0755") == 0, 5);
        CHILD(mount("/tmp/c", "/tmp/c", NULL, MS_BIND | MS_REC, NULL) == 0, 6);      /* the rootfs bound onto itself */
        const char* dirs[] = {"/tmp/c/proc", "/tmp/c/sys", "/tmp/c/dev", "/tmp/c/bin", "/tmp/c/lib", "/tmp/c/lib64", "/tmp/c/etc"};
        for (unsigned i = 0; i < sizeof dirs / sizeof dirs[0]; i++) CHILD(mkdir(dirs[i], 0755) == 0, 7);
        CHILD(wr("/tmp/c/marker", "container") == 0, 8);
        CHILD(mount("proc", "/tmp/c/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0, 9);
        CHILD(mount("/proc/sys", "/tmp/c/proc/sys", NULL, MS_BIND, NULL) == 0 && mount(NULL, "/tmp/c/proc/sys", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) == 0, 10);
        /* Like bubblewrap, ensure a directory exists even after its parent or the name itself was mounted read-only. */
        int procdir = open("/tmp/c/proc", O_DIRECTORY | O_PATH | O_CLOEXEC);
        CHILD(procdir >= 0 && mkdirat(procdir, "sys", 0755) == -1 && errno == EEXIST, 31);
        CHILD(mkdirat(procdir, "sys/kernel", 0755) == -1 && errno == EEXIST, 32);
        CHILD(mkdirat(procdir, "sys/no-such-dir", 0755) == -1 && errno == EROFS && close(procdir) == 0, 33);
        CHILD(mount("sysfs", "/tmp/c/sys", "sysfs", MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0, 11);
        CHILD(mount("cgroup2", "/tmp/c/sys/fs/cgroup", "cgroup2", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0, 12);
        /* A nodev view of /dev still has directory entries. Looking up the directory is not a device open. */
        CHILD(mount("/dev", "/tmp/c/dev", NULL, MS_BIND, NULL) == 0 &&
              mount(NULL, "/tmp/c/dev", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NODEV, NULL) == 0, 34);
        CHILD(mkdir("/tmp/c/dev", 0755) == -1 && errno == EEXIST, 35);
        int devdir = open("/tmp/c/dev", O_PATH | O_DIRECTORY | O_NOFOLLOW);
        CHILD(devdir >= 0 && close(devdir) == 0, 36);
        CHILD(open("/tmp/c/dev/null", O_RDONLY) == -1 && errno == EACCES, 37);
        CHILD(umount("/tmp/c/dev") == 0, 38);
        CHILD(mount("tmpfs", "/tmp/c/dev", "tmpfs", MS_NOSUID, "mode=755,size=65536k") == 0, 13);
        CHILD(wr("/tmp/c/dev/null", "") == 0 && mount("/dev/null", "/tmp/c/dev/null", NULL, MS_BIND, NULL) == 0, 14);   /* a file bind of a device */
        CHILD(mkdir("/tmp/c/dev/pts", 0755) == 0 && mount("devpts", "/tmp/c/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC, "newinstance,ptmxmode=0666,mode=0620") == 0, 15);
        CHILD(mount("/bin", "/tmp/c/bin", NULL, MS_BIND | MS_REC | MS_RDONLY, NULL) == 0 && mount("/lib", "/tmp/c/lib", NULL, MS_BIND | MS_REC, NULL) == 0 &&
              mount("/lib64", "/tmp/c/lib64", NULL, MS_BIND | MS_REC, NULL) == 0, 16);
        CHILD(mount("/etc/fstab_none", "/tmp/c/etc", NULL, MS_BIND, NULL) == -1 && errno == ENOENT, 18);
        CHILD(chdir("/tmp/c") == 0, 19);
        CHILD(pivot("/tmp/c", "/tmp") == -1 && errno == EBUSY, 20);                   /* put_old on the root's own mount: asked first (Linux) */
        CHILD(mkdir("/tmp/c2", 0755) == 0 && mount("tmpfs", "/tmp/c2", "tmpfs", 0, NULL) == 0 && pivot("/tmp/c", "/tmp/c2") == -1 && errno == EINVAL &&
              umount("/tmp/c2") == 0 && rmdir("/tmp/c2") == 0, 20);                   /* put_old on another mount outside new_root */
        CHILD(pivot("/tmp/c/marker", "/tmp/c/marker") == -1 && errno == ENOTDIR, 21);
        CHILD(pivot("/tmp/c/etc", "/tmp/c/etc") == -1 && errno == EINVAL, 22);         /* not a mount point */
        CHILD(pivot(".", ".") == 0, 23);
        CHILD(umount2(".", MNT_DETACH) == 0, 24);
        CHILD(chdir("/") == 0, 25);
        char cwd[128]; CHILD(getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/"), 26);
        CHILD(access("/marker", F_OK) == 0 && access("/nexus", F_OK) == -1, 27);
        CHILD(sethostname("ctr", 3) == 0, 28);
        execl("/bin/mntns64", "mntns64", "inside", (char*)NULL);
        printf("[64] MNTNS exec in the container failed errno %d\n", errno); _exit(29);
    }
    int code = wait_child(child);
    if (code) printf("[64] MNTNS container child exit %d\n", code);
    CHECK(code == 0);
    CHECK(access("/tmp/c/marker", F_OK) == -1);   /* never visible here */
    rmdir("/tmp/c");
    puts("[64] MNTNS PASS: runc-style container root (rbind, proc + read-only /proc/sys, sysfs, cgroup2, tmpfs /dev + /dev/null bind, devpts, pivot_root . ., umount old root, exec inside)"); fflush(stdout);
}

/* 4. bubblewrap's sequence: tmpfs base, pivot into it, build newroot from /oldroot binds, pivot again */
static int in_root(int root, const char* path, int flags) { struct open_how how = {.flags = (unsigned)flags | O_CLOEXEC, .resolve = RESOLVE_IN_ROOT}; return (int)syscall(SYS_openat2, root, path, &how, sizeof how); }
static bool same_file(int fd, const char* path) { struct stat a, b; return fstat(fd, &a) == 0 && stat(path, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino; }
static void bwrap_sequence(void) {
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {
        CHILD(unshare(CLONE_NEWNS) == 0, 2);
        CHILD(mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL) == 0, 3);
        mkdir("/tmp/bw", 0755);
        CHILD(mount("tmpfs", "/tmp/bw", "tmpfs", MS_NODEV | MS_NOSUID, NULL) == 0, 4);
        CHILD(chdir("/tmp/bw") == 0 && mkdir("newroot", 0755) == 0 && mount("newroot", "newroot", NULL, MS_BIND | MS_REC, NULL) == 0 && mkdir("oldroot", 0755) == 0, 5);
        CHILD(pivot("/tmp/bw", "oldroot") == 0, 6);
        CHILD(chdir("/") == 0, 7);
        CHILD(access("/oldroot/nexus/test-mntns", F_OK) == 0 && access("/oldroot/bin/mntns64", X_OK) == 0, 8);
        CHILD(mkdir("/newroot/usr", 0755) == 0 && mount("/oldroot/bin", "/newroot/usr", NULL, MS_BIND | MS_REC, NULL) == 0, 9);
        CHILD(mkdir("/newroot/proc", 0755) == 0 && mount("proc", "/newroot/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0, 10);
        CHILD(mkdir("/newroot/dev", 0755) == 0 && mount("tmpfs", "/newroot/dev", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") == 0, 11);
        CHILD(wr("/newroot/dev/zero", "") == 0 && mount("/oldroot/dev/zero", "/newroot/dev/zero", NULL, MS_BIND | MS_NOSUID, NULL) == 0, 12);
        /* bubblewrap 0.12: source and target are descriptors that openat2 finds below the old and the new root */
        int old = open("/oldroot", O_PATH | O_CLOEXEC), new = open("/newroot", O_PATH | O_CLOEXEC); char from[64], to[64];
        int all = in_root(old, "/", O_PATH), etc = in_root(old, "/etc", O_PATH), up = in_root(old, "../../etc/../etc", O_PATH); CHILD(old >= 0 && new >= 0 && all >= 0 && etc >= 0 && up >= 0, 23);
        CHILD(same_file(all, "/oldroot") && same_file(etc, "/oldroot/etc") && same_file(up, "/oldroot/etc"), 24);
        CHILD(mkdirat(new, "etc", 0755) == 0 && mkdirat(new, "host", 0755) == 0, 25);
        int target = in_root(new, "/etc", O_PATH), host = in_root(new, "host", O_PATH); CHILD(target >= 0 && host >= 0 && same_file(target, "/newroot/etc"), 26);
        snprintf(from, sizeof from, "/oldroot/proc/self/fd/%d", etc); snprintf(to, sizeof to, "/oldroot/proc/self/fd/%d", target); CHILD(mount(from, to, NULL, MS_BIND | MS_REC, NULL) == 0, 27);
        snprintf(from, sizeof from, "/oldroot/proc/self/fd/%d", all); snprintf(to, sizeof to, "/oldroot/proc/self/fd/%d", host); CHILD(mount(from, to, NULL, MS_BIND | MS_REC, NULL) == 0, 28);
        CHILD(access("/newroot/etc/hosts", F_OK) == 0 && access("/newroot/host/bin/mntns64", X_OK) == 0, 29);
        CHILD(umount2("/newroot/host", MNT_DETACH) == 0 && close(old) == 0 && close(new) == 0 && close(all) == 0 && close(etc) == 0 && close(up) == 0 && close(target) == 0 && close(host) == 0, 30);
        /* bubblewrap --ro-bind-data: the temporary file goes away before the second pivot. A bind of
         * the bind must still see the original inode, even after the old name has been used again. */
        char info[32];
        CHILD(wr("/bindfile", "original") == 0 && wr("/newroot/.info", "covered") == 0 && wr("/newroot/.copy", "base") == 0, 31);
        CHILD(mount("/bindfile", "/newroot/.info", NULL, MS_BIND, NULL) == 0 &&
              mount(NULL, "/newroot/.info", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) == 0, 32);
        CHILD(unlink("/bindfile") == 0 && rd("/newroot/.info", info, sizeof info) == 8 && !strcmp(info, "original"), 33);
        CHILD(wr("/bindfile", "replacement") == 0 && mount("/newroot/.info", "/newroot/.copy", NULL, MS_BIND, NULL) == 0, 34);
        CHILD(umount2("/newroot/.info", MNT_DETACH) == 0 && rd("/newroot/.info", info, sizeof info) == 7 && !strcmp(info, "covered"), 35);
        CHILD(umount2("/oldroot", MNT_DETACH) == 0, 13);
        CHILD(access("/oldroot/nexus", F_OK) == -1, 14);
        CHILD(chdir("/newroot") == 0 && pivot(".", ".") == 0 && umount2(".", MNT_DETACH) == 0 && chdir("/") == 0, 15);
        CHILD(access("/usr/mntns64", X_OK) == 0 && access("/newroot", F_OK) == -1, 16);
        CHILD(rd("/.copy", info, sizeof info) == 8 && !strcmp(info, "original") && wr("/.copy", "bad") == -EROFS, 36);
        CHILD(umount2("/.copy", MNT_DETACH) == 0 && rd("/.copy", info, sizeof info) == 4 && !strcmp(info, "base"), 37);
        char b[64]; int fd = open("/dev/zero", O_RDONLY); CHILD(fd >= 0 && read(fd, b, 4) == 4 && !b[0], 17);
        CHILD(rd("/proc/self/stat", b, sizeof b) > 0, 18);
        /* the new root is the namespace's own: setns leads to it, and only a chroot forbids another user namespace (bwrap makes one here) */
        int ns = open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC); CHILD(ns >= 0, 19);
        pid_t jail = fork(); CHILD(jail >= 0, 20);
        if (!jail) {
            CHILD(chroot("/usr") == 0 && chdir("/") == 0 && access("/mntns64", X_OK) == 0 && unshare(CLONE_NEWUSER) == -1 && errno == EPERM, 1);
            CHILD(setns(ns, CLONE_NEWNS) == 0 && access("/usr/mntns64", X_OK) == 0 && access("dev/zero", F_OK) == 0, 2);
            CHILD(unshare(CLONE_NEWUSER) == 0, 3); _exit(0);
        }
        int jailed = wait_child(jail); if (jailed) printf("[64] MNTNS chroot child exit %d\n", jailed);
        CHILD(jailed == 0, 21);
        CHILD(unshare(CLONE_NEWUSER) == 0, 22);
        _exit(0);
    }
    int code = wait_child(child); if (code) printf("[64] MNTNS bwrap child exit %d\n", code);
    CHECK(code == 0);
    rmdir("/tmp/bw");
    puts("[64] MNTNS PASS: bubblewrap sequence (tmpfs base, pivot_root into it, binds from /oldroot, umount /oldroot, second pivot_root)"); fflush(stdout);
}

/* 5. unprivileged: user namespace + mount namespace (rootless containers) */
#define REFUSED(path, flags) (open(path, flags, 0600) == -1 && (errno == EACCES || errno == EROFS || errno == EPERM))
static bool fat_root(void) { struct statfs s; return statfs("/", &s) == 0 && s.f_type == 0x4D44; }
static void write_map(const char* file, const char* text) { int fd = open(file, O_WRONLY); if (fd >= 0) { if (write(fd, text, strlen(text)) < 0) {} close(fd); } }
#define USER_LIMIT "/proc/sys/user/max_user_namespaces"
static void unprivileged(void) {
    REQUIRE(mkdir("/tmp/up", 0777) == 0 || errno == EEXIST);
    REQUIRE(mount("tmpfs", "/tmp/up", "tmpfs", MS_RDONLY, "mode=0777") == 0);   /* a read-only mount the owner of a new namespace must not loosen */
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {
        CHILD(setgid(1000) == 0 && setuid(1000) == 0 && prctl(PR_SET_DUMPABLE, 1) == 0, 2);   /* setuid cleared it (as Linux) */
        CHILD(mount("tmpfs", "/tmp", "tmpfs", 0, NULL) == -1 && errno == EPERM, 3);
        CHILD(unshare(CLONE_NEWNS) == -1 && errno == EPERM && REFUSED(USER_LIMIT, O_WRONLY), 4);
        CHILD(pivot("/tmp", "/tmp") == -1 && errno == EPERM, 5);
        CHILD(unshare(CLONE_NEWUSER | CLONE_NEWNS) == 0, 6);
        write_map("/proc/self/setgroups", "deny"); write_map("/proc/self/uid_map", "0 1000 1"); write_map("/proc/self/gid_map", "0 1000 1");
        CHILD(getuid() == 0, 7);
        mkdir("/tmp/userns-t", 0755);
        CHILD(mount("tmpfs", "/tmp/userns-t", "tmpfs", 0, NULL) == 0, 8);              /* FS_USERNS_MOUNT */
        CHILD(contains("/proc/self/mountinfo", "/tmp/userns-t rw,nodev"), 9);           /* nodev forced */
        CHILD(mknod("/tmp/userns-t/n", S_IFCHR | 0600, makedev(1, 3)) == -1 && errno == EPERM, 10);
        CHILD(umount("/tmp/up") == -1 && errno == EINVAL, 11);                          /* MNT_LOCKED */
        CHILD(mount(NULL, "/tmp/up", NULL, MS_REMOUNT | MS_BIND, NULL) == -1 && errno == EPERM, 12);   /* cannot drop the locked ro */
        CHILD(mount("/tmp/up", "/tmp/userns-t", NULL, MS_MOVE, NULL) == -1 && errno == EINVAL, 13);
        CHILD(mount("proc", "/tmp/userns-t", "proc", 0, NULL) == -1 && errno == EPERM, 14);   /* the pid namespace is not ours */
        CHILD(mount("fuse", "/tmp/userns-t", "fuse", 0, "fd=0,rootmode=40000,user_id=0,group_id=0") == -1 && errno == EPERM, 15);   /* not FS_USERNS_MOUNT here */
        if (fat_root()) {   /* no modes on disk: the root filesystem's access rules go by path. Neither a bind nor an overlay layer changes them */
            CHILD(mkdir("/tmp/userns-t/b", 0755) == 0 && mkdir("/tmp/userns-t/o", 0755) == 0 && REFUSED("/var/lib/nexus/secret", O_RDONLY), 30);
            CHILD(mount("/var/lib", "/tmp/userns-t/b", NULL, MS_BIND | MS_REC, NULL) == 0, 31);
            CHILD(REFUSED("/tmp/userns-t/b/nexus/secret", O_RDONLY) && REFUSED("/tmp/userns-t/b/nexus/new", O_CREAT | O_WRONLY), 32);
            CHILD(umount("/tmp/userns-t/b") == 0 && mount("/etc", "/tmp/userns-t/b", NULL, MS_BIND, NULL) == 0, 33);
            int fd = open("/tmp/userns-t/b/hosts", O_RDONLY); CHILD(fd >= 0 && close(fd) == 0, 34);
            CHILD(REFUSED("/tmp/userns-t/b/hosts", O_RDWR) && REFUSED("/tmp/userns-t/b/new", O_CREAT | O_WRONLY), 35);
            CHILD(umount("/tmp/userns-t/b") == 0 && mount("overlay", "/tmp/userns-t/o", "overlay", 0, "lowerdir=/var/lib:/bin,userxattr") == 0, 36);
            CHILD(access("/tmp/userns-t/o/mntns64", R_OK) == 0 && REFUSED("/tmp/userns-t/o/nexus/secret", O_RDONLY), 37);
            CHILD(umount("/tmp/userns-t/o") == 0, 38);
            if (mount("overlay", "/tmp/userns-t/o", "overlay", 0, "lowerdir=/var/lib/nexus:/bin,userxattr") == 0)
                CHILD(REFUSED("/tmp/userns-t/o/secret", O_RDONLY) && umount("/tmp/userns-t/o") == 0, 39);
        }
        CHILD(umount("/tmp/userns-t") == 0, 16);
        /* bwrap --disable-userns: whoever rules a user namespace allows one more below it and goes there; nothing deeper is made any more */
        pid_t jail = fork(); CHILD(jail >= 0, 40);
        if (!jail) {
            char b[32]; CHILD(rd(USER_LIMIT, b, sizeof b) > 0 && !strcmp(b, "2147483647\n") && wr(USER_LIMIT, "-1") == -EINVAL && wr(USER_LIMIT, "1x") == -EINVAL, 41);
            CHILD(wr(USER_LIMIT, "1") == 0 && rd(USER_LIMIT, b, sizeof b) > 0 && !strcmp(b, "1\n"), 42);
            CHILD(unshare(CLONE_NEWUSER) == 0 && rd(USER_LIMIT, b, sizeof b) > 0 && !strcmp(b, "2147483647\n"), 43);
            CHILD(unshare(CLONE_NEWUSER) == -1 && errno == ENOSPC, 44);
            _exit(0);
        }
        CHILD(wait_child(jail) == 0, 45);
        int full = 1;   /* the one before goes with its process: there is room for one again */
        for (int i = 0; full && i < 500; i++) { if (i) usleep(10000); jail = fork(); if (!jail) _exit(unshare(CLONE_NEWUSER) != 0); full = jail < 0 || wait_child(jail); }
        CHILD(!full, 46);
        CHILD(unshare(CLONE_NEWPID) == 0, 17);
        pid_t inner = fork(); CHILD(inner >= 0, 18);
        if (!inner) {
            CHILD(getpid() == 1, 19);
            CHILD(mount("proc", "/tmp/userns-t", "proc", 0, NULL) == 0, 20);           /* own pid namespace: proc allowed */
            char b[128]; CHILD(rd("/tmp/userns-t/self/stat", b, sizeof b) > 0 && b[0] == '1', 21);
            _exit(0);
        }
        int s; CHILD(waitpid(inner, &s, 0) == inner && WIFEXITED(s) && WEXITSTATUS(s) == 0, 22);
        _exit(0);
    }
    int code = wait_child(child); if (code) printf("[64] MNTNS unprivileged child exit %d\n", code);
    CHECK(code == 0);
    for (int hidden = 0; hidden < 2; hidden++) {   /* what a container hides below /proc, a user namespace inside it must not get back with a new proc */
        child = fork(); REQUIRE(child >= 0);
        if (!child) {
            CHILD(unshare(CLONE_NEWNS) == 0 && (!hidden || mount("tmpfs", "/proc/sys", "tmpfs", MS_RDONLY, NULL) == 0), 2);
            CHILD(setgid(1000) == 0 && setuid(1000) == 0 && unshare(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID) == 0, 3);
            pid_t inner = fork(); CHILD(inner >= 0, 4);
            if (!inner) {
                int r = mount("proc", "/tmp/up", "proc", 0, NULL); CHILD(hidden ? r == -1 && errno == EPERM : r == 0, 5);
                CHILD(umount("/proc/sys") == -1 && errno == EINVAL, 6); _exit(0);
            }
            _exit(wait_child(inner));
        }
        code = wait_child(child); if (code) printf("[64] MNTNS hidden=%d child exit %d\n", hidden, code);
        CHECK(code == 0);
    }
    CHECK(umount("/tmp/up") == 0); rmdir("/tmp/userns-t"); rmdir("/tmp/up");
    puts("[64] MNTNS PASS: unprivileged (EPERM without a user namespace; tmpfs in its own, nodev forced, MNT_LOCKED umount/remount/move refused, proc only with its own pid namespace; the FAT32 root's private files stay private through binds and overlays)"); fflush(stdout);
}

/* 6. propagation flags, binds, hostile arguments */
static void binds_and_hostile(void) {
    mkdir("/tmp/h1", 0755); mkdir("/tmp/h2", 0755); wr("/tmp/hf", "file");
    /* Podman probes its overlay home relative to the parent. A self-bind changes the
     * mount, even when the inode and st_dev are exactly the same as before. */
    int parent = open("/tmp", O_PATH | O_DIRECTORY);
    struct open_how how = {.flags = O_PATH | O_NOFOLLOW | O_CLOEXEC, .resolve = RESOLVE_NO_XDEV};
    REQUIRE(parent >= 0);
    int plain = syscall(SYS_openat2, parent, "h1", &how, sizeof how);
    CHECK(plain >= 0); if (plain >= 0) close(plain);
    REQUIRE(mount("/tmp/h1", "/tmp/h1", NULL, MS_BIND, NULL) == 0);
    int bound = syscall(SYS_openat2, parent, "h1", &how, sizeof how);
    CHECK(bound == -1 && errno == EXDEV); if (bound >= 0) close(bound);
    int inside = open("/tmp/h1", O_PATH | O_DIRECTORY);
    REQUIRE(inside >= 0);
    int up = syscall(SYS_openat2, inside, "..", &how, sizeof how);
    CHECK(up == -1 && errno == EXDEV); if (up >= 0) close(up);
    close(inside); close(parent);
    REQUIRE(umount("/tmp/h1") == 0);
    CHECK(mount("tmpfs", "/tmp/h1", "tmpfs", 0, NULL) == 0 && wr("/tmp/h1/in", "in") == 0);
    CHECK(mount("/tmp/h1", "/tmp/hf", NULL, MS_BIND, NULL) == -1 && errno == ENOTDIR);
    CHECK(mount("/tmp/hf", "/tmp/h2", NULL, MS_BIND, NULL) == -1 && errno == ENOTDIR);
    CHECK(mount("/tmp/h1", "/tmp/h2", NULL, MS_BIND, NULL) == 0 && contains("/tmp/h2/in", "in"));
    CHECK(umount("/tmp/h1") == 0 && contains("/tmp/h2/in", "in"));   /* the filesystem lives on in the bind */
    CHECK(mount(NULL, "/tmp/h2", NULL, MS_SHARED | MS_PRIVATE, NULL) == -1 && errno == EINVAL);
    CHECK(mount(NULL, "/tmp/h2", NULL, MS_SHARED, NULL) == 0 && contains("/proc/self/mountinfo", " /tmp/h2 rw,relatime shared:"));
    CHECK(mount(NULL, "/tmp/h2", NULL, MS_UNBINDABLE, NULL) == 0 && mount("/tmp/h2", "/tmp/h1", NULL, MS_BIND, NULL) == -1 && errno == EINVAL);
    CHECK(mount(NULL, "/tmp/hf", NULL, MS_PRIVATE, NULL) == -1 && errno == EINVAL);   /* not a mount point */
    CHECK(umount("/tmp/hf") == -1 && errno == EINVAL);
    CHECK(umount2("/tmp/h2", 0x80) == -1 && errno == EINVAL);
    CHECK(umount("/tmp/h2") == 0);
    char longp[700]; memset(longp, 'a', sizeof longp); longp[0] = '/'; longp[699] = 0;
    CHECK(mount("tmpfs", longp, "tmpfs", 0, NULL) == -1 && errno == ENAMETOOLONG);
    CHECK(mount("tmpfs", "/tmp/hf", "tmpfs", 0, NULL) == -1 && errno == ENOTDIR);
    CHECK(mount("tmpfs", "/tmp/nonexist", "tmpfs", 0, NULL) == -1 && errno == ENOENT);
    CHECK(mount("tmpfs", "/tmp/h1", "tmpfs", 0, (const char*)1) == -1 && errno == EFAULT);
    CHECK(syscall(SYS_pivot_root, (const char*)1, "/") == -1 && errno == EFAULT);
    int file = open("/tmp/hf", O_RDONLY | O_CLOEXEC); char magic[64]; snprintf(magic, sizeof magic, "/proc/self/fd/%d", file); CHECK(file >= 0);
    int link = open(magic, O_PATH | O_NOFOLLOW | O_CLOEXEC); snprintf(magic, sizeof magic, "/proc/self/fd/%d", link); CHECK(link >= 0);
    CHECK(mount("/tmp/hf", magic, NULL, MS_BIND, NULL) == -1 && errno == ENOENT);   /* the link itself, not what it leads to */
    char leads[64]; memset(leads, 0, sizeof leads); struct stat at;
    CHECK(readlinkat(link, "", leads, sizeof leads - 1) == 7 && !strcmp(leads, "/tmp/hf") && fstat(link, &at) == 0 && S_ISLNK(at.st_mode));
    snprintf(magic, sizeof magic, "/proc/self/fd/%d", file);
    int tree = (int)syscall(428, AT_FDCWD, "/tmp/hf", 1 | O_CLOEXEC);   /* open_tree(OPEN_TREE_CLONE), move_mount: with T_SYMLINKS onto the file, without onto the link */
    CHECK(tree >= 0 && syscall(429, tree, "", AT_FDCWD, magic, 4) == -1 && errno == ENOENT);
    CHECK(syscall(429, tree, "", AT_FDCWD, magic, 4 | 0x10) == 0 && umount("/tmp/hf") == 0);
    close(tree); close(link); close(file);
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {   /* pivot_root(2)'s errors */
        CHILD(unshare(CLONE_NEWNS) == 0 && mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0 && mkdir("/tmp/h1/old", 0755) == 0, 2);
        CHILD(pivot("/tmp/h1", "/tmp/h1/old") == -1 && errno == EBUSY, 3);           /* no mount: on the root filesystem */
        CHILD(mount("tmpfs", "/tmp/h2", "tmpfs", 0, NULL) == 0 && pivot("/tmp/h2", "/tmp/h1") == -1 && errno == EBUSY, 4);
        CHILD(mount("tmpfs", "/tmp/h1", "tmpfs", 0, NULL) == 0 && pivot("/tmp/h2", "/tmp/h1") == -1 && errno == EINVAL, 5);   /* put_old not below new_root */
        CHILD(pivot("/tmp/h2", "/tmp/hf") == -1 && errno == ENOTDIR && mkdir("/tmp/h2/old", 0755) == 0, 6);
        CHILD(mount(NULL, "/tmp/h2", NULL, MS_SHARED, NULL) == 0 && pivot("/tmp/h2", "/tmp/h2/old") == -1 && errno == EINVAL, 7);
        CHILD(mount(NULL, "/tmp/h2", NULL, MS_PRIVATE, NULL) == 0 && pivot("/tmp/h2", "/tmp/h2/old") == 0, 8);
        _exit(0);
    }
    int code = wait_child(child); if (code) printf("[64] MNTNS pivot_root errors child exit %d\n", code);
    CHECK(code == 0);
    rmdir("/tmp/h1/old"); unlink("/tmp/hf"); rmdir("/tmp/h1"); rmdir("/tmp/h2");
    puts("[64] MNTNS PASS: binds outlive their source, propagation flags in mountinfo, unbindable, hostile arguments"); fflush(stdout);
}

/* 7. a filesystem or file mounted over the kernel's own places hides them, in that namespace only (ip netns exec binds a
 * resolv.conf; sandboxes hide /sys and /proc) */
/* 6b. Which files may be started and with which rights: the mount a program is reached through counts (noexec, nosuid of a
 * bind), and the interpreter of a script or an ELF file needs the execute permission as the program itself does. */
static char* whole(const char* path, size_t extra, size_t* size) {
    struct stat s; int fd = open(path, O_RDONLY | O_CLOEXEC); REQUIRE(fd >= 0 && !fstat(fd, &s));
    char* b = malloc((size_t)s.st_size + extra); REQUIRE(b != NULL); size_t done = 0; ssize_t n;
    while (done < (size_t)s.st_size && (n = read(fd, b + done, (size_t)s.st_size - done)) > 0) done += (size_t)n;
    close(fd); REQUIRE(done == (size_t)s.st_size); *size = done; return b;
}
static void put(const char* path, const char* data, size_t size, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); REQUIRE(fd >= 0 && write(fd, data, size) == (ssize_t)size && !fchmod(fd, mode)); close(fd);
}
static void name_interpreter(const char* path, const char* program, const char* interpreter) {   /* a copy of program that names another one */
    size_t size, n = strlen(interpreter) + 1; char* b = whole(program, n, &size); Elf64_Ehdr* h = (void*)b; Elf64_Phdr* p = (void*)(b + h->e_phoff); int at = -1;
    for (int i = 0; i < h->e_phnum; i++) if (p[i].p_type == PT_INTERP || (p[i].p_type == PT_GNU_STACK && at < 0)) at = i;
    REQUIRE(at >= 0); p[at].p_type = PT_INTERP; p[at].p_offset = size; p[at].p_filesz = p[at].p_memsz = n;
    memcpy(b + size, interpreter, n); put(path, b, size + n, 0755); free(b);
}
static int start(const char* path, uid_t uid) {   /* 10: ran with effective user 0, 11: with another one, 100 + errno: did not start */
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) { char* argv[] = {(char*)path, "euid", NULL}; if (setgid(uid) || setuid(uid)) _exit(1); execv(path, argv); _exit(100 + errno); }
    return wait_child(child);
}
static void programs(void) {
    REQUIRE((mkdir("/tmp/p1", 0755) == 0 || errno == EEXIST) && (mkdir("/tmp/p2", 0755) == 0 || errno == EEXIST) && mount("tmpfs", "/tmp/p1", "tmpfs", 0, "mode=0755") == 0);
    size_t size; char* self = whole("/proc/self/exe", 0, &size); put("/tmp/p1/run", self, size, 04755); free(self);
    CHECK(start("/tmp/p1/run", 0) == 10 && start("/tmp/p1/run", 1000) == 10);                                          /* set-user-ID root */
    CHECK(mount("/tmp/p1", "/tmp/p2", NULL, MS_BIND, NULL) == 0 && start("/tmp/p2/run", 1000) == 10);
    CHECK(mount(NULL, "/tmp/p2", NULL, MS_REMOUNT | MS_BIND | MS_NOSUID, NULL) == 0 && start("/tmp/p2/run", 1000) == 11 && start("/tmp/p1/run", 1000) == 10);
    CHECK(mount(NULL, "/tmp/p2", NULL, MS_REMOUNT | MS_BIND | MS_NOEXEC, NULL) == 0);
    CHECK(start("/tmp/p2/run", 0) == 100 + EACCES && start("/tmp/p2/run", 1000) == 100 + EACCES && start("/tmp/p1/run", 1000) == 10);
    int fd = open("/tmp/p2/run", O_RDONLY | O_CLOEXEC); void* m = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0); CHECK(fd >= 0 && m != MAP_FAILED);
    CHECK(mprotect(m, 4096, PROT_READ | PROT_EXEC) == -1 && errno == EACCES && mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EPERM);
    munmap(m, 4096); close(fd);
    put("/tmp/p1/script", "#!/tmp/p1/run euid\n", 19, 0755); CHECK(start("/tmp/p1/script", 1000) == 10);
    put("/tmp/p1/away", "#!/tmp/p2/run euid\n", 19, 0755); CHECK(start("/tmp/p1/away", 1000) == 100 + EACCES);           /* its interpreter is reached through noexec */
    CHECK(chmod("/tmp/p1/run", 04750) == 0 && start("/tmp/p1/run", 1000) == 100 + EACCES && start("/tmp/p1/script", 1000) == 100 + EACCES && start("/tmp/p1/script", 0) == 10);
    name_interpreter("/tmp/p1/elf", "/tmp/p1/run", "/tmp/p1/run"); CHECK(start("/tmp/p1/elf", 1000) == 100 + EACCES);
    name_interpreter("/tmp/p1/lost", "/tmp/p1/run", "/tmp/p1/none"); CHECK(start("/tmp/p1/lost", 1000) == 100 + ENOENT);
    CHECK(umount("/tmp/p2") == 0 && umount("/tmp/p1") == 0); rmdir("/tmp/p1"); rmdir("/tmp/p2");
    puts("[64] MNTNS PASS: programs start with the permission and the flags of the mount they are reached through"); fflush(stdout);
}
static void hidden_places(void) {
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {
        char b[256]; struct stat st;
        CHILD(unshare(CLONE_NEWNS) == 0 && mount(NULL, "/", NULL, MS_PRIVATE | MS_REC, NULL) == 0, 2);
        CHILD(access("/sys/kernel", F_OK) == 0 && mount("tmpfs", "/sys", "tmpfs", 0, NULL) == 0, 3);
        CHILD(access("/sys/kernel", F_OK) == -1 && errno == ENOENT && wr("/sys/mine", "x") == 0 && rd("/sys/mine", b, sizeof b) == 1, 4);
        CHILD(umount("/sys") == 0 && access("/sys/kernel", F_OK) == 0 && access("/sys/mine", F_OK) == -1, 5);
        CHILD(mkdir("/tmp/keep", 0755) == 0 || errno == EEXIST, 6);
        CHILD(mount("/proc", "/tmp/keep", NULL, MS_BIND | MS_REC, NULL) == 0 && mount("tmpfs", "/proc", "tmpfs", 0, NULL) == 0, 7);
        CHILD(rd("/proc/self/stat", b, sizeof b) == -ENOENT && rd("/tmp/keep/self/stat", b, sizeof b) > 0, 8);
        CHILD(umount("/proc") == 0 && rd("/proc/self/stat", b, sizeof b) > 0 && umount("/tmp/keep") == 0, 9);
        wr("/tmp/resolv", "nameserver 192.0.2.7\n");
        if (stat("/etc/resolv.conf", &st) == 0 || wr("/etc/resolv.conf", "") == 0) {
            CHILD(mount("/tmp/resolv", "/etc/resolv.conf", NULL, MS_BIND, NULL) == 0, 10);
            CHILD(rd("/etc/resolv.conf", b, sizeof b) == 21 && strstr(b, "192.0.2.7"), 11);
            CHILD(umount("/etc/resolv.conf") == 0 && !contains("/etc/resolv.conf", "192.0.2.7"), 12);
        }
        CHILD(mount("/", "/", NULL, MS_BIND, NULL) == 0 && rd("/proc/self/stat", b, sizeof b) > 0, 13);   /* seen only after a chroot or pivot_root */
        _exit(0);
    }
    int code = wait_child(child); if (code) printf("[64] MNTNS hidden places child exit %d\n", code);
    CHECK(code == 0);
    CHECK(access("/sys/kernel", F_OK) == 0 && access("/proc/self/stat", F_OK) == 0 && !contains("/etc/resolv.conf", "192.0.2.7"));
    unlink("/tmp/resolv"); rmdir("/tmp/keep");
    puts("[64] MNTNS PASS: mounts over /proc, /sys and /etc/resolv.conf hide the kernel's files, umount shows them again"); fflush(stdout);
}

/* 8. Android's container: the launcher neither makes "/" private nor uses pivot_root; init shares "/", keeps /apex and
 * /linkerconfig private, apexd and init bind directories on tmpfs, zygote and every app take a slave copy and vold's later
 * mounts below /mnt/user/0 and /mnt/pass_through/0 must reach the apps' /storage. */
#define AT(p) "/tmp/and" p
static void unmount_tree(const char* path) {   /* zygote UnmountTree: every line of /proc/mounts below path, lazily */
    static char text[32768]; char* found[32]; unsigned n = 0; if (rd("/proc/self/mounts", text, sizeof text) < 0) return;
    for (char* line = strtok(text, "\n"); line && n < 32; line = strtok(NULL, "\n")) {
        char* at = strchr(line, ' '); if (!at) continue; char* end = strchr(++at, ' '); if (!end) continue; *end = 0;
        if (!strncmp(at, path, strlen(path))) found[n++] = at;
    }
    while (n) umount2(found[--n], MNT_DETACH);
}
static void step(int fd) { if (write(fd, "s", 1) != 1) _exit(99); }
static void await(int fd) { char c; struct pollfd p = {fd, POLLIN, 0}; if (poll(&p, 1, 120000) != 1 || read(fd, &c, 1) != 1) _exit(98); }
static void android_app(const char* source, int ready, int go) {   /* an app process, forked by zygote */
    CHILD(unshare(CLONE_NEWNS) == 0 && mount(source, "/storage", NULL, MS_BIND | MS_REC, NULL) == 0, 60);
    CHILD(access("/storage/emulated", F_OK) == 0 && access("/storage/emulated/0/DCIM", F_OK) == -1, 61);
    CHILD(mount("tmpfs", "/data/app", "tmpfs", MS_NOSUID, "mode=0751") == 0 && wr("/data/app/private", "p") == 0, 62);
    step(ready); await(go);
    CHILD(access("/storage/emulated/0/DCIM", F_OK) == 0, 63);                       /* vold's mount came later, from init's namespace */
    CHILD(contains("/apex/com.android.art/lib", "art") && contains("/linkerconfig/ld.config.txt", "default"), 64);
    step(ready); await(go);
    CHILD(access("/storage/emulated/0/DCIM", F_OK) == -1, 65);                      /* and its unmount too */
    _exit(0);
}
static void android_init(int ready, int go) {   /* pid 1 of the container, chrooted */
    char b[4096]; struct stat st;
    CHILD(getpid() == 1 && rd("/proc/self/stat", b, sizeof b) > 0 && b[0] == '1' && b[1] == ' ', 20);
    CHILD(prctl(0x4E585302, 1, 0, 0, 0) == 1, 21);
    CHILD(open("/sys/kernel/x", O_WRONLY | O_CREAT, 0600) == -1 && errno == EROFS, 22);                  /* sys:ro */
    CHILD(open("/dev/ptmx", O_RDWR) >= 0 || errno == ENOENT, 23);
    CHILD(mount("tmpfs", "/mnt", "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=0755,uid=0,gid=1000") == 0, 24);
    CHILD(mount("tmpfs", "/apex", "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=0755,uid=0,gid=0") == 0, 25);
    CHILD(mount("tmpfs", "/linkerconfig", "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=0755,uid=0,gid=0") == 0, 26);
    CHILD(stat("/mnt", &st) == 0 && st.st_gid == 1000 && (st.st_mode & 07777) == 0755, 27);
    CHILD(mount(NULL, "/", NULL, MS_SHARED | MS_REC, NULL) == 0, 28);                                     /* SetupMountNamespaces */
    CHILD(mount(NULL, "/apex", NULL, MS_PRIVATE, NULL) == 0 && mount(NULL, "/linkerconfig", NULL, MS_PRIVATE, NULL) == 0, 29);
    CHILD(mount("tracefs", "/sys/kernel/tracing", "tracefs", 0, "gid=3012") == -1, 30);
    CHILD(mount("rootfs", "/", "rootfs", MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NODEV, NULL) == -1 && errno == EINVAL, 31);
    /* apexd (flattened packages) and init's linker configuration */
    CHILD(mkdir("/apex/com.android.art", 0755) == 0 && mount("/system/apex/com.android.art", "/apex/com.android.art", NULL, MS_BIND, NULL) == 0, 32);
    CHILD(contains("/apex/com.android.art/lib", "art"), 33);
    CHILD(mkdir("/linkerconfig/bootstrap", 0755) == 0 && mkdir("/linkerconfig/default", 0755) == 0 && wr("/linkerconfig/bootstrap/ld.config.txt", "bootstrap") == 0, 34);
    CHILD(mount("/linkerconfig/bootstrap", "/linkerconfig", NULL, MS_BIND | MS_REC, NULL) == 0 && contains("/linkerconfig/ld.config.txt", "bootstrap"), 35);
    CHILD(umount("/linkerconfig") == 0 && wr("/linkerconfig/default/ld.config.txt", "default") == 0, 36);
    CHILD(mount("/linkerconfig/default", "/linkerconfig", NULL, MS_BIND | MS_REC, NULL) == 0 && contains("/linkerconfig/ld.config.txt", "default"), 37);
    CHILD(mkdir("/linkerconfig/com.android.art", 0755) == 0 && wr("/linkerconfig/com.android.art/ld.config.txt", "art") == 0, 38);
    /* storage views and data mirrors */
    static const char* const made[] = {"/mnt/user", "/mnt/user/0", "/mnt/user/0/emulated", "/mnt/pass_through", "/mnt/pass_through/0", "/mnt/pass_through/0/emulated", "/mnt/installer", "/mnt/androidwritable"};
    for (unsigned i = 0; i < sizeof made / sizeof *made; i++) CHILD(mkdir(made[i], 0755) == 0, 39);
    CHILD(mount("/mnt/user", "/mnt/installer", NULL, MS_BIND | MS_REC, NULL) == 0 && mount("/mnt/user", "/mnt/androidwritable", NULL, MS_BIND | MS_REC, NULL) == 0, 40);
    CHILD(mount("/mnt/user/0", "/storage", NULL, MS_BIND | MS_REC, NULL) == 0 && mount(NULL, "/storage", NULL, MS_SLAVE | MS_REC, NULL) == 0, 41);
    CHILD(mount("tmpfs", "/data_mirror", "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=0700,uid=0,gid=1000") == 0 && mkdir("/data_mirror/null", 0700) == 0, 42);
    CHILD(mount("/data/user", "/data_mirror/null", NULL, MS_BIND | MS_REC, NULL) == 0, 43);
    CHILD(mount("/data/data", "/data/user/0", NULL, MS_BIND, NULL) == 0 && access("/data_mirror/null/0/pkg", F_OK) == 0, 44);   /* reaches the mirror */
    CHILD(mount("/system/bin", "/data/file", NULL, MS_BIND, NULL) == -1 && errno == ENOTDIR, 45);
    int up[2], down[2][2]; CHILD(pipe(up) == 0 && pipe(down[0]) == 0 && pipe(down[1]) == 0, 46);
    pid_t zygote = fork(); CHILD(zygote >= 0, 47);
    if (!zygote) {
        CHILD(unshare(CLONE_NEWNS) == 0 && mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL) == 0, 50);
        unmount_tree("/storage"); CHILD(access("/storage/emulated", F_OK) == -1, 51);
        CHILD(access("/apex/com.android.art/lib", F_OK) == 0 && mount("tmpfs", "/data_mirror", "tmpfs", 0, NULL) == 0, 52);
        pid_t apps[2]; for (int i = 0; i < 2; i++) { apps[i] = fork(); CHILD(apps[i] >= 0, 53); if (!apps[i]) android_app(i ? "/mnt/pass_through/0" : "/mnt/user/0", up[1], down[i][0]); }
        for (int i = 0; i < 2; i++) { int s = wait_child(apps[i]); CHILD(s == 0, 54); }
        _exit(0);
    }
    await(up[0]); await(up[0]);
    CHILD(access("/data/app/private", F_OK) == -1 && access("/data_mirror/null/0/pkg", F_OK) == 0 && access("/storage/emulated", F_OK) == 0, 70);   /* the apps' own mounts stay theirs */
    CHILD(mount("/data/media", "/mnt/user/0/emulated", NULL, MS_BIND, NULL) == 0 && mount("/data/media", "/mnt/pass_through/0/emulated", NULL, MS_BIND, NULL) == 0, 71);   /* vold */
    CHILD(access("/storage/emulated/0/DCIM", F_OK) == 0 && access("/mnt/installer/0/emulated/0/DCIM", F_OK) == 0, 72);
    step(down[0][1]); step(down[1][1]); await(up[0]); await(up[0]);
    CHILD(umount("/mnt/user/0/emulated") == 0 && umount2("/mnt/pass_through/0/emulated", MNT_DETACH) == 0, 73);
    CHILD(access("/storage/emulated/0/DCIM", F_OK) == -1 && access("/mnt/androidwritable/0/emulated/0/DCIM", F_OK) == -1, 74);
    step(down[0][1]); step(down[1][1]);
    int code = wait_child(zygote); CHILD(code == 0, 75);
    step(ready); await(go);
    _exit(0);
}
static void android_sequence(void) {
    static const char* const dirs[] = {"", "/proc", "/sys", "/dev", "/dev/pts", "/run", "/run/user", "/run/user/1000", "/apex", "/linkerconfig", "/mnt", "/storage", "/data", "/data/app", "/data/user",
        "/data/user/0", "/data/data", "/data/data/pkg", "/data/media", "/data/media/0", "/data/media/0/DCIM", "/data_mirror", "/system", "/system/bin", "/system/apex", "/system/apex/com.android.art"};
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) { char p[128]; snprintf(p, sizeof p, AT("%s"), dirs[i]); CHECK(mkdir(p, 0755) == 0); }
    CHECK(wr(AT("/system/apex/com.android.art/lib"), "art") == 0 && wr(AT("/data/file"), "f") == 0);
    CHECK(mkdir("/tmp/xdg", 0700) == 0 && wr("/tmp/xdg/wayland-1", "w") == 0 && mkdir("/tmp/late", 0755) == 0);
    int up[2], down[2]; REQUIRE(pipe(up) == 0 && pipe(down) == 0);
    pid_t launcher = fork(); REQUIRE(launcher >= 0);
    if (!launcher) {
        CHILD(unshare(CLONE_NEWNS) == 0, 2);
        CHILD(mount("sysfs", AT("/sys"), "sysfs", MS_RDONLY, NULL) == 0 && mount("devpts", AT("/dev/pts"), "devpts", 0, NULL) == 0, 3);
        CHILD(mount("/tmp/xdg", AT("/run/user/1000"), NULL, MS_BIND, NULL) == 0, 4);
        CHILD(unshare(CLONE_NEWPID) == 0, 5);
        int r[2], g[2]; CHILD(pipe(r) == 0 && pipe(g) == 0, 6);
        pid_t init = fork(); CHILD(init >= 0, 7);
        if (!init) {
            CHILD(mount("proc", AT("/proc"), "proc", 0, NULL) == 0 && chroot("/tmp/and") == 0 && chdir("/") == 0, 8);
            android_init(r[1], g[0]);
        }
        close(r[1]); char c; if (read(r[0], &c, 1) != 1) { int s = wait_child(init); printf("[64] MNTNS Android init exit %d\n", s); _exit(9); }
        CHILD(contains(AT("/apex/com.android.art/lib"), "art") && access(AT("/run/user/1000/wayland-1"), F_OK) == 0, 10);   /* the launcher shares init's namespace */
        pid_t shell = fork(); CHILD(shell >= 0, 11);
        if (!shell) {
            CHILD(chroot("/tmp/and") == 0 && chdir("/") == 0 && contains("/linkerconfig/ld.config.txt", "default"), 12);
            CHILD(contains("/proc/mounts", " /apex/com.android.art ") && contains("/proc/self/mountinfo", " /tmp/and/system/apex/com.android.art /apex/com.android.art "), 13);
            CHILD(!contains("/proc/mounts", "/tmp/and"), 14);   /* binds show the filesystem's device, as Linux does, not the directory */
            _exit(0);
        }
        CHILD(wait_child(shell) == 0, 13);
        step(up[1]); await(down[0]);
        CHILD(access("/tmp/late/later", F_OK) == 0, 14);                 /* the host's later mounts arrive, one way */
        step(g[1]); CHILD(wait_child(init) == 0, 15);
        _exit(0);
    }
    close(up[1]); char c; bool alive = read(up[0], &c, 1) == 1; CHECK(alive);
    CHECK(!contains("/proc/self/mountinfo", "/tmp/and") && access(AT("/apex/com.android.art"), F_OK) == -1 && access(AT("/sys/kernel"), F_OK) == -1);   /* nothing leaks to the host */
    CHECK(mount("tmpfs", "/tmp/late", "tmpfs", 0, NULL) == 0 && wr("/tmp/late/later", "l") == 0);
    if (alive) step(down[1]);
    int code = wait_child(launcher); if (code) printf("[64] MNTNS Android launcher exit %d\n", code);
    CHECK(code == 0 && umount("/tmp/late") == 0);
    unlink("/tmp/xdg/wayland-1"); rmdir("/tmp/xdg"); rmdir("/tmp/late"); unlink(AT("/system/apex/com.android.art/lib")); unlink(AT("/data/file"));
    for (unsigned i = sizeof dirs / sizeof *dirs; i--;) { char p[128]; snprintf(p, sizeof p, AT("%s"), dirs[i]); CHECK(rmdir(p) == 0); }
    close(up[0]); close(down[0]); close(down[1]);
    puts("[64] MNTNS PASS: Android's container (chroot below a directory, shared / with private /apex, linker configuration binds, slave copies of zygote and apps, vold's later mounts and unmounts reach them)"); fflush(stdout);
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1 && !strcmp(argv[1], "inside")) return in_container();
    if (argc > 1 && !strcmp(argv[1], "euid")) return geteuid() == 0 ? 10 : 11;
    if (getuid() != 0) { puts("[64] MNTNS FAIL: must run as root"); return 1; }
    tmpfs();
    namespaces();
    container_root();
    bwrap_sequence();
    unprivileged();
    binds_and_hostile();
    programs();
    hidden_places();
    android_sequence();
    if (failures) { printf("[64] MNTNS FAILED: %d checks\n", failures); return 1; }
    puts("[64] MNTNS ALL PASSED: tmpfs, mount/UTS namespaces, virtual mounts, pivot_root, unprivileged rules, Android's container");
    return 0;
}
