/* abi3b (wave 3b) probes for /bin/kabi3 (area "abi3b"; included by kabi3_user.c): every fix of the wave-3b Linux ABI
 * round keeps a check here, so it stays covered without LTP. Root parts need CAP_SYS_ADMIN/CAP_BPF (mounts, bpf). */

#include <sys/times.h>
#include <sys/xattr.h>
#include <sys/shm.h>

/* ---- PATH_MAX 4096: a working directory deeper than the old 512-byte limit, O_TMPFILE there, the 4096 limit ---- */
static void abi3b_path_max(void) {
    char base[64]; snprintf(base, sizeof(base), "/tmp/abi3b-deep-%d", (int)getpid());
    CHECK(mkdir(base, 0700) == 0); CHECK(chdir(base) == 0);
    int depth = 0; char name[32];
    for (; depth < 120; depth++) { snprintf(name, sizeof(name), "level_%03d", depth); if (mkdir(name, 0700) || chdir(name)) break; }
    CHECK(depth == 120);                                       /* ~1200 bytes below /tmp */
    char* cwd = malloc(8192); CHECK(cwd && getcwd(cwd, 8192) && strlen(cwd) > 1200);
    int t = open(".", O_TMPFILE | O_RDWR, 0600); CHECK(t >= 0 || errno == EOPNOTSUPP);   /* LTP open14/openat03 (FAT roots: EOPNOTSUPP) */
    if (t >= 0) { CHECK(write(t, "deep", 4) == 4); char back[4]; CHECK(pread(t, back, 4, 0) == 4 && !memcmp(back, "deep", 4)); close(t); }
    int f = open("file", O_CREAT | O_RDWR, 0600); CHECK(f >= 0);
    if (f >= 0) {   /* /proc/self/fd names the long path */
        char link[64], target[8192]; snprintf(link, sizeof(link), "/proc/self/fd/%d", f);
        ssize_t n = readlink(link, target, sizeof(target) - 1); CHECK(n > 1200 && cwd && !strncmp(target, cwd, strlen(cwd)));
        close(f);
    }
    char* path = malloc(8192); struct stat st;
    if (path && cwd) {   /* an absolute path of 4095 bytes is accepted, 4096 (no NUL inside PATH_MAX) is ENAMETOOLONG */
        size_t n = strlen(cwd); memcpy(path, cwd, n);
        while (n < 4095) path[n++] = '/';
        path[4095] = 0; CHECK(stat(path, &st) == 0 && S_ISDIR(st.st_mode));
        path[4095] = '/'; path[4096] = 0; ERR(stat(path, &st), ENAMETOOLONG);
        memset(path, 'a', 300); path[300] = 0; ERR(stat(path, &st), ENAMETOOLONG);   /* component > NAME_MAX */
    }
    CHECK(unlink("file") == 0);
    for (int i = depth - 1; i >= 0; i--) { snprintf(name, sizeof(name), "level_%03d", i); if (chdir("..") || rmdir(name)) { CHECK(0); break; } }
    CHECK(chdir("/") == 0 && rmdir(base) == 0);
    free(cwd); free(path);
    PASS("abi3b PATH_MAX: cwd > 1200 bytes deep, O_TMPFILE, /proc/self/fd, 4095 ok / 4096 ENAMETOOLONG");
}

