/* Fuzz campaign driver (stab3, wave 3): /sbin/init of tests/test_x64_fuzz.py. Configuration in /nexus/fuzz.conf
 * (key=value lines): mode=trinity|struct|fsimg, seconds=N, uid=N (0 = root), children=N, seed=N, args=... (extra
 * trinity arguments), images=DIR (fsimg). Console lines: "FUZZ ..." (progress, "FUZZ DONE execs=N"), and per finding
 * "FUZZ HANG ..." / "FUZZ CHILD ...". Kernel crashes show up on the console as KERNEL_FAULT / KDEBUG / WATCHDOG lines.
 *   trinity  runs /usr/bin/trinity (Debian trixie, pinned in fuzz-lock.json) as `uid` in /tmp/fz for `seconds`
 *   struct   NexusOS-specific interfaces with structured random input, `children` processes, each round a fresh child:
 *            the kernel ELF loader on damaged static/dynamic executables,
 *            netlink (route, netfilter/nftables batches, generic + nl80211), ioctls of /dev/dri, /dev/snd, /dev/video0,
 *            /dev/input/event*, /dev/uinput, /dev/mapper/control, /dev/loop*, /dev/net/tun, /dev/rtc0, ptys,
 *            AF_UNIX SCM_RIGHTS (cycles, truncation), ptrace, seccomp / classic BPF socket filters / Landlock
 *   fsimg    every image in `images`: damaged copies (seeded byte/bit/range corruption of the metadata area) attached
 *            with LOOP_CONFIGURE + LO_FLAGS_PARTSCAN (partition tables, fsprobe), mounted read-write as their type
 *            (vfat, exfat, iso9660 by name), walked (readdir, stat, read, readlink), written, unmounted, detached */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/filter.h>
#include <linux/loop.h>
#include <linux/netlink.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char mode[32] = "struct", args[512] = "", images[256] = "/fuzz-images";
static unsigned seconds = 60, uid = 1000, children = 2, seed = 1;
static volatile uint64_t* execs;   /* shared counter (MAP_SHARED) */
static uint64_t rng;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static uint64_t below(uint64_t n) { return n ? next() % n : 0; }
static void count(void) { __atomic_fetch_add(execs, 1, __ATOMIC_RELAXED); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void load_config(void) {
    FILE* f = fopen("/nexus/fuzz.conf", "r"); if (!f) return;
    char line[600];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;   /* stab3 r2: CRLF too (a conf written on Windows) */
        char* eq = strchr(line, '='); if (!eq) continue; *eq = 0; const char* v = eq + 1;
        if (!strcmp(line, "mode")) snprintf(mode, sizeof(mode), "%s", v);
        else if (!strcmp(line, "seconds")) seconds = (unsigned)atoi(v);
        else if (!strcmp(line, "uid")) uid = (unsigned)atoi(v);
        else if (!strcmp(line, "children")) children = (unsigned)atoi(v);
        else if (!strcmp(line, "seed")) seed = (unsigned)atoi(v);
        else if (!strcmp(line, "args")) snprintf(args, sizeof(args), "%s", v);
        else if (!strcmp(line, "images")) snprintf(images, sizeof(images), "%s", v);
    }
    fclose(f);
}
static void drop(void) {
    if (!uid) return;
    setgroups(0, NULL);
    if (setgid(uid) || setuid(uid)) { printf("FUZZ FAIL cannot drop to uid %u\n", uid); _exit(2); }
}

/* ---- trinity ---- */
/* Where every process is (state, system call, kernel stack): printed with a hang, which says nothing by itself. */
static void report_tasks(void) {
    static const char* const parts[] = {"stat", "syscall", "kstack"};
    DIR* d = opendir("/proc"); struct dirent* e;
    while (d && (e = readdir(d))) {
        int pid = atoi(e->d_name); if (pid < 2) continue;
        printf("FUZZ TASK");
        for (int i = 0; i < 3; i++) {
            char path[64], text[640]; snprintf(path, sizeof(path), "/proc/%d/%s", pid, parts[i]);
            int fd = open(path, O_RDONLY); ssize_t got = fd < 0 ? 0 : read(fd, text, sizeof(text) - 1); if (fd >= 0) close(fd);
            text[got > 0 ? got : 0] = 0; for (char* c = text; *c; c++) if (*c == '\n') *c = ' ';
            printf(" %s=[%s]", parts[i], text);
        }
        printf("\n");
    }
    if (d) closedir(d);
    fflush(stdout);
}
static int run_trinity(void) {
    mkdir("/tmp", 01777); mkdir("/tmp/fz", 0777); chmod("/tmp/fz", 0777);
    char seedtext[24]; snprintf(seedtext, sizeof(seedtext), "%u", seed);
    char childtext[24]; snprintf(childtext, sizeof(childtext), "%u", children);
    char* argv[64]; int n = 0;
    argv[n++] = "/usr/bin/trinity"; argv[n++] = "-q"; argv[n++] = "-s"; argv[n++] = seedtext; argv[n++] = "-C"; argv[n++] = childtext;
    argv[n++] = "-l"; argv[n++] = "off";
    if (!uid) argv[n++] = "--dangerous";
    static char extra[512]; snprintf(extra, sizeof(extra), "%s", args);
    for (char* tok = strtok(extra, " "); tok && n < 60; tok = strtok(NULL, " ")) argv[n++] = tok;
    argv[n] = NULL;
    printf("FUZZ trinity uid=%u seed=%u children=%u args=%s\n", uid, seed, children, args); fflush(stdout);
    pid_t pid = fork();
    if (!pid) { setsid(); if (chdir("/tmp/fz")) _exit(3); drop(); execv(argv[0], argv); printf("FUZZ FAIL exec trinity errno=%d\n", errno); _exit(127); }
    double start = now(); int status = 0; pid_t done = 0;
    while ((done = waitpid(pid, &status, WNOHANG)) == 0 && now() - start < seconds) {
        sleep(5);
        static double last; if (now() - last >= 60) { last = now(); printf("FUZZ ALIVE t=%.0f\n", now() - start); fflush(stdout); }
    }
    if (!done) {
        kill(-pid, SIGINT); for (int i = 0; i < 40 && !(done = waitpid(pid, &status, WNOHANG)); i++) usleep(500000);
        if (!done) { printf("FUZZ HANG trinity did not stop on SIGINT\n"); report_tasks(); kill(-pid, SIGKILL); waitpid(pid, &status, 0); }
    } else printf("FUZZ trinity exited early status=%#x\n", status);
    kill(-pid, SIGKILL);
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    printf("FUZZ DONE mode=trinity seconds=%.0f\n", now() - start); fflush(stdout);
    return 0;
}