/* ---- eBPF maps and socket filters (root: CAP_BPF/CAP_SYS_ADMIN) ---- */
struct a3_insn { uint8_t code, regs; int16_t off; int32_t imm; };
#define A3I(c, d, s, o, i) ((struct a3_insn){(uint8_t)(c), (uint8_t)((d) | ((s) << 4)), (int16_t)(o), (int32_t)(i)})
static long a3_bpf(int cmd, void* attr, unsigned size) { return syscall(321, cmd, attr, size); }
static int a3_map(uint32_t type, uint32_t key, uint32_t value, uint32_t entries) {
    uint32_t attr[30] = {0}; attr[0] = type; attr[1] = key; attr[2] = value; attr[3] = entries;
    return (int)a3_bpf(0, attr, sizeof(attr));
}
static long a3_elem(int cmd, int fd, const void* key, void* value, uint64_t flags) {
    uint64_t attr[8] = {0}; attr[0] = (uint32_t)fd; attr[1] = (uint64_t)key; attr[2] = (uint64_t)value; attr[3] = flags;
    return a3_bpf(cmd, attr, sizeof(attr));
}
static int a3_prog(const struct a3_insn* insns, unsigned count, char* log, unsigned log_size) {
    uint8_t attr[144] = {0}; uint32_t type = 1; uint64_t p = (uint64_t)insns, lic = (uint64_t)"GPL", lb = (uint64_t)log; uint32_t level = log ? 1 : 0;
    memcpy(attr, &type, 4); memcpy(attr + 4, &count, 4); memcpy(attr + 8, &p, 8); memcpy(attr + 16, &lic, 8);
    memcpy(attr + 24, &level, 4); memcpy(attr + 28, &log_size, 4); memcpy(attr + 32, &lb, 8);
    return (int)a3_bpf(5, attr, sizeof(attr));
}
static void abi3b_bpf(bool root) {
    if (!root) { ERR(a3_map(2, 4, 8, 1), EPERM); PASS("abi3b bpf: unprivileged EPERM (unprivileged_bpf_disabled=2)"); return; }
    int array = a3_map(2, 4, 8, 4), hash = a3_map(1, 8, 16, 2);
    CHECK(array >= 0 && hash >= 0);
    ERR(a3_map(2, 8, 8, 4), EINVAL); ERR(a3_map(27, 0, 0, 4096), EINVAL); ERR(a3_map(2, 4, 0, 4), EINVAL);
    uint32_t k = 3; uint64_t v = 0;
    CHECK(a3_elem(1, array, &k, &v, 0) == 0 && v == 0);             /* preallocated, zeroed */
    v = 0x1122334455667788ULL; CHECK(a3_elem(2, array, &k, &v, 0) == 0);
    uint64_t back = 0; CHECK(a3_elem(1, array, &k, &back, 0) == 0 && back == v);
    k = 4; ERR(a3_elem(2, array, &k, &v, 0), E2BIG); ERR(a3_elem(1, array, &k, &back, 0), ENOENT);
    k = 0; ERR(a3_elem(2, array, &k, &v, 1), EEXIST); ERR(a3_elem(3, array, &k, NULL, 0), EINVAL);
    uint32_t next = 99; CHECK(a3_elem(4, array, NULL, &next, 0) == 0 && next == 0);
    k = 3; ERR(a3_elem(4, array, &k, &next, 0), ENOENT);
    uint64_t hk = 7; uint8_t hv[16] = {1, 2, 3}, hb[16] = {0};
    ERR(a3_elem(1, hash, &hk, hb, 0), ENOENT); ERR(a3_elem(2, hash, &hk, hv, 2), ENOENT);
    CHECK(a3_elem(2, hash, &hk, hv, 1) == 0); ERR(a3_elem(2, hash, &hk, hv, 1), EEXIST);
    CHECK(a3_elem(1, hash, &hk, hb, 0) == 0 && !memcmp(hb, hv, 16));
    uint64_t hk2 = 8, hk3 = 9; CHECK(a3_elem(2, hash, &hk2, hv, 0) == 0); ERR(a3_elem(2, hash, &hk3, hv, 0), E2BIG);   /* full */
    uint64_t seen = 0; CHECK(a3_elem(4, hash, NULL, &seen, 0) == 0 && (seen == 7 || seen == 8));
    CHECK(a3_elem(3, hash, &hk, NULL, 0) == 0); ERR(a3_elem(3, hash, &hk, NULL, 0), ENOENT);
    /* a socket filter: map[0] += len, return 0 (drop) when len > 10, else keep 2 bytes */
    struct a3_insn prog[] = {
        A3I(0x61, 6, 1, 0, 0),             /* r6 = skb->len */
        A3I(0x18, 1, 1, 0, array), A3I(0, 0, 0, 0, 0),   /* r1 = map */
        A3I(0xbf, 2, 10, 0, 0), A3I(0x07, 2, 0, 0, -4), A3I(0x62, 10, 0, -4, 0),   /* r2 = fp - 4; *(u32*)r2 = 0 */
        A3I(0x85, 0, 0, 0, 1),             /* r0 = map_lookup_elem */
        A3I(0x15, 0, 0, 1, 0),             /* if r0 == 0 skip */
        A3I(0xdb, 0, 6, 0, 0x00),          /* atomic *(u64*)(r0 + 0) += r6 */
        A3I(0xb7, 0, 0, 0, 0), A3I(0x25, 6, 0, 1, 10), A3I(0xb7, 0, 0, 0, 2),   /* r0 = len > 10 ? 0 : 2 */
        A3I(0x95, 0, 0, 0, 0)};
    char log[512] = "";
    int pfd = a3_prog(prog, sizeof(prog) / sizeof(prog[0]), log, sizeof(log)); CHECK(pfd >= 0);
    k = 0; uint64_t zero = 0; CHECK(a3_elem(2, array, &k, &zero, 0) == 0);
    int sk[2]; CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sk) == 0);
    CHECK(setsockopt(sk[1], SOL_SOCKET, 50 /* SO_ATTACH_BPF */, &pfd, sizeof(pfd)) == 0);
    char in[64];
    CHECK(write(sk[0], "abcdef", 6) == 6 && write(sk[0], "0123456789abcdef", 16) == 16 && write(sk[0], "xyz", 3) == 3);
    CHECK(recv(sk[1], in, sizeof(in), MSG_DONTWAIT) == 2 && !memcmp(in, "ab", 2));   /* trimmed to 2 */
    CHECK(recv(sk[1], in, sizeof(in), MSG_DONTWAIT) == 2 && !memcmp(in, "xy", 2));   /* the 16-byte one was dropped */
    ERR(recv(sk[1], in, sizeof(in), MSG_DONTWAIT), EAGAIN);
    CHECK(a3_elem(1, array, &k, &back, 0) == 0 && back == 6 + 16 + 3);
    int detach = 0; CHECK(setsockopt(sk[1], SOL_SOCKET, 27 /* SO_DETACH_BPF */, &detach, sizeof(detach)) == 0);
    ERR(setsockopt(sk[1], SOL_SOCKET, 27, &detach, sizeof(detach)), ENOENT);
    CHECK(write(sk[0], "0123456789abcdef", 16) == 16 && recv(sk[1], in, sizeof(in), MSG_DONTWAIT) == 16);
    close(sk[0]); close(sk[1]);
    /* the verifier: out-of-bounds map value access (CVE-2017-16995 shape), unbounded pointer math, uninitialised reads */
    struct a3_insn oob[] = {
        A3I(0x18, 1, 1, 0, array), A3I(0, 0, 0, 0, 0), A3I(0xbf, 2, 10, 0, 0), A3I(0x07, 2, 0, 0, -4), A3I(0x62, 10, 0, -4, 0),
        A3I(0x85, 0, 0, 0, 1), A3I(0x55, 0, 0, 2, 0), A3I(0xb7, 0, 0, 0, 0), A3I(0x95, 0, 0, 0, 0),
        A3I(0x7a, 0, 0, 8, 1),             /* *(u64*)(r0 + 8) = 1: past value_size 8 */
        A3I(0xb7, 0, 0, 0, 0), A3I(0x95, 0, 0, 0, 0)};
    log[0] = 0; ERR(a3_prog(oob, sizeof(oob) / sizeof(oob[0]), log, sizeof(log)), EACCES); CHECK(log[0] != 0);
    struct a3_insn unbounded[] = {
        A3I(0x18, 1, 1, 0, array), A3I(0, 0, 0, 0, 0), A3I(0xbf, 2, 10, 0, 0), A3I(0x07, 2, 0, 0, -4), A3I(0x62, 10, 0, -4, 0),
        A3I(0x85, 0, 0, 0, 1), A3I(0x55, 0, 0, 2, 0), A3I(0xb7, 0, 0, 0, 0), A3I(0x95, 0, 0, 0, 0),
        A3I(0x79, 3, 0, 0, 0), A3I(0x0f, 0, 3, 0, 0),   /* r3 = *(u64*)r0; r0 += r3 (unbounded) */
        A3I(0xb7, 0, 0, 0, 0), A3I(0x95, 0, 0, 0, 0)};
    ERR(a3_prog(unbounded, sizeof(unbounded) / sizeof(unbounded[0]), log, sizeof(log)), EACCES);
    struct a3_insn uninit[] = {A3I(0xbf, 0, 3, 0, 0), A3I(0x95, 0, 0, 0, 0)};
    ERR(a3_prog(uninit, 2, log, sizeof(log)), EACCES);
    struct a3_insn noexit[] = {A3I(0xb7, 0, 0, 0, 0)};
    ERR(a3_prog(noexit, 1, NULL, 0), EINVAL);
    struct a3_insn divzero[] = {A3I(0xb7, 0, 0, 0, 1), A3I(0x37, 0, 0, 0, 0), A3I(0x95, 0, 0, 0, 0)};
    ERR(a3_prog(divzero, 3, NULL, 0), EINVAL);
    ERR(a3_prog(prog, sizeof(prog) / sizeof(prog[0]), log, 64), EINVAL);   /* log_size < 128 */
    close(pfd); close(array); close(hash);
    PASS("abi3b bpf: array/hash maps, socket filter (SO_ATTACH_BPF trim/drop, atomic map add), verifier rejections");
}

/* ---- mounts (root): per-mount flags in statfs and /proc/mounts, nosymfollow, propagation ids, atime, mount API ---- */
static int a3_mount(const char* source, const char* target, const char* type, unsigned long flags, const void* data) { return (int)syscall(SYS_mount, source, target, type, flags, data); }
static int a3_umount(const char* target) { return (int)syscall(SYS_umount2, target, 0); }   /* (glibc's sys/mount.h and linux/mount.h do not mix) */
/* A fresh writable volume at `path`: a tmpfs where the kernel mounts one, else a bind mount of a private directory with
 * the same per-mount flags. What only a tmpfs or peer groups can show is skipped without them (a3_tmpfs). */
static bool a3_tmpfs;
static void a3_volume_dir(const char* path, char* out, size_t size) { snprintf(out, size, "%s.dir", path); }
static int a3_volume(const char* path, unsigned long flags) {
    if (a3_tmpfs) return a3_mount("abi3b", path, "tmpfs", flags, "");
    char dir[128]; a3_volume_dir(path, dir, sizeof(dir)); mkdir(dir, 0755);
    if (a3_mount(dir, path, NULL, MS_BIND, NULL)) return -1;
    return flags ? a3_mount(NULL, path, NULL, MS_REMOUNT | MS_BIND | flags, NULL) : 0;
}
static bool a3_volume_gone(const char* path) { char dir[128]; a3_volume_dir(path, dir, sizeof(dir)); return a3_tmpfs || rmdir(dir) == 0; }   /* unmounted and emptied */
static bool a3_ext4(const char* path) { struct statfs sf; return statfs(path, &sf) == 0 && sf.f_type == 0xEF53; }
static bool a3_mountinfo_line(const char* point, char* out, size_t size) {
    FILE* f = fopen("/proc/self/mountinfo", "r"); if (!f) return false;
    char line[1024]; bool found = false;
    while (fgets(line, sizeof(line), f)) {
        char p[512]; if (sscanf(line, "%*d %*d %*d:%*d %*s %511s", p) == 1 && !strcmp(p, point)) { snprintf(out, size, "%s", line); found = true; }
    }
    fclose(f); return found;
}
static void abi3b_mounts(void) {
    const char* a = "/tmp/abi3b-mnt-a"; const char* b = "/tmp/abi3b-mnt-b"; const char* c = "/tmp/abi3b-mnt-c";
    mkdir(a, 0755); mkdir(b, 0755); mkdir(c, 0755);
    CHECK(a3_volume(a, MS_NOSYMFOLLOW | MS_NODIRATIME | MS_NOSUID) == 0);
    struct statfs sf; CHECK(statfs(a, &sf) == 0 && (sf.f_flags & 0x2000) && (sf.f_flags & 0x800) && (sf.f_flags & 2));   /* ST_NOSYMFOLLOW, ST_NODIRATIME, ST_NOSUID */
    char line[1024]; CHECK(a3_mountinfo_line(a, line, sizeof(line)) && strstr(line, "nodiratime") && strstr(line, "nosymfollow"));
    char file[128]; snprintf(file, sizeof(file), "%s/target", a); int fd = open(file, O_CREAT | O_RDWR, 0644); CHECK(fd >= 0); if (fd >= 0) close(fd);
    char link[128]; snprintf(link, sizeof(link), "%s/link", a); CHECK(symlink(file, link) == 0);
    ERR(open(link, O_RDONLY), ELOOP);                           /* MS_NOSYMFOLLOW (mount07) */
    char text[128]; CHECK(readlink(link, text, sizeof(text)) > 0);
    /* a bind with its own flags (open_tree + mount_setattr + move_mount: mount_setattr01) */
    int tree = (int)syscall(428, AT_FDCWD, a, 1 /* OPEN_TREE_CLONE */ | 0x80000); CHECK(tree >= 0);
    struct mount_attr attr = {.attr_set = MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOEXEC};
    CHECK(syscall(442, tree, "", AT_EMPTY_PATH, &attr, sizeof(attr)) == 0);
    CHECK(syscall(429, tree, "", AT_FDCWD, b, 4 /* MOVE_MOUNT_F_EMPTY_PATH */) == 0);
    CHECK(statfs(b, &sf) == 0 && (sf.f_flags & 1) && (sf.f_flags & 8));
    CHECK(statfs(a, &sf) == 0 && !(sf.f_flags & 1));           /* the source keeps rw */
    ERR(accept(tree, NULL, NULL), EBADF);                        /* open_tree fds are O_PATH (accept03) */
    int ep = epoll_create1(0); struct epoll_event ev = {.events = EPOLLIN};
    ERR(epoll_ctl(ep, EPOLL_CTL_ADD, tree, &ev), EBADF);         /* epoll_ctl06 */
    int ctx = (int)syscall(430, a3_tmpfs ? "tmpfs" : "vfat", 0); CHECK(ctx >= 0);
    ERR(epoll_ctl(ep, EPOLL_CTL_ADD, ctx, &ev), EPERM);          /* fscontext: no poll */
    CHECK(syscall(431, ctx, 1 /* SET_STRING */, "sync", "false", 0) == 0);   /* superblock flag keys take any value (fspick01) */
    char big[300]; memset(big, 'A', 299); big[299] = 0;
    ERR(syscall(431, ctx, 1, "k", big, 0), EINVAL);              /* value over 256 bytes */
    int added = 0; for (; added < 400; added++) if (syscall(431, ctx, 1, "", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", 0)) break;
    CHECK(errno == EINVAL && added > 100 && added < 130);       /* the legacy page of options fills: EINVAL (fsconfig03) */
    char longname[200]; memset(longname, 'x', 199); longname[199] = 0;
    ERR(syscall(430, longname, 0), ENODEV);                      /* an fs name longer than the buffer (no overrun) */
    close(ctx); close(ep); close(tree);
    char node[128]; snprintf(node, sizeof(node), "%s/blk", a); struct stat s1, s2; char buf[8]; struct timespec pause = {1, 100000000};
    if (!a3_tmpfs) { CHECK(a3_umount(b) == 0); unlink(link); unlink(file); CHECK(a3_umount(a) == 0); goto nodes; }
    int pick = (int)syscall(433, AT_FDCWD, a, 0); CHECK(pick >= 0);   /* fspick + CMD_RECONFIGURE ro, then rw (fspick01) */
    CHECK(syscall(431, pick, 1, "sync", "false", 0) == 0 && syscall(431, pick, 0, "ro", NULL, 0) == 0 && syscall(431, pick, 7, NULL, NULL, 0) == 0);
    CHECK(statfs(a, &sf) == 0 && (sf.f_flags & 1));
    CHECK(syscall(431, pick, 0, "rw", NULL, 0) == 0 && syscall(431, pick, 7, NULL, NULL, 0) == 0 && statfs(a, &sf) == 0 && !(sf.f_flags & 1));
    if (pick >= 0) close(pick);
    /* propagation: a bind of a shared mount is its peer, a slave shows its master (statmount03, mount_setattr02) */
    CHECK(a3_mount(NULL, a, NULL, MS_SHARED, NULL) == 0);
    CHECK(a3_mount(a, c, NULL, MS_BIND, NULL) == 0);
    char la[1024] = "", lc[1024] = "";
    CHECK(a3_mountinfo_line(a, la, sizeof(la)) && a3_mountinfo_line(c, lc, sizeof(lc)));
    const char* ga = strstr(la, "shared:"); const char* gc = strstr(lc, "shared:");
    CHECK(ga && gc && atoi(ga + 7) == atoi(gc + 7) && atoi(ga + 7) > 1);
    CHECK(a3_mount(NULL, c, NULL, MS_SLAVE, NULL) == 0);
    CHECK(a3_mountinfo_line(c, lc, sizeof(lc)) && !strstr(lc, "shared:") && strstr(lc, "master:") && ga && atoi(strstr(lc, "master:") + 7) == atoi(ga + 7));
    CHECK(a3_umount(c) == 0 && a3_umount(b) == 0);
    /* atime: relatime updates once after a write, strictatime on every read, nodiratime spares directories (mount03) */
    CHECK(a3_umount(a) == 0);
    CHECK(a3_mount("abi3b", a, "tmpfs", MS_STRICTATIME, "") == 0);
    fd = open(file, O_CREAT | O_RDWR, 0644); CHECK(fd >= 0);
    CHECK(write(fd, "hello", 5) == 5 && fstat(fd, &s1) == 0);
    nanosleep(&pause, NULL);
    CHECK(pread(fd, buf, 5, 0) == 5 && fstat(fd, &s2) == 0);
    if (!(s2.st_atime > s1.st_atime)) printf("[64] KABI3 atime before %ld.%09ld after %ld.%09ld mtime %ld\n", (long)s1.st_atim.tv_sec, s1.st_atim.tv_nsec, (long)s2.st_atim.tv_sec, s2.st_atim.tv_nsec, (long)s2.st_mtime);
    CHECK(s2.st_atime > s1.st_atime);
    if (fd >= 0) close(fd);
    CHECK(a3_umount(a) == 0);
    CHECK(a3_mount("abi3b", a, "tmpfs", MS_NOATIME, "") == 0);
    fd = open(file, O_CREAT | O_RDWR, 0644); CHECK(fd >= 0);
    CHECK(write(fd, "hello", 5) == 5 && fstat(fd, &s1) == 0); nanosleep(&pause, NULL);
    CHECK(pread(fd, buf, 5, 0) == 5 && fstat(fd, &s2) == 0 && s2.st_atime == s1.st_atime);
    if (fd >= 0) close(fd);
    CHECK(a3_umount(a) == 0);
nodes:
    /* MS_NODEV: a device node there is EACCES before the device (mount03); a loop node creates its device (fgetxattr02) */
    if (a3_tmpfs || a3_ext4("/tmp")) {   /* (a FAT root keeps no block device nodes) */
        CHECK(a3_volume(a, MS_NODEV) == 0);
        CHECK(mknod(node, S_IFBLK | 0600, makedev(7, 5)) == 0); ERR(open(node, O_RDWR), EACCES); unlink(node);
        CHECK(a3_umount(a) == 0 && a3_volume(a, 0) == 0);
        CHECK(mknod(node, S_IFBLK | 0600, makedev(7, 6)) == 0); fd = open(node, O_RDONLY); CHECK(fd >= 0); if (fd >= 0) close(fd);
        int control = open("/dev/loop-control", O_RDWR); CHECK(control >= 0 && ioctl(control, 0x4C81 /* LOOP_CTL_REMOVE */, 6) == 0);   /* (the campaign counts pages) */
        if (control >= 0) close(control);
        if (!a3_tmpfs) {   /* a hard link through the bind lands in the bound directory, not in the covered one */
            snprintf(link, sizeof(link), "%s/hard", a); fd = open(file, O_CREAT | O_RDWR, 0644); CHECK(fd >= 0); if (fd >= 0) close(fd);
            CHECK(syscall(SYS_link, file, link) == 0 && stat(link, &s1) == 0 && s1.st_nlink == 2 && unlink(link) == 0 && unlink(file) == 0);
        }
        unlink(node); CHECK(a3_umount(a) == 0);
    }
    CHECK(a3_volume_gone(a)); rmdir(a); rmdir(b); rmdir(c);
    PASS("abi3b mounts: statfs/mountinfo per-mount flags, nosymfollow, bind attrs, O_PATH trees, fscontext rules, propagation ids, atime, nodev, loop probe");
}
/* ---- memory: MAP_GROWSDOWN and its guard gap (mmap18), PROCMAP_QUERY (ioctl10), /proc/self/pagemap (mmap12),
 * /dev/zero mappings (mprotect01), remap_file_pages (remap_file_pages01) ---- */
static void abi3b_memory(void) {
    const long page = 4096;
    ERR((long)mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_GROWSDOWN, -1, 0), EINVAL);
    for (int fail = 0; fail < 2; fail++) {   /* grows page by page; a page mapped 26 pages below is inside the 256-page gap: SIGSEGV */
        pid_t pid = fork();
        if (!pid) {
            long reserve = 256 * page + 32 * page;
            char* start = mmap(NULL, reserve, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (start == MAP_FAILED) _exit(3);
            munmap(start, reserve);
            char *top = start + reserve, *bottom = top - 32 * page;
            if (mmap(top - 4 * page, 4 * page, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_GROWSDOWN, -1, 0) == MAP_FAILED) _exit(4);
            if (fail && mmap(bottom, page, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) _exit(5);
            for (char* p = top - 5 * page; p >= bottom + page; p -= page) *(volatile char*)p = 1;
            _exit(0);
        }
        int status = 0; CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
        if (fail) CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV); else CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    struct { uint64_t size, query_flags, query_addr, vma_start, vma_end, vma_flags, vma_page_size, vma_offset, inode;
             uint32_t dev_major, dev_minor, vma_name_size, build_id_size; uint64_t vma_name_addr, build_id_addr; } q;
    char name[512]; int maps = open("/proc/self/maps", O_RDONLY); CHECK(maps >= 0);
    memset(&q, 0, sizeof(q)); q.size = sizeof(q); q.query_addr = (uint64_t)(uintptr_t)&abi3b_memory; q.query_flags = 4 /* PROCMAP_QUERY_VMA_EXECUTABLE */;
    q.vma_name_size = sizeof(name); q.vma_name_addr = (uint64_t)(uintptr_t)name;
    CHECK(sizeof(q) == 104 && ioctl(maps, 0xC0686611, &q) == 0 && q.vma_start <= q.query_addr && q.query_addr < q.vma_end && (q.vma_flags & 4) && q.vma_page_size == 4096);
    memset(&q, 0, sizeof(q)); q.size = sizeof(q); q.query_addr = 0x1000; ERR(ioctl(maps, 0xC0686611, &q), ENOENT);
    q.query_flags = 0x10 /* COVERING_OR_NEXT_VMA */; CHECK(ioctl(maps, 0xC0686611, &q) == 0 && q.vma_start > 0x1000);
    if (maps >= 0) close(maps);
    volatile char* touched = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); CHECK(touched != MAP_FAILED);
    touched[0] = 1; uint64_t entry[2] = {0, 0}; int pm = open("/proc/self/pagemap", O_RDONLY);
    CHECK(pm >= 0 && pread(pm, entry, 16, (off_t)((uintptr_t)touched / page * 8)) == 16 && (entry[0] >> 63) && !(entry[1] >> 63));
    ERR(pread(pm, entry, 5, 0), EINVAL);
    if (pm >= 0) close(pm);
    munmap((void*)touched, 2 * page);
    int zero = open("/dev/zero", O_RDONLY); CHECK(zero >= 0);
    ERR((long)mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, zero, 0), EACCES);
    char* zp = mmap(NULL, page, PROT_READ, MAP_SHARED, zero, 0); CHECK(zp != MAP_FAILED && zp[0] == 0);
    ERR(mprotect(zp, page, PROT_READ | PROT_WRITE), EACCES);
    munmap(zp, page); close(zero);
    int mf = (int)syscall(SYS_memfd_create, "abi3b-remap", 0); CHECK(mf >= 0);
    for (int i = 0; i < 4; i++) { char b[4096]; memset(b, 'A' + i, sizeof(b)); CHECK(write(mf, b, sizeof(b)) == 4096); }
    char* w = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_SHARED, mf, 0); CHECK(w != MAP_FAILED);
    CHECK(syscall(216, w, page, 0, 3, 0) == 0 && w[0] == 'D' && w[page] == 'B' && w[3 * page] == 'D');   /* remap_file_pages */
    ERR(syscall(216, w, page, PROT_READ, 1, 0), EINVAL);
    munmap(w, 4 * page); close(mf);
    int shm = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600); CHECK(shm >= 0);   /* shmctl05: a removed segment's remap EIDRM */
    char* sp = shm >= 0 ? shmat(shm, NULL, 0) : (char*)-1; CHECK(sp != (char*)-1);
    if (sp != (char*)-1) {
        CHECK(syscall(216, sp, page, 0, 0, 0) == 0);                 /* attached and not removed: re-pointed */
        CHECK(shmctl(shm, IPC_RMID, NULL) == 0); ERR(syscall(216, sp, page, 0, 0, 0), EIDRM);
        shmdt(sp); struct shmid_ds ds; CHECK(shmctl(shm, IPC_STAT, &ds) == -1);   /* the remap took the last attach: gone */
    }
    PASS("abi3b memory: MAP_GROWSDOWN + guard gap, PROCMAP_QUERY, pagemap, /dev/zero mappings, remap_file_pages");
}