/* ---- structured fuzzing ---- */
static uint8_t* pool;   /* 64 KiB of mutable bytes for buffers */
static void fill(void* p, size_t n) { uint8_t* b = p; for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(below(4) ? next() : below(2) ? 0 : 0xFF); }
static uint64_t interesting(void) {
    static const uint64_t v[] = {0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 63, 64, 127, 128, 255, 256, 511, 512, 1023, 1024, 4095, 4096, 4097, 65535, 65536,
        0x7fffffff, 0x80000000, 0xffffffff, 0x100000000ULL, 0x7fffffffffffffffULL, 0x8000000000000000ULL, ~0ULL, ~0ULL - 1};
    return below(3) ? v[below(sizeof(v) / sizeof(v[0]))] : next();
}
static uint64_t pointer(void) {
    switch (below(8)) {
    case 0: return 0;
    case 1: return 0xffff800000000000ULL + below(1ULL << 30);   /* kernel direct map */
    case 2: return 0xffffffff80100000ULL + below(1 << 22);       /* kernel image */
    case 3: return (uint64_t)pool + 65536 - below(64);           /* straddles the end of the pool */
    case 4: return 0x1000 + below(0x10000);                      /* unmapped low memory */
    default: return (uint64_t)pool + below(65536 - 4096);
    }
}
/* netlink: a message of random type/flags with a chain of random (sometimes nested, sometimes malformed) attributes */
static size_t nl_build(uint8_t* buf, size_t cap, uint16_t type, uint16_t flags, unsigned header) {
    size_t at = sizeof(struct nlmsghdr) + header;
    if (at > cap) return 0;
    fill(buf + sizeof(struct nlmsghdr), header);
    unsigned attrs = (unsigned)below(12);
    for (unsigned i = 0; i < attrs && at + 4 < cap; i++) {
        size_t len = below(4) ? 4 + below(64) : below(4) ? 4 + below(600) : interesting() & 0xffff;
        size_t room = cap - at; if (len > room && below(4)) len = room;
        uint16_t nla_len = (uint16_t)len, nla_type = (uint16_t)(below(3) ? below(32) : below(2) ? (below(32) | 0x8000) : next());
        memcpy(buf + at, &nla_len, 2); memcpy(buf + at + 2, &nla_type, 2);
        size_t payload = len > 4 ? len - 4 : 0; if (at + 4 + payload > cap) payload = cap - at - 4;
        fill(buf + at + 4, payload);
        if (below(4) == 0 && payload >= 8) { uint16_t inner = (uint16_t)(4 + below(payload - 3)); memcpy(buf + at + 4, &inner, 2); }   /* nested */
        at += 4 + ((payload + 3) & ~3UL); if (at > cap) at = cap;
    }
    struct nlmsghdr* h = (struct nlmsghdr*)buf;
    h->nlmsg_len = (uint32_t)(below(16) ? at : below(2) ? at + below(64) : below(at + 1)); h->nlmsg_type = type; h->nlmsg_flags = flags;
    h->nlmsg_seq = (uint32_t)next(); h->nlmsg_pid = below(8) ? 0 : (uint32_t)next();
    return at;
}
static void fuzz_netlink(void) {
    static const int protocols[] = {0 /* ROUTE */, 12 /* NETFILTER */, 16 /* GENERIC */, 15 /* KOBJECT_UEVENT */, 9 /* AUDIT */, 4 /* SOCK_DIAG */, 6 /* XFRM */};
    int protocol = protocols[below(sizeof(protocols) / sizeof(protocols[0]))];
    int fd = socket(AF_NETLINK, SOCK_RAW | (below(2) ? SOCK_NONBLOCK : 0), protocol); count();
    if (fd < 0) return;
    struct sockaddr_nl sa = {.nl_family = AF_NETLINK, .nl_groups = below(4) ? 0 : (uint32_t)next()};
    if (below(3) == 0) { bind(fd, (struct sockaddr*)&sa, sizeof(sa)); count(); }
    if (below(4) == 0) { int v = (int)interesting(); setsockopt(fd, 270 /* SOL_NETLINK */, (int)below(16), &v, sizeof(v)); count(); }
    uint8_t buf[4096];
    for (unsigned round = 0; round < 1 + below(20); round++) {
        size_t len; uint16_t type, flags = (uint16_t)(1 | (below(2) ? 0x300 /* DUMP */ : 0) | (below(2) ? 0x400 | 0x200 : 0) | (below(8) ? 0 : next()));
        if (protocol == 12) {   /* nfnetlink: subsystem 10 (nftables) mostly, in a batch */
            type = (uint16_t)((below(4) ? 10 : below(16)) << 8 | below(40));
            size_t at = 0;
            struct nlmsghdr* b = (struct nlmsghdr*)buf; memset(buf, 0, 20); b->nlmsg_len = 20; b->nlmsg_type = 0x10 /* BATCH_BEGIN */; b->nlmsg_flags = 1;
            buf[16] = (uint8_t)below(3); buf[18] = 10; at = 20;
            for (unsigned k = 0; k < 1 + below(6) && at < sizeof(buf) - 600; k++) {
                size_t n = nl_build(buf + at, 600, type, flags, 4); buf[at + 16] = (uint8_t)(below(4) ? 2 : below(13)); at += (n + 3) & ~3UL;
                type = (uint16_t)(10 << 8 | below(40));
            }
            if (below(4)) { struct nlmsghdr* e = (struct nlmsghdr*)(buf + at); memset(e, 0, 20); e->nlmsg_len = 20; e->nlmsg_type = 0x11 /* BATCH_END */; e->nlmsg_flags = 1; at += 20; }
            len = at;
        } else if (protocol == 16) {   /* genetlink: the controller or a random family, cmd + version header */
            type = (uint16_t)(below(3) ? 0x10 /* GENL_ID_CTRL */ : 0x10 + below(64));
            len = nl_build(buf, sizeof(buf), type, flags, 4); buf[16] = (uint8_t)below(64); buf[17] = (uint8_t)below(3);
        } else {
            type = (uint16_t)(below(8) ? 16 + below(100) : next());   /* RTM_* 16..115 */
            len = nl_build(buf, sizeof(buf), type, flags, protocol == 0 ? 16 : (unsigned)below(64));
        }
        struct iovec iov = {buf, len}; struct msghdr m = {.msg_name = &sa, .msg_namelen = sizeof(sa), .msg_iov = &iov, .msg_iovlen = 1};
        sa.nl_groups = 0; sa.nl_pid = below(8) ? 0 : (uint32_t)next();
        sendmsg(fd, &m, MSG_DONTWAIT); count();
        for (int k = 0; k < 8; k++) { uint8_t r[8192]; if (recv(fd, r, below(4) ? sizeof(r) : below(64), MSG_DONTWAIT | (below(4) ? 0 : MSG_TRUNC | MSG_PEEK)) <= 0) break; count(); }
    }
    close(fd);
}
static const char* const nodes[] = {"/dev/dri/card0", "/dev/dri/renderD128", "/dev/snd/controlC0", "/dev/snd/pcmC0D0p", "/dev/snd/pcmC0D0c",
    "/dev/snd/timer", "/dev/snd/seq", "/dev/video0", "/dev/input/event0", "/dev/input/event1", "/dev/input/event2", "/dev/uinput",
    "/dev/mapper/control", "/dev/loop-control", "/dev/loop0", "/dev/loop1", "/dev/net/tun", "/dev/rtc0", "/dev/ptmx", "/dev/tty", "/dev/kmsg",
    "/dev/fuse", "/dev/null", "/dev/zero", "/dev/urandom", "/dev/fb0", "/dev/hidraw0", "/dev/vhost-net", "/dev/watchdog", "/dev/console"};