/* ---- descriptors and I/O: pipe2(O_DIRECT) packets (pipe2_01), splice EINVAL without waiting (splice07), vmsplice
 * partial (vmsplice01), aio RWF_NOWAIT (io_submit04), unix stream recv unconnected, MSG_MORE cork (send02),
 * name_to_handle_at "" (name_to_handle_at01), /proc mounts EPOLLPRI (epoll_wait10, root), DEFER_TASKRUN ---- */
static volatile int* a3_shared;
static void a3_xcpu(int sig) { a3_shared[0] = sig; }
static void abi3b_io(bool root) {
    int pd[2]; CHECK(pipe2(pd, O_DIRECT) == 0);
    char buf[16];
    CHECK((fcntl(pd[1], F_GETFL) & O_DIRECT) && write(pd[1], "abc", 3) == 3 && write(pd[1], "defgh", 5) == 5);
    CHECK(read(pd[0], buf, sizeof(buf)) == 3 && !memcmp(buf, "abc", 3));       /* one packet per read */
    CHECK(read(pd[0], buf, 2) == 2 && !memcmp(buf, "de", 2));                   /* the rest of that packet is dropped */
    CHECK(write(pd[1], "xy", 2) == 2 && read(pd[0], buf, sizeof(buf)) == 2 && !memcmp(buf, "xy", 2));
    close(pd[0]); close(pd[1]);
    int ev = eventfd(0, 0), q2[2]; CHECK(ev >= 0 && pipe(q2) == 0);
    ERR(splice(q2[0], NULL, ev, NULL, 1, 0), EINVAL);   /* (hung on the empty pipe before) */
    ERR(splice(ev, NULL, q2[1], NULL, 1, 0), EINVAL);
    static char big[131072]; struct iovec v = {big, sizeof(big)};
    long n = vmsplice(q2[1], &v, 1, 0); CHECK(n > 0 && n <= 65536);             /* what fits, no wait for a reader */
    close(q2[0]); close(q2[1]); close(ev);
    int e2[2]; CHECK(pipe(e2) == 0);
    aio_context_t ctx = 0; CHECK(syscall(SYS_io_setup, 1, &ctx) == 0);
    struct iocb cb; memset(&cb, 0, sizeof(cb)); cb.aio_fildes = (uint32_t)e2[0]; cb.aio_lio_opcode = IOCB_CMD_PREAD;
    cb.aio_buf = (uint64_t)(uintptr_t)buf; cb.aio_nbytes = sizeof(buf); cb.aio_rw_flags = 8 /* RWF_NOWAIT */;
    struct iocb* list[1] = {&cb}; struct io_event done; struct timespec one = {1, 0};
    CHECK(syscall(SYS_io_submit, ctx, 1, list) == 1 && syscall(SYS_io_getevents, ctx, 1, 1, &done, &one) == 1 && done.res == -EAGAIN);
    syscall(SYS_io_destroy, ctx); close(e2[0]); close(e2[1]);
    int us = socket(AF_UNIX, SOCK_STREAM, 0); CHECK(us >= 0); ERR(read(us, buf, 1), EINVAL); close(us);
    int up[2]; CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, up) == 0);   /* SO_RCVTIMEO applied: EAGAIN after ~100 ms */
    struct timeval rt = {0, 100000}; struct timespec r0, r1; CHECK(setsockopt(up[0], SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof(rt)) == 0);
    clock_gettime(CLOCK_MONOTONIC, &r0); ERR(recv(up[0], buf, 1, 0), EAGAIN); clock_gettime(CLOCK_MONOTONIC, &r1);
    long waited = (long)((r1.tv_sec - r0.tv_sec) * 1000 + (r1.tv_nsec - r0.tv_nsec) / 1000000); CHECK(waited >= 80 && waited < 2000);
    close(up[0]); close(up[1]);
    int ls = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7F000001)}; socklen_t sl = sizeof(sa);
    CHECK(ls >= 0 && bind(ls, (struct sockaddr*)&sa, sizeof(sa)) == 0 && listen(ls, 1) == 0 && getsockname(ls, (struct sockaddr*)&sa, &sl) == 0);
    int cs = socket(AF_INET, SOCK_STREAM, 0); CHECK(cs >= 0 && connect(cs, (struct sockaddr*)&sa, sizeof(sa)) == 0);
    int as = accept(ls, NULL, NULL); CHECK(as >= 0);
    CHECK(send(cs, "ab", 2, MSG_MORE) == 2); struct pollfd pf = {as, POLLIN, 0}; CHECK(poll(&pf, 1, 50) == 0);   /* corked (200 ms) */
    CHECK(send(cs, "c", 1, 0) == 1 && recv(as, buf, 3, MSG_WAITALL) == 3 && !memcmp(buf, "abc", 3));
    close(as); close(cs); close(ls);
    struct file_handle* fh = malloc(sizeof(*fh) + 128); int mount_id = 0; CHECK(fh != NULL);
    if (fh) { fh->handle_bytes = 128; CHECK(chdir("/tmp") == 0 && name_to_handle_at(AT_FDCWD, "", fh, &mount_id, AT_EMPTY_PATH) == 0); }
    if (fh && root) {
        int sp[2]; CHECK(pipe(sp) == 0); ERR(open_by_handle_at(sp[0], fh, O_RDONLY), ESTALE);   /* another filesystem's descriptor */
        int back = open_by_handle_at(AT_FDCWD, fh, O_RDONLY); CHECK(back >= 0); if (back >= 0) close(back);
        close(sp[0]); close(sp[1]);
    }
    free(fh); chdir("/");
    struct io_uring_params p; memset(&p, 0, sizeof(p)); p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
    struct ring r; CHECK(ring_init(&r, 4, &p) == 0);
    if (r.fd >= 0) {   /* a completion outside the issuer's io_uring_enter waits for its next GETEVENTS */
        struct __kernel_timespec ts = {0, 20000000}; struct io_uring_sqe* s = get_sqe(&r);
        s->opcode = IORING_OP_TIMEOUT; s->addr = (uint64_t)(uintptr_t)&ts; s->len = 1; s->user_data = 7;
        CHECK(submit(&r) == 1); usleep(100000);
        CHECK(__atomic_load_n(r.cq_tail, __ATOMIC_ACQUIRE) == *r.cq_head && (__atomic_load_n(r.sq_flags, __ATOMIC_ACQUIRE) & IORING_SQ_TASKRUN));
        struct io_uring_cqe c; CHECK(get_cqe(&r, &c, 1000) && c.user_data == 7 && c.res == -ETIME);
        ring_exit(&r);
    }
    memset(&p, 0, sizeof(p)); p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
    if (ring_init(&r, 4, &p) == 0) {   /* poll.t test_missing_events: a multishot poll ready at arm posts at GETEVENTS */
        int sv[2]; CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        struct io_uring_sqe* s = get_sqe(&r); memset(s, 0, sizeof(*s));
        s->opcode = IORING_OP_POLL_ADD; s->fd = sv[0]; s->poll32_events = POLLIN | POLLOUT; s->len = IORING_POLL_ADD_MULTI; s->user_data = 8;
        CHECK(submit(&r) == 1 && __atomic_load_n(r.cq_tail, __ATOMIC_ACQUIRE) == *r.cq_head);   /* writable at arm: not posted yet */
        CHECK(write(sv[1], "x", 1) == 1);
        unsigned seen = 0; struct io_uring_cqe c;
        for (int i = 0; i < 4 && get_cqe(&r, &c, i ? 0 : 1000); i++) if (c.user_data == 8) seen |= (unsigned)c.res;
        CHECK((seen & (POLLIN | POLLOUT)) == (POLLIN | POLLOUT));
        ring_exit(&r); close(sv[0]); close(sv[1]);
    }
    pid_t self = fork();
    if (!self) {   /* poll.t test_self_poll: 1024 polls on the ring's own fd fire at once, then exit with them pinning it */
        struct ring sr; if (ring_init(&sr, 256, NULL) || sr.fd < 0) _exit(2);
        for (int k = 0; k < 4; k++) {
            for (int i = 0; i < 256; i++) { struct io_uring_sqe* s = get_sqe(&sr); if (!s) _exit(3); prep(s, IORING_OP_POLL_ADD, sr.fd, NULL, 0, 0, 1); s->poll32_events = POLLIN; }
            if (submit(&sr) != 256) _exit(4);
        }
        struct io_uring_sqe* s = get_sqe(&sr); prep(s, IORING_OP_NOP, -1, NULL, 0, 0, 2);
        struct io_uring_cqe c; if (submit(&sr) != 1 || !get_cqe(&sr, &c, 1000)) _exit(5);
        close(sr.fd); _exit(0);   /* the polls' pins keep the ring until the exit cancels them */
    }
    struct timespec s0, s1; clock_gettime(CLOCK_MONOTONIC, &s0); int sst = -1;
    CHECK(self > 0 && waitpid(self, &sst, 0) == self && WIFEXITED(sst) && WEXITSTATUS(sst) == 0);
    clock_gettime(CLOCK_MONOTONIC, &s1); CHECK(s1.tv_sec - s0.tv_sec < 10);
    if (root) {
        const char* d = "/tmp/abi3b-poll"; mkdir(d, 0755);
        int mfd = open("/proc/self/mounts", O_RDONLY), ep = epoll_create1(0), st = open("/proc/self/status", O_RDONLY);
        struct epoll_event ee = {.events = EPOLLPRI, .data.fd = mfd}, out;
        CHECK(mfd >= 0 && ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, mfd, &ee) == 0 && epoll_wait(ep, &out, 1, 0) == 0);
        ERR(epoll_ctl(ep, EPOLL_CTL_ADD, st, &ee), EPERM);   /* other proc files stay unpollable */
        CHECK(a3_volume(d, 0) == 0 && epoll_wait(ep, &out, 1, 1000) == 1 && (out.events & EPOLLPRI));
        char rb[4096]; lseek(mfd, 0, SEEK_SET); while (read(mfd, rb, sizeof(rb)) > 0) {}
        CHECK(epoll_wait(ep, &out, 1, 0) == 0);                                  /* a read clears it */
        CHECK(a3_umount(d) == 0 && epoll_wait(ep, &out, 1, 1000) == 1 && (out.events & EPOLLPRI));
        close(st); close(ep); close(mfd); CHECK(a3_volume_gone(d)); rmdir(d);
    }
    PASS("abi3b io: O_DIRECT pipe packets, splice/vmsplice, aio RWF_NOWAIT, unix recv, MSG_MORE cork, handles, DEFER_TASKRUN (+ poll at arm), self-polls, mounts EPOLLPRI");
}