static const uint8_t ioc_types[] = {'d', 'A', 'U', 'V', 'E', 'U', 0xfd, 0x4C, 'T', 'p', 'T', 'R', 'F', 'H', 'W', 'v', 0x06, 'b'};
static void fuzz_ioctl(void) {
    const char* path = nodes[below(sizeof(nodes) / sizeof(nodes[0]))];
    int fd = open(path, (below(2) ? O_RDWR : O_RDONLY) | O_NONBLOCK | O_CLOEXEC); count();
    if (fd < 0) return;
    for (unsigned i = 0; i < 1 + below(40); i++) {
        unsigned dir = (unsigned)below(4), size = (unsigned)(below(4) ? below(256) : below(0x4000));
        unsigned type = below(4) ? ioc_types[below(sizeof(ioc_types))] : (unsigned)below(256);
        unsigned long request = below(16) ? ((unsigned long)dir << 30 | (unsigned long)size << 16 | type << 8 | below(256)) : (unsigned long)next();
        uint64_t arg = below(5) ? pointer() : interesting();
        if (arg >= (uint64_t)pool && arg + 64 <= (uint64_t)pool + 65536 && below(2)) fill((void*)arg, 64);
        ioctl(fd, request, arg); count();
        if (below(8) == 0) { uint8_t r[512]; read(fd, r, below(sizeof(r))); count(); }
        if (below(16) == 0) { write(fd, pool + below(4096), below(512)); count(); }
        if (below(16) == 0) { void* m = mmap(NULL, 4096 * (1 + below(16)), PROT_READ | (below(2) ? PROT_WRITE : 0), MAP_SHARED, fd, (off_t)(below(4) * 4096)); count(); if (m != MAP_FAILED) munmap(m, 4096); }
    }
    close(fd);
}
static void fuzz_unix(void) {
    int sv[2]; if (socketpair(AF_UNIX, below(3) == 0 ? SOCK_DGRAM : below(2) ? SOCK_STREAM : SOCK_SEQPACKET, 0, sv)) return; count();
    int extra[4]; for (int i = 0; i < 4; i++) { extra[i] = below(2) ? dup(sv[below(2)]) : open("/dev/null", O_RDONLY); count(); }
    for (unsigned i = 0; i < 1 + below(30); i++) {
        union { struct cmsghdr h; uint8_t raw[CMSG_SPACE(sizeof(int) * 16)]; } u; memset(&u, 0, sizeof(u));
        unsigned nfds = (unsigned)below(17); int* fds = (int*)CMSG_DATA(&u.h);
        for (unsigned k = 0; k < nfds; k++) fds[k] = below(8) ? (below(2) ? sv[below(2)] : extra[below(4)]) : (int)next();
        u.h.cmsg_level = below(8) ? SOL_SOCKET : (int)below(300); u.h.cmsg_type = below(6) ? SCM_RIGHTS : (int)below(4);
        u.h.cmsg_len = below(8) ? CMSG_LEN(sizeof(int) * nfds) : (size_t)below(sizeof(u) + 64);
        char byte = 'x'; struct iovec iov = {&byte, 1};
        struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = &u, .msg_controllen = below(8) ? CMSG_SPACE(sizeof(int) * nfds) : below(sizeof(u))};
        sendmsg(sv[below(2)], &m, MSG_DONTWAIT); count();
        if (below(2)) {
            union { struct cmsghdr h; uint8_t raw[CMSG_SPACE(sizeof(int) * 16)]; } r; struct msghdr rm = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = &r, .msg_controllen = below(sizeof(r) + 1)};
            if (recvmsg(sv[below(2)], &rm, MSG_DONTWAIT | (below(4) ? 0 : MSG_PEEK)) >= 0 && rm.msg_controllen >= sizeof(struct cmsghdr) && r.h.cmsg_type == SCM_RIGHTS) {
                int got = (int)((r.h.cmsg_len - CMSG_LEN(0)) / sizeof(int)); int* gfds = (int*)CMSG_DATA(&r.h);
                for (int k = 0; k < got && k < 16; k++) if (below(2)) close(gfds[k]);
            }
            count();
        }
    }
    if (below(2)) { close(sv[0]); close(sv[1]); }   /* else: in-flight fds keep a cycle alive until exit (garbage collection) */
    for (int i = 0; i < 4; i++) close(extra[i]);
}
static void fuzz_ptrace(void) {
    pid_t child = fork();
    if (!child) { for (volatile unsigned long x = 0;; x++) if (!(x & 0xfffff)) getppid(); }
    count();
    long requests[] = {PTRACE_ATTACH, PTRACE_SEIZE, PTRACE_INTERRUPT, PTRACE_PEEKDATA, PTRACE_POKEDATA, PTRACE_GETREGS, PTRACE_SETREGS,
                       PTRACE_GETFPREGS, PTRACE_SETFPREGS, PTRACE_CONT, PTRACE_SINGLESTEP, PTRACE_SYSCALL, PTRACE_GETSIGINFO, PTRACE_SETOPTIONS,
                       PTRACE_PEEKUSER, PTRACE_POKEUSER, PTRACE_GETREGSET, PTRACE_SETREGSET, PTRACE_LISTEN, PTRACE_DETACH, PTRACE_GETEVENTMSG};
    for (unsigned i = 0; i < 1 + below(30); i++) {
        long request = below(8) ? requests[below(sizeof(requests) / sizeof(requests[0]))] : (long)below(0x4300);
        uint64_t addr = below(3) ? (uint64_t)pool + below(4096) : interesting(), data = below(3) ? (uint64_t)pool + below(4096) : interesting();
        if (request == PTRACE_SETREGS || request == PTRACE_POKEUSER) fill(pool, 512);
        ptrace((enum __ptrace_request)request, child, (void*)addr, (void*)data); count();
        if (below(4) == 0) { int st; waitpid(child, &st, WNOHANG | __WALL); count(); }
    }
    kill(child, SIGKILL); waitpid(child, NULL, __WALL);
}
static void fuzz_filters(void) {
    struct sock_filter prog[64]; unsigned n = 1 + (unsigned)below(64);
    for (unsigned i = 0; i < n; i++) {
        static const uint16_t codes[] = {BPF_LD | BPF_W | BPF_ABS, BPF_LD | BPF_H | BPF_ABS, BPF_LD | BPF_B | BPF_IND, BPF_LDX | BPF_W | BPF_MEM,
            BPF_ALU | BPF_ADD | BPF_K, BPF_ALU | BPF_DIV | BPF_X, BPF_ALU | BPF_MOD | BPF_K, BPF_ALU | BPF_LSH | BPF_K, BPF_JMP | BPF_JA,
            BPF_JMP | BPF_JEQ | BPF_K, BPF_JMP | BPF_JGT | BPF_X, BPF_RET | BPF_K, BPF_RET | BPF_A, BPF_ST, BPF_STX, BPF_MISC | BPF_TAX,
            BPF_LD | BPF_W | BPF_LEN, BPF_LD | BPF_IMM, BPF_ALU | BPF_NEG};
        prog[i].code = below(8) ? codes[below(sizeof(codes) / sizeof(codes[0]))] : (uint16_t)next();
        prog[i].jt = (uint8_t)below(below(4) ? 4 : 256); prog[i].jf = (uint8_t)below(below(4) ? 4 : 256);
        prog[i].k = below(2) ? (uint32_t)below(64) : (uint32_t)interesting();
    }
    if (below(2)) prog[n - 1] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, below(2) ? 0x7fff0000U /* ALLOW */ : (uint32_t)interesting());
    struct sock_fprog fp = {(unsigned short)(below(16) ? n : below(70000)), prog};
    switch (below(4)) {
    case 0: { int s = socket(below(2) ? AF_INET : AF_UNIX, SOCK_DGRAM, 0); count(); if (s >= 0) { setsockopt(s, SOL_SOCKET, SO_ATTACH_FILTER, &fp, sizeof(fp)); count(); send(s, pool, below(256), MSG_DONTWAIT); close(s); } break; }
    case 1: case 2: {   /* seccomp in a child: install, then make some calls (a SIGSYS / kill ends it) */
        pid_t c = fork();
        if (!c) {
            prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
            syscall(SYS_seccomp, below(8) ? 1 /* SET_MODE_FILTER */ : below(5), below(4) ? 0 : (unsigned)next() & 0x3f, &fp);
            for (int k = 0; k < 20; k++) syscall(below(450), interesting(), pointer(), interesting(), 0, 0, 0);
            _exit(0);
        }
        count(); int st; waitpid(c, &st, 0); break;
    }
    default: {   /* Landlock */
        uint64_t attr[3] = {interesting() & 0xffff, interesting() & 0xff, interesting() & 3};
        int ruleset = (int)syscall(444 /* landlock_create_ruleset */, below(4) ? (void*)attr : (void*)pointer(), below(4) ? 24 : (size_t)interesting(), below(8) ? 0 : (unsigned)next()); count();
        if (ruleset >= 0) {
            struct { uint64_t allowed; int32_t parent; } __attribute__((packed)) rule = {interesting() & 0xffff, below(2) ? open("/tmp", O_PATH) : (int)next()};
            syscall(445 /* landlock_add_rule */, ruleset, (int)(1 + below(3)), &rule, 0); count();
            pid_t c = fork();
            if (!c) { prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0); syscall(446 /* landlock_restrict_self */, ruleset, below(4) ? 0 : (unsigned)next()); open("/etc/hosts", O_RDONLY); _exit(0); }
            int st; waitpid(c, &st, 0); close(ruleset); if (rule.parent > 2) close(rule.parent);
        }
    }
    }
}
/* The kernel's ELF loader on untrusted files: a damaged copy of a static and of a dynamic program (header, program
 * headers, interpreter path, segment sizes/offsets/alignment) is executed; whatever it does is killed after 2 s. */
static void fuzz_exec(void) {
    static const char* const victims[] = {"/bin/selftest64", "/bin/dynamic64", "/bin/truncated64"};
    const char* victim = victims[below(3)];
    int src = open(victim, O_RDONLY); if (src < 0) return;
    static uint8_t image[1 << 20]; ssize_t n = read(src, image, sizeof(image)); close(src); count();
    if (n < 64) return;
    unsigned edits = 1 + (unsigned)below(8);
    for (unsigned i = 0; i < edits; i++) {
        size_t at = below(4) ? below(64) : below(4) ? 64 + below(56 * 12) : below((uint64_t)n);   /* ELF header, phdrs, anywhere */
        if (at + 8 > (size_t)n) continue;
        switch (below(4)) {
        case 0: image[at] ^= (uint8_t)(1 << below(8)); break;
        case 1: image[at] = (uint8_t)interesting(); break;
        case 2: { uint32_t v = (uint32_t)interesting(); memcpy(image + at, &v, 4); break; }
        default: { uint64_t v = interesting(); memcpy(image + at, &v, 8); }
        }
    }
    if (below(8) == 0) n = (ssize_t)below((uint64_t)n);   /* truncated */
    char path[64]; snprintf(path, sizeof(path), "/tmp/fz-elf-%d", getpid());
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755); if (fd < 0) return;
    write(fd, image, (size_t)n); close(fd); count();
    pid_t c = fork();
    if (!c) { char* argv[] = {path, "x", NULL}; char* envp[] = {"FUZZ=1", NULL}; alarm(2); execve(path, argv, envp); _exit(127); }
    count();
    for (int k = 0; k < 40; k++) { int st; if (waitpid(c, &st, WNOHANG) == c) { c = 0; break; } usleep(50000); }
    if (c) { kill(c, SIGKILL); waitpid(c, NULL, 0); }
    unlink(path);
}
static void structured_child(unsigned index) {
    rng = seed * 0x9E3779B97F4A7C15ULL ^ ((uint64_t)index << 32) ^ (uint64_t)getpid(); if (!rng) rng = 1;
    drop();
    for (unsigned i = 0; i < 400; i++) {
        switch (below(7)) {
        case 6: fuzz_exec(); break;
        case 0: fuzz_netlink(); break;
        case 1: fuzz_ioctl(); break;
        case 2: fuzz_unix(); break;
        case 3: fuzz_ptrace(); break;
        case 4: fuzz_filters(); break;
        default: fuzz_netlink(); fuzz_ioctl(); break;
        }
    }
    _exit(0);
}
static int run_structured(void) {
    printf("FUZZ struct uid=%u seed=%u children=%u\n", uid, seed, children); fflush(stdout);
    double start = now(); unsigned rounds = 0;
    pid_t* live = calloc(children, sizeof(pid_t)); double* since = calloc(children, sizeof(double));
    while (now() - start < seconds) {
        for (unsigned k = 0; k < children; k++) {
            if (live[k]) {
                int st; pid_t r = waitpid(live[k], &st, WNOHANG);
                if (r == 0 && now() - since[k] > 120) {   /* blocked in a syscall (a read/recv/ioctl that waits): SIGKILL must end it */
                    kill(live[k], SIGKILL);
                    double t0 = now(); while ((r = waitpid(live[k], &st, WNOHANG)) == 0 && now() - t0 < 30) usleep(100000);
                    if (r == 0) { printf("FUZZ HANG struct child %d unkillable 30 s after SIGKILL (round %u)\n", live[k], rounds); fflush(stdout); waitpid(live[k], &st, 0); }
                    else { printf("FUZZ SLOW struct child %d blocked 120 s, killed (round %u)\n", live[k], rounds); fflush(stdout); }
                    r = live[k];
                }
                if (r == 0) continue;
                if (WIFSIGNALED(st) && WTERMSIG(st) != SIGSYS && WTERMSIG(st) != SIGKILL) { printf("FUZZ CHILD %d signal %d\n", live[k], WTERMSIG(st)); fflush(stdout); }
                live[k] = 0;
            }
            seed++; rounds++;
            pid_t c = fork(); if (!c) structured_child(k); live[k] = c; since[k] = now();
        }
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        usleep(100000);
        static double last; if (now() - last >= 60) { last = now(); printf("FUZZ ALIVE t=%.0f execs=%llu rounds=%u\n", now() - start, (unsigned long long)*execs, rounds); fflush(stdout); }
    }
    for (unsigned k = 0; k < children; k++) if (live[k]) { kill(live[k], SIGKILL); waitpid(live[k], NULL, 0); }
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    printf("FUZZ DONE mode=struct execs=%llu rounds=%u seconds=%.0f\n", (unsigned long long)*execs, rounds, now() - start); fflush(stdout);
    return 0;
}