/* ---- io_uring and sockets (liburing 2.15): futex waits queued at submission (futex.t test_order), recvmsg with a
 * provided buffer (send_recvmsg), MSG_WAITALL per socket type (recv-msgall*), waitid + link timeout (waitid.t),
 * SO_PEERNAME (socket-getsetsock-cmd), SIOCINQ + SIOCOUTQ on loopback TCP (socket-io-cmd), shutdown of a connect in
 * progress (conn-unreach) ---- */
static void abi3b_uring(void) {
    struct ring r; struct io_uring_cqe c; struct io_uring_sqe* s; CHECK(ring_init(&r, 16, NULL) == 0);
    if (r.fd < 0) return;
    static uint32_t word; word = 0;
    for (int i = 1; i <= 2; i++) { s = get_sqe(&r); prep(s, IORING_OP_FUTEX_WAIT, 2 | 128, &word, 0, 0, (uint64_t)i); s->addr3 = 0xFFFFFFFFU; }
    CHECK(submit(&r) == 2);
    word = 1; s = get_sqe(&r); prep(s, IORING_OP_FUTEX_WAKE, 2 | 128, &word, 0, 1, 100); s->addr3 = 0xFFFFFFFFU;
    CHECK(submit(&r) == 1);
    int seen1 = 0, seen100 = 0;
    for (int i = 0; i < 2; i++) if (get_cqe(&r, &c, 1000)) { if (c.user_data == 1 && c.res == 0) seen1++; if (c.user_data == 100 && c.res == 1) seen100++; }
    CHECK(seen1 == 1 && seen100 == 1 && !get_cqe(&r, &c, 0));   /* the second wait stays queued */
    struct io_uring_sync_cancel_reg reg; memset(&reg, 0, sizeof(reg)); reg.addr = 2; reg.timeout.tv_sec = -1; reg.timeout.tv_nsec = -1;
    CHECK(uring_register(r.fd, IORING_REGISTER_SYNC_CANCEL, &reg, 1) == 1);
    CHECK(get_cqe(&r, &c, 1000) && c.user_data == 2 && c.res == -ECANCELED);   /* the cancelled wait's own CQE */
    pid_t pid = fork(); if (!pid) { usleep(300000); _exit(0); }
    siginfo_t si; struct __kernel_timespec lts; ts_ms(&lts, 100);
    s = get_sqe(&r); prep(s, IORING_OP_WAITID, pid, NULL, P_PID, 0, 1); s->file_index = WEXITED; s->addr2 = (uint64_t)(uintptr_t)&si; s->flags = IOSQE_IO_LINK;
    s = get_sqe(&r); prep(s, IORING_OP_LINK_TIMEOUT, -1, &lts, 1, 0, 2);
    CHECK(submit(&r) == 2);
    int ok = 0; struct timespec w0, w1; clock_gettime(CLOCK_MONOTONIC, &w0);
    for (int i = 0; i < 2; i++) if (get_cqe(&r, &c, 6000)) {
        clock_gettime(CLOCK_MONOTONIC, &w1);
        printf("[64] ABI3B uring waitid cqe ud=%llu res=%d after %ld ms\n", (unsigned long long)c.user_data, c.res, (long)((w1.tv_sec - w0.tv_sec) * 1000 + (w1.tv_nsec - w0.tv_nsec) / 1000000)); fflush(stdout);
        if (c.user_data == 1 && c.res == -ECANCELED) ok++; if (c.user_data == 2 && c.res == 1) ok++;
    }
    CHECK(ok == 2); waitpid(pid, NULL, 0);
    siginfo_t none; memset(&none, 0, sizeof(none));   /* P_ALL ignores the id (liburing waitid.t passes -1) */
    long waited = syscall(SYS_waitid, P_ALL, -1, &none, WEXITED | WNOHANG | WNOWAIT, NULL); CHECK(waited == 0 || errno == ECHILD);
    int u1 = socket(AF_INET, SOCK_DGRAM, 0), u2 = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ua = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7F000001)}; socklen_t ul = sizeof(ua);
    CHECK(u1 >= 0 && u2 >= 0 && bind(u1, (struct sockaddr*)&ua, sizeof(ua)) == 0 && getsockname(u1, (struct sockaddr*)&ua, &ul) == 0);
    static char pool[4][64]; s = get_sqe(&r); prep(s, IORING_OP_PROVIDE_BUFFERS, 4, pool, 64, 0, 10); s->buf_group = 9;
    CHECK(submit(&r) == 1 && get_cqe(&r, &c, 1000) && c.res == 0);
    struct iovec cap = {NULL, 32}; struct msghdr mh; memset(&mh, 0, sizeof(mh)); mh.msg_iov = &cap; mh.msg_iovlen = 1;
    s = get_sqe(&r); prep(s, IORING_OP_RECVMSG, u1, &mh, 1, 0, 11); s->flags = IOSQE_BUFFER_SELECT; s->buf_group = 9;
    CHECK(submit(&r) == 1);
    memset(&mh, 0xEE, sizeof(mh));   /* the kernel read it at submission */
    CHECK(sendto(u2, "datagram-one-of-many-bytes-here-and-more", 40, 0, (struct sockaddr*)&ua, sizeof(ua)) == 40);
    CHECK(get_cqe(&r, &c, 1000) && c.user_data == 11 && c.res == 32 && (c.flags & IORING_CQE_F_BUFFER) && !memcmp(pool[c.flags >> 16], "datagram", 8));
    char db[512]; CHECK(sendto(u2, db, 100, 0, (struct sockaddr*)&ua, sizeof(ua)) == 100 && sendto(u2, db, 100, 0, (struct sockaddr*)&ua, sizeof(ua)) == 100);
    s = get_sqe(&r); prep(s, IORING_OP_RECV, u1, db, sizeof(db), 0, 12); s->msg_flags = MSG_WAITALL;
    CHECK(submit(&r) == 1 && get_cqe(&r, &c, 1000) && c.res == 100);   /* a datagram is one message, WAITALL or not */
    CHECK(recv(u1, db, sizeof(db), 0) == 100 && sendto(u2, db, 77, 0, (struct sockaddr*)&ua, sizeof(ua)) == 77);   /* (the second 100 first) */
    int pending = -1; CHECK(ioctl(u1, FIONREAD, &pending) == 0 && pending == 77);   /* the loopback datagram delivered first */
    close(u1); close(u2);
    int ls = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7F000001)}; socklen_t sl = sizeof(sa);
    CHECK(ls >= 0 && bind(ls, (struct sockaddr*)&sa, sizeof(sa)) == 0 && listen(ls, 1) == 0 && getsockname(ls, (struct sockaddr*)&sa, &sl) == 0);
    int cs = socket(AF_INET, SOCK_STREAM, 0); CHECK(cs >= 0 && connect(cs, (struct sockaddr*)&sa, sizeof(sa)) == 0);
    int as = accept(ls, NULL, NULL); CHECK(as >= 0);
    struct sockaddr_in peer; socklen_t pl = sizeof(peer); CHECK(getsockopt(cs, SOL_SOCKET, SO_PEERNAME, &peer, &pl) == 0 && peer.sin_family == AF_INET && peer.sin_port == sa.sin_port);
    int uto = 1234, back = 0; socklen_t bl = sizeof(back);   /* TCP_USER_TIMEOUT / TCP_SYNCNT kept (socket-getsetsock-cmd) */
    CHECK(setsockopt(as, IPPROTO_TCP, TCP_USER_TIMEOUT, &uto, sizeof(uto)) == 0 && getsockopt(as, IPPROTO_TCP, TCP_USER_TIMEOUT, &back, &bl) == 0 && back == 1234);
    bl = sizeof(back); CHECK(getsockopt(cs, IPPROTO_TCP, TCP_SYNCNT, &back, &bl) == 0 && back == 6);
    uto = 0; ERR(setsockopt(cs, IPPROTO_TCP, TCP_SYNCNT, &uto, sizeof(uto)), EINVAL);
    CHECK(write(cs, "123456789", 9) == 9);
    int inq = -1, outq = -1; CHECK(ioctl(as, FIONREAD, &inq) == 0 && ioctl(cs, TIOCOUTQ, &outq) == 0 && inq + outq == 9);
    struct iovec parts = {db, 18}; memset(&mh, 0, sizeof(mh)); mh.msg_iov = &parts; mh.msg_iovlen = 1;
    s = get_sqe(&r); prep(s, IORING_OP_RECVMSG, as, &mh, 1, 0, 13); s->msg_flags = MSG_WAITALL;
    CHECK(submit(&r) == 1); usleep(20000); CHECK(write(cs, "abcdefghi", 9) == 9);
    CHECK(get_cqe(&r, &c, 1000) && c.user_data == 13 && c.res == 18 && !memcmp(db, "123456789abcdefghi", 18));   /* stream recvmsg gathers */
    close(as); close(cs); close(ls);
    int nb = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0); struct sockaddr_in far = {.sin_family = AF_INET, .sin_port = htons(12345), .sin_addr.s_addr = htonl(0xAC1F0505)};
    if (nb >= 0 && connect(nb, (struct sockaddr*)&far, sizeof(far)) == -1 && errno == EINPROGRESS) {   /* (no route at all: nothing to test) */
        int err = 0; socklen_t el = sizeof(err);
        CHECK(shutdown(nb, SHUT_RDWR) == 0 && getsockopt(nb, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == ECONNRESET);
        ERR(connect(nb, (struct sockaddr*)&far, sizeof(far)), ECONNRESET);   /* the connect still reports the reset */
    }
    if (nb >= 0) close(nb);
    ring_exit(&r);
    PASS("abi3b uring: futex waits queued at submission, recvmsg provided buffers, WAITALL per socket type, waitid link timeout, P_ALL id, UDP FIONREAD, SO_PEERNAME, TCP_USER_TIMEOUT, SIOCINQ+SIOCOUTQ, connect reset");
}

/* ---- tasks: PR_SET_TSC (prctl10), user/system time (times03), RLIMIT_CPU (setrlimit06), SCHED_DEADLINE
 * (sched_setattr01, root), nsfs ioctl ---- */
static void abi3b_sched(bool root) {
    for (int mode = 1; mode <= 2; mode++) {   /* PR_TSC_ENABLE: rdtsc works; PR_TSC_SIGSEGV: it is SIGSEGV */
        pid_t pid = fork();
        if (!pid) {
            int got = 0; if (prctl(26, mode, 0, 0, 0) || prctl(25, &got, 0, 0, 0) || got != mode) _exit(2);
            unsigned lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); (void)lo; (void)hi; _exit(0);
        }
        int status = 0; CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
        if (mode == 2) CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV); else CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    pid_t pid = fork();
    if (!pid) {   /* 400 ms of system calls: system time shows */
        struct timespec s, e; clock_gettime(CLOCK_MONOTONIC, &s);
        do { for (int i = 0; i < 200; i++) syscall(SYS_getppid); clock_gettime(CLOCK_MONOTONIC, &e); }
        while ((e.tv_sec - s.tv_sec) * 1000 + (e.tv_nsec - s.tv_nsec) / 1000000 < 400);
        struct tms t; times(&t); struct rusage ru; getrusage(RUSAGE_SELF, &ru);
        _exit(t.tms_stime > 0 && (ru.ru_stime.tv_sec || ru.ru_stime.tv_usec) ? 0 : 1);
    }
    int status = 0; CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    struct tms mine; times(&mine); CHECK(mine.tms_cstime > 0);
    a3_shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); CHECK(a3_shared != MAP_FAILED);
    if (a3_shared != MAP_FAILED) {
        a3_shared[0] = 0; pid = fork();
        if (!pid) {   /* soft 1 s: SIGXCPU, hard 2 s: SIGKILL (alarm: no hang if neither comes) */
            signal(SIGXCPU, a3_xcpu); struct rlimit rl = {1, 2}; alarm(10);
            if (setrlimit(RLIMIT_CPU, &rl)) _exit(2);
            for (;;) __asm__ volatile("" ::: "memory");
        }
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL && a3_shared[0] == SIGXCPU);
        munmap((void*)a3_shared, 4096);
    }
    int ns = open("/proc/self/ns/mnt", O_RDONLY); CHECK(ns >= 0 && ioctl(ns, 0xB703 /* NS_GET_NSTYPE */) == 0x20000 /* CLONE_NEWNS */); if (ns >= 0) close(ns);
    if (root) {
        struct { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t priority; uint64_t runtime, deadline, period; } at, back;
        memset(&at, 0, sizeof(at)); at.size = sizeof(at); at.policy = 6; at.runtime = 10000000; at.deadline = 30000000; at.period = 30000000;
        CHECK(syscall(SYS_sched_setattr, 0, &at, 0) == 0 && sched_getscheduler(0) == 6);
        memset(&back, 0, sizeof(back));
        CHECK(syscall(SYS_sched_getattr, 0, &back, sizeof(back), 0) == 0 && back.policy == 6 && back.runtime == 10000000 && back.deadline == 30000000 && back.period == 30000000);
        memset(&at, 0, sizeof(at)); at.size = sizeof(at);
        CHECK(syscall(SYS_sched_setattr, 0, &at, 0) == 0 && sched_getscheduler(0) == 0);
    }
    PASS("abi3b sched: PR_SET_TSC, user/system time, RLIMIT_CPU, nsfs ioctl, SCHED_DEADLINE");
}