/* ---- filesystem images ---- */
static unsigned walk(const char* dir, unsigned depth) {
    unsigned files = 0; DIR* d = opendir(dir); count(); if (!d) return 0;
    struct dirent* e;
    while ((e = readdir(d)) && files < 2000) {
        count(); if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!depth && !strcmp(dir, "/") && (!strcmp(e->d_name, "proc") || !strcmp(e->d_name, "sys") || !strcmp(e->d_name, "dev") || !strcmp(e->d_name, "run"))) continue;
        char path[1024]; snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        struct stat st; if (lstat(path, &st)) continue; count(); files++;
        if (S_ISDIR(st.st_mode) && depth < 12) files += walk(path, depth + 1);
        else if (S_ISREG(st.st_mode)) { int fd = open(path, O_RDONLY | O_NONBLOCK); if (fd >= 0) { char b[65536]; for (int k = 0; k < 64 && read(fd, b, sizeof(b)) > 0; k++) count(); close(fd); } }
        else if (S_ISLNK(st.st_mode)) { char b[512]; readlink(path, b, sizeof(b)); count(); }
    }
    closedir(d);
    return files;
}
static void corrupt(uint8_t* data, size_t size) {
    unsigned edits = 1 + (unsigned)below(16);
    size_t hot = size < (1 << 20) ? size : (1 << 20);   /* metadata lives near the start (superblocks, FAT, bitmap, volume descriptors) */
    for (unsigned i = 0; i < edits; i++) {
        size_t at = below(4) ? below(hot) : below(size);
        switch (below(5)) {
        case 0: data[at] ^= (uint8_t)(1 << below(8)); break;
        case 1: data[at] = (uint8_t)interesting(); break;
        case 2: { uint32_t v = (uint32_t)interesting(); if (at + 4 <= size) memcpy(data + at, &v, 4); break; }
        case 3: { size_t n = below(512); if (at + n <= size) memset(data + at, below(2) ? 0 : 0xff, n); break; }
        default: { size_t from = below(hot), n = below(512); if (from + n <= size && at + n <= size) memmove(data + at, data + from, n); }
        }
    }
}
static int spawn(char* const argv[]) {
    pid_t pid = fork(); if (!pid) { execv(argv[0], argv); _exit(127); }
    int status = 0; waitpid(pid, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
/* An exFAT base image made by Debian's mkfs.exfat (when on the disk), filled through the kernel's exfat driver. */
static void make_exfat(void) {
    char out[300]; snprintf(out, sizeof(out), "%s/exfat-base.img", images);
    if (access("/usr/sbin/mkfs.exfat", X_OK) || !access(out, F_OK)) return;
    int fd = open(out, O_RDWR | O_CREAT | O_TRUNC, 0644); if (fd < 0 || ftruncate(fd, 16 << 20)) { if (fd >= 0) close(fd); return; }
    close(fd);
    char* argv[] = {"/usr/sbin/mkfs.exfat", "-L", "FUZZ", out, NULL};
    if (spawn(argv)) { printf("FUZZ mkfs.exfat failed\n"); unlink(out); return; }
    int control = open("/dev/loop-control", O_RDWR); int number = control >= 0 ? ioctl(control, LOOP_CTL_GET_FREE) : -1;
    char loop[32]; snprintf(loop, sizeof(loop), "/dev/loop%d", number);
    int lfd = number >= 0 ? open(loop, O_RDWR) : -1; fd = open(out, O_RDWR);
    struct loop_config config = {.fd = (uint32_t)fd};
    if (lfd >= 0 && fd >= 0 && ioctl(lfd, LOOP_CONFIGURE, &config) == 0) {
        if (mount(loop, "/mnt/fz", "exfat", 0, NULL) == 0) {
            mkdir("/mnt/fz/dir", 0755); mkdir("/mnt/fz/dir/sub", 0755);
            static const char* names[] = {"/mnt/fz/top.txt", "/mnt/fz/dir/A long exFAT file name.txt", "/mnt/fz/dir/sub/data.bin"};
            for (unsigned i = 0; i < 3; i++) { int w = open(names[i], O_WRONLY | O_CREAT, 0644); if (w >= 0) { for (int k = 0; k < 40; k++) write(w, pool, 1000); close(w); } }
            umount2("/mnt/fz", 0);
        }
        ioctl(lfd, LOOP_CLR_FD, 0);
    }
    if (lfd >= 0) close(lfd);
    if (fd >= 0) close(fd);
    if (control >= 0) close(control);
    printf("FUZZ exfat base image ready\n"); fflush(stdout);
}
static int run_fsimg(void) {
    printf("FUZZ fsimg images=%s seconds=%u seed=%u\n", images, seconds, seed); fflush(stdout);
    rng = seed * 0x9E3779B97F4A7C15ULL + 7; double start = now(); unsigned rounds = 0, mounted = 0;
    mkdir("/mnt", 0755); mkdir("/mnt/fz", 0755); mkdir("/tmp", 01777);
    make_exfat();
    while (now() - start < seconds) {
        DIR* d = opendir(images); if (!d) { printf("FUZZ FAIL no image directory %s\n", images); return 1; }
        struct dirent* e;
        while ((e = readdir(d)) && now() - start < seconds) {
            if (e->d_name[0] == '.') continue;
            const char* type = strstr(e->d_name, "exfat") ? "exfat" : strstr(e->d_name, "iso") ? "iso9660" : strstr(e->d_name, "vfat") ? "vfat" : NULL;
            char path[512]; snprintf(path, sizeof(path), "%s/%s", images, e->d_name);
            int src = open(path, O_RDONLY); if (src < 0) continue;
            struct stat st; fstat(src, &st); size_t size = (size_t)st.st_size;
            uint8_t* data = malloc(size); if (!data || pread(src, data, size, 0) != (ssize_t)size) { close(src); free(data); continue; }
            close(src);
            if (below(8)) corrupt(data, size);
            int fd = open("/tmp/fz.img", O_RDWR | O_CREAT | O_TRUNC, 0600); if (fd < 0 || write(fd, data, size) != (ssize_t)size) { if (fd >= 0) close(fd); free(data); continue; }
            free(data); rounds++;
            int control = open("/dev/loop-control", O_RDWR); int number = control >= 0 ? ioctl(control, LOOP_CTL_GET_FREE) : -1; count();
            char loop[32]; snprintf(loop, sizeof(loop), "/dev/loop%d", number);
            int lfd = number >= 0 ? open(loop, O_RDWR) : -1;
            struct loop_config config = {.fd = (uint32_t)fd, .info = {.lo_flags = LO_FLAGS_PARTSCAN | (below(4) ? 0 : LO_FLAGS_READ_ONLY)}};
            if (lfd >= 0 && ioctl(lfd, LOOP_CONFIGURE, &config) == 0) {
                count();
                char source[48]; snprintf(source, sizeof(source), strstr(e->d_name, "gpt") || strstr(e->d_name, "mbr") ? "%sp1" : "%s", loop);
                if (type && mount(source, "/mnt/fz", type, below(4) ? 0 : MS_RDONLY, NULL) == 0) {
                    mounted++; count(); walk("/mnt/fz", 0);
                    int w = open("/mnt/fz/fuzz-new.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644); if (w >= 0) { write(w, "fuzz", 4); close(w); count(); }
                    mkdir("/mnt/fz/fuzz-dir", 0755); rename("/mnt/fz/fuzz-new.txt", "/mnt/fz/fuzz-dir/moved.txt"); count();
                    if (umount2("/mnt/fz", 0)) { umount2("/mnt/fz", MNT_DETACH); }
                    count();
                }
                ioctl(lfd, LOOP_CLR_FD, 0); count();
            }
            if (lfd >= 0) close(lfd);
            if (control >= 0) close(control);
            close(fd);
        }
        closedir(d);
        static double last; if (now() - last >= 60) { last = now(); printf("FUZZ ALIVE t=%.0f execs=%llu rounds=%u mounted=%u\n", now() - start, (unsigned long long)*execs, rounds, mounted); fflush(stdout); }
    }
    printf("FUZZ DONE mode=fsimg execs=%llu rounds=%u mounted=%u seconds=%.0f\n", (unsigned long long)*execs, rounds, mounted, now() - start); fflush(stdout);
    return 0;
}

/* Every other process gets SIGKILL (orphans of the fuzz children: seccomp waiters, ptrace victims, ...); all must be
 * gone within 30 s, else the kernel has an unkillable task ("FUZZ HANG unkillable"). */
static void kill_everything(void) {
    for (int pass = 0; pass < 60; pass++) {
        unsigned left = 0; DIR* d = opendir("/proc"); struct dirent* e;
        while (d && (e = readdir(d))) {
            int pid = atoi(e->d_name);
            if (pid > 1 && pid != getpid()) { kill(pid, SIGKILL); left++; }
        }
        if (d) closedir(d);
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        if (!left) return;
        if (pass == 59) { printf("FUZZ HANG unkillable: %u processes survive SIGKILL for 30 s\n", left); fflush(stdout); }
        usleep(500000);
    }
}
/* Kernel state the fuzzing created on purpose and that outlives processes (Linux semantics): System V IPC objects
 * (ipcrm -a) and the nftables ruleset (nft flush ruleset: DELTABLE, family unspec, no name). Removing it drives the
 * teardown paths and lets the kernel's page-ownership check at init's exit find real leaks only. */
static void cleanup_state(void) {
    static const char* const files[] = {"/proc/sysvipc/shm", "/proc/sysvipc/sem", "/proc/sysvipc/msg"};
    unsigned removed = 0;
    /* The kernel makes the table anew for every read(2): what a pass removes moves the rest up, past the next read's offset.
     * So again until a pass removes nothing (one pass left every second buffer of objects: a false ownership leak at exit). */
    for (int k = 0; k < 3; k++) for (unsigned before = ~0U; before != removed;) {
        before = removed;
        FILE* f = fopen(files[k], "r"); if (!f) break;
        char line[512]; if (!fgets(line, sizeof(line), f)) { fclose(f); break; }   /* header */
        while (fgets(line, sizeof(line), f)) {
            long key, id; if (sscanf(line, "%ld %ld", &key, &id) != 2) continue;
            int r = k == 0 ? (int)syscall(SYS_shmctl, id, 0 /* IPC_RMID */, NULL) : k == 1 ? (int)syscall(SYS_semctl, id, 0, 0 /* IPC_RMID */, 0)
                           : (int)syscall(SYS_msgctl, id, 0 /* IPC_RMID */, NULL);
            if (!r) removed++;
        }
        fclose(f);
    }
    int fd = socket(AF_NETLINK, SOCK_RAW, 12 /* NETLINK_NETFILTER */);
    if (fd >= 0) {
        uint8_t buf[60] = {0};
        struct nlmsghdr* b = (struct nlmsghdr*)buf; b->nlmsg_len = 20; b->nlmsg_type = 0x10; b->nlmsg_flags = 1; buf[18] = 10;   /* BATCH_BEGIN, res_id nftables */
        struct nlmsghdr* d = (struct nlmsghdr*)(buf + 20); d->nlmsg_len = 20; d->nlmsg_type = 10 << 8 | 2; d->nlmsg_flags = 1 | 4; d->nlmsg_seq = 1;   /* DELTABLE, ACK */
        struct nlmsghdr* e = (struct nlmsghdr*)(buf + 40); e->nlmsg_len = 20; e->nlmsg_type = 0x11; e->nlmsg_flags = 1; buf[58] = 10;   /* BATCH_END */
        send(fd, buf, sizeof(buf), 0);
        uint8_t reply[4096]; ssize_t n = recv(fd, reply, sizeof(reply), MSG_DONTWAIT);
        int error = n >= 20 + 4 && ((struct nlmsghdr*)reply)->nlmsg_type == NLMSG_ERROR ? *(int*)(reply + 16) : 1;
        printf("FUZZ cleanup ipc_removed=%u nft_flush=%d\n", removed, error); fflush(stdout);
        close(fd);
    }
}
int main(void) {
    load_config();
    execs = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pool = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (execs == MAP_FAILED || pool == MAP_FAILED) { printf("FUZZ FAIL mmap\n"); return 1; }
    signal(SIGPIPE, SIG_IGN);
    printf("FUZZ START mode=%s seconds=%u uid=%u seed=%u\n", mode, seconds, uid, seed); fflush(stdout);
    int result;
    if (!strcmp(mode, "walk")) {   /* ext4root: the (damaged) root volume, every file read */
        double start = now(); unsigned files = walk("/", 0);
        printf("FUZZ DONE mode=walk files=%u execs=%llu seconds=%.0f\n", files, (unsigned long long)*execs, now() - start); fflush(stdout);
        result = 0;
    } else result = !strcmp(mode, "trinity") ? run_trinity() : !strcmp(mode, "fsimg") ? run_fsimg() : run_structured();
    kill_everything();
    cleanup_state();
    sync();
    return result;
}