/* ---- filesystems (root): renameat2 EXCHANGE/WHITEOUT on tmpfs and an ext4 /tmp, tmpfs size= counts held pages ---- */
static void abi3b_fs(void) {
    const char* d = "/tmp/abi3b-fs"; mkdir(d, 0755);
    for (int pass = a3_tmpfs ? 0 : 1; pass < 2; pass++) {
        if (pass == 0) CHECK(a3_mount("abi3b", d, "tmpfs", 0, "") == 0);
        else if (!a3_ext4("/tmp")) break;   /* the ext4 root (a FAT root has no RENAME_EXCHANGE) */
        char x[96], y[96], g[96]; snprintf(x, sizeof(x), "%s/x", d); snprintf(y, sizeof(y), "%s/y", d); snprintf(g, sizeof(g), "%s/g", d);
        int f = open(x, O_CREAT | O_WRONLY | O_TRUNC, 0644); CHECK(f >= 0 && write(f, "X", 1) == 1); if (f >= 0) close(f);
        f = open(y, O_CREAT | O_WRONLY | O_TRUNC, 0644); CHECK(f >= 0 && write(f, "Y", 1) == 1); if (f >= 0) close(f);
        CHECK(syscall(SYS_renameat2, AT_FDCWD, x, AT_FDCWD, y, 2 /* RENAME_EXCHANGE */) == 0);
        char c = 0; f = open(x, O_RDONLY); CHECK(f >= 0 && read(f, &c, 1) == 1 && c == 'Y'); if (f >= 0) close(f);
        CHECK(syscall(SYS_renameat2, AT_FDCWD, x, AT_FDCWD, g, 4 /* RENAME_WHITEOUT */) == 0);
        struct stat st; CHECK(lstat(x, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == 0);   /* the whiteout */
        unlink(x); unlink(y); unlink(g);
        if (pass == 0) CHECK(a3_umount(d) == 0);
    }
    if (a3_tmpfs) {
    CHECK(a3_mount("abi3b", d, "tmpfs", 0, "size=64k") == 0);
    char s[96], full[96]; snprintf(s, sizeof(s), "%s/sparse", d); snprintf(full, sizeof(full), "%s/full", d);
    int sp = open(s, O_CREAT | O_RDWR, 0644); CHECK(sp >= 0 && ftruncate(sp, 1 << 30) == 0 && pwrite(sp, "x", 1, 512 << 20) == 1);   /* a hole costs nothing */
    CHECK(lseek(sp, 0, SEEK_DATA) == (off_t)(512 << 20) && lseek(sp, 0, SEEK_HOLE) == 0);
    int fl = open(full, O_CREAT | O_RDWR, 0644); char block[4096]; memset(block, 'f', sizeof(block)); int pages = 0;
    while (pages < 64 && write(fl, block, sizeof(block)) == (ssize_t)sizeof(block)) pages++;
    CHECK(errno == ENOSPC && pages >= 12 && pages < 16);
    CHECK(fallocate(fl, 3 /* PUNCH_HOLE | KEEP_SIZE */, 0, 4096) == 0 && pwrite(fl, block, 4096, (off_t)pages * 4096) == 4096);   /* a punched page is given back */
    close(fl); close(sp); unlink(full); unlink(s);
    CHECK(a3_umount(d) == 0);
    }
    const char* da = "/tmp/abi3b-fs-a"; mkdir(da, 0755);   /* move_mount(MOVE_MOUNT_BENEATH): below the top mount (move_mount03) */
    CHECK(a3_volume(da, 0) == 0 && a3_volume(d, 0) == 0);
    char fa[96], fb[96]; snprintf(fa, sizeof(fa), "%s/A", da); snprintf(fb, sizeof(fb), "%s/B", d);
    int t = open(fa, O_CREAT | O_WRONLY, 0644); if (t >= 0) close(t); t = open(fb, O_CREAT | O_WRONLY, 0644); if (t >= 0) close(t);
    int tree = (int)syscall(428 /* open_tree */, AT_FDCWD, da, 1 /* OPEN_TREE_CLONE */ | O_CLOEXEC), to = open(d, O_PATH | O_NOFOLLOW);
    CHECK(tree >= 0 && to >= 0 && syscall(429 /* move_mount */, tree, "", to, "", 0x200 | 4 | 0x40) == 0);
    if (tree >= 0) close(tree); if (to >= 0) close(to);
    snprintf(fa, sizeof(fa), "%s/A", d);
    CHECK(access(fb, F_OK) == 0); ERR(access(fa, F_OK), ENOENT);              /* the top mount still shows */
    CHECK(unlink(fb) == 0 && a3_umount(d) == 0 && access(fa, F_OK) == 0);      /* then the one beneath */
    CHECK(unlink(fa) == 0 && a3_umount(d) == 0 && a3_umount(da) == 0); CHECK(a3_volume_gone(d) && a3_volume_gone(da)); rmdir(da);
    for (int pass = a3_tmpfs ? 0 : 1; pass < 2; pass++) {   /* FS_IOC_GETFLAGS/SETFLAGS: immutable and append-only (unlink09, setxattr03, statx04) */
        if (pass == 0) CHECK(a3_mount("abi3b", d, "tmpfs", 0, "") == 0);
        else if (!a3_ext4("/tmp")) break;
        char p[96]; snprintf(p, sizeof(p), "%s/flagged", d);
        int f = open(p, O_CREAT | O_RDWR, 0644), flags = 0; CHECK(f >= 0 && write(f, "keep", 4) == 4 && ioctl(f, FS_IOC_GETFLAGS, &flags) == 0);
        int immutable = flags | FS_IMMUTABLE_FL; struct stat kept;
        CHECK(ioctl(f, FS_IOC_SETFLAGS, &immutable) == 0 && fstat(f, &kept) == 0 && kept.st_size == 4);   /* (setting flags never truncates) */
        ERR(unlink(p), EPERM); ERR(open(p, O_WRONLY), EPERM); ERR(truncate(p, 0), EPERM); ERR(chmod(p, 0600), EPERM);
        ERR(setxattr(p, "user.abi3b", "v", 1, 0), EPERM);
        struct statx sx; CHECK(statx(AT_FDCWD, p, 0, STATX_BASIC_STATS, &sx) == 0 && (sx.stx_attributes_mask & STATX_ATTR_IMMUTABLE) && (sx.stx_attributes & STATX_ATTR_IMMUTABLE));
        int append = flags | FS_APPEND_FL; CHECK(ioctl(f, FS_IOC_SETFLAGS, &append) == 0);
        ERR(open(p, O_WRONLY), EPERM); int a = open(p, O_WRONLY | O_APPEND); CHECK(a >= 0); if (a >= 0) close(a); ERR(unlink(p), EPERM);
        CHECK(ioctl(f, FS_IOC_SETFLAGS, &flags) == 0); close(f);
        char d2[96]; snprintf(d2, sizeof(d2), "%s/flagdir", d); CHECK(mkdir(d2, 0755) == 0);   /* a directory takes flags too (statx08) */
        int dd = open(d2, O_RDONLY | O_DIRECTORY), dflags = 0; CHECK(dd >= 0 && ioctl(dd, FS_IOC_GETFLAGS, &dflags) == 0);
        int dimm = dflags | FS_IMMUTABLE_FL; CHECK(ioctl(dd, FS_IOC_SETFLAGS, &dimm) == 0); ERR(rmdir(d2), EPERM);
        CHECK(ioctl(dd, FS_IOC_SETFLAGS, &dflags) == 0); if (dd >= 0) close(dd); CHECK(rmdir(d2) == 0);
        CHECK(unlink(p) == 0);
        if (pass == 0) CHECK(a3_umount(d) == 0);
    }
    rmdir(d);
    PASS("abi3b fs: renameat2 EXCHANGE/WHITEOUT (tmpfs, ext4), tmpfs size= by held pages, SEEK_DATA/HOLE, MOVE_MOUNT_BENEATH, inode flags");
}
static void test_abi3b(bool root) {
    if (root) {   /* does this kernel mount a tmpfs? */
        const char* d = "/tmp/abi3b-probe"; mkdir(d, 0755); a3_tmpfs = a3_mount("abi3b", d, "tmpfs", 0, "") == 0;
        if (a3_tmpfs) CHECK(a3_umount(d) == 0); else printf("[64] KABI3 abi3b: no tmpfs in this kernel, bind mounts instead\n");
        rmdir(d); fflush(stdout);
    }
    abi3b_path_max();
    abi3b_bpf(root);
    abi3b_memory();
    abi3b_io(root);
    abi3b_uring();
    abi3b_sched(root);
    if (root) { abi3b_mounts(); abi3b_fs(); }
}
