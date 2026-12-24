/* Privilege audit regressions (tests/test_x64_audit.py, campaign /nexus/test-audit, run as root). Each check is an
 * exploit attempt that succeeded before the sec3 fix and must fail now:
 *   1 nftables over nfnetlink had no CAP_NET_ADMIN check: uid 1000 (and a sandbox in its own user+net namespace)
 *     could create/flush the host firewall                              -> EPERM
 *   2 setpriority/sched_setscheduler/sched_setparam/sched_setaffinity checked nothing: any user could renice another
 *     user's process, lower its own nice or take a real-time policy     -> EPERM / EACCES
 *   3 /proc/PID/oom_score_adj of another user's process was writable    -> EACCES
 *   4 seat devices (/dev/uinput, /dev/input/event*) belonged to uid 1000 for good: a background session could inject
 *     input into the active user's session                              -> EACCES
 *     and: a root daemon that opens them for a user (setfsuid, logind's TakeDevice) got them for one without the seat;
 *     the console user's programs could read the keyboard, so every password typed; a virtual keyboard made while its
 *     user had the seat went on typing into the next user's session     -> EACCES
 *     and: they could read every plugged-in keyboard and mouse too, and type and click through /dev/uinput themselves
 *     (the answer to any question on the screen); the controller of a session in the background told it what the next
 *     user pressed                                                      -> EACCES, no events
 *   5 TUN/TAP creation needed only CAP_NET_RAW (the desktop owner had it) -> EPERM
 *   6 a user who stopped one program in init's process group (the agent of their session) took init down, the desktop:
 *     the next program of that group that ended had the whole group hung up  -> init's group is not, and init ignores it
 *   + hardened usercopy (kguard.probe trigger 0x6B03): kernel text / past the stack top refused, a stack object copied
 * Then "audit64 p" measures syscall cost (getrandom 16 B, read 64 B of /dev/zero, getppid) for the overhead report. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/if_tun.h>
#include <linux/netlink.h>
#include <linux/uinput.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PR_NEXUS_SEAT 0x4E585301
static int failures;
#define CHECK(c) do { if (!(c)) { printf("[64] AUDIT FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); failures++; } } while (0)

static int nft_newtable(void) {
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER); if (fd < 0) return -errno;
    struct { struct nlmsghdr b; uint8_t g[4]; struct nlmsghdr t; uint8_t tg[4]; uint16_t na[2]; char name[8]; struct nlmsghdr e; uint8_t eg[4]; } m;
    memset(&m, 0, sizeof(m));
    m.b = (struct nlmsghdr){sizeof(m.b) + 4, 16, NLM_F_REQUEST, 1, 0}; m.g[3] = 10;
    m.t = (struct nlmsghdr){sizeof(m.t) + 4 + 4 + 8, (10 << 8) | 0, NLM_F_REQUEST | NLM_F_CREATE | NLM_F_ACK, 2, 0}; m.tg[0] = 1;
    m.na[0] = 4 + 5; m.na[1] = 1; memcpy(m.name, "evil", 5);
    m.e = (struct nlmsghdr){sizeof(m.e) + 4, 17, NLM_F_REQUEST, 3, 0}; m.eg[3] = 10;
    int result = 1;
    if (send(fd, &m, sizeof(m), 0) == (ssize_t)sizeof(m)) {
        char buffer[4096]; struct pollfd p = {fd, POLLIN, 0};
        while (result == 1 && poll(&p, 1, 2000) > 0) {
            ssize_t n = recv(fd, buffer, sizeof(buffer), 0); if (n <= 0) break;
            for (struct nlmsghdr* h = (void*)buffer; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n))
                if (h->nlmsg_type == NLMSG_ERROR) { result = ((struct nlmsgerr*)NLMSG_DATA(h))->error; break; }
        }
    }
    close(fd); return result;
}
static pid_t sleeper(unsigned uid) {
    pid_t pid = fork();
    if (!pid) { if (uid && (setgroups(0, NULL) || setresgid(uid, uid, uid) || setresuid(uid, uid, uid))) _exit(90); pause(); _exit(0); }
    return pid;
}
static int as_user(unsigned uid, void (*body)(void* arg), void* arg) {
    pid_t pid = fork();
    if (!pid) {
        failures = 0;
        if (setgroups(0, NULL) || setresgid(uid, uid, uid) || setresuid(uid, uid, uid)) _exit(90);
        prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);   /* a setuid from root leaves the process non-dumpable (its /proc files root's), as Linux */
        body(arg); fflush(stdout); _exit(failures ? 1 : 0);
    }
    int status = 0; waitpid(pid, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99;
}
/* /proc/self/status "Key:\tvalue" (the capability sets and NoNewPrivs, as Linux prints them) */
static bool status_is(const char* key, const char* want) {
    FILE* f = fopen("/proc/self/status", "re"); if (!f) return false;
    char line[256]; bool ok = false; size_t n = strlen(key);
    while (fgets(line, sizeof(line), f)) if (!strncmp(line, key, n) && line[n] == ':' && line[n + 1] == '\t') { line[strcspn(line, "\n")] = 0; ok = !strcmp(line + n + 2, want); break; }
    fclose(f); return ok;
}
static void user_checks(void* arg) {
    pid_t root_pid = *(pid_t*)arg;
    CHECK(status_is("CapEff", "0000000000000000") && status_is("CapPrm", "0000000000000000") && status_is("NoNewPrivs", "0"));
    /* 1 nftables */
    CHECK(nft_newtable() == -EPERM);
    /* 2 scheduling */
    errno = 0; CHECK(setpriority(PRIO_PROCESS, (id_t)root_pid, 19) == -1 && errno == EPERM);
    CHECK(setpriority(PRIO_PROCESS, 0, 5) == 0 && getpriority(PRIO_PROCESS, 0) == 5);
    errno = 0; CHECK(setpriority(PRIO_PROCESS, 0, 3) == -1 && errno == EACCES);       /* lowering needs RLIMIT_NICE/CAP_SYS_NICE */
    errno = 0; CHECK(setpriority(PRIO_PROCESS, 0, -5) == -1 && errno == EACCES);
    struct sched_param sp = {.sched_priority = 10};
    errno = 0; CHECK(sched_setscheduler(0, SCHED_FIFO, &sp) == -1 && errno == EPERM);
    sp.sched_priority = 0;
    errno = 0; CHECK(sched_setscheduler(root_pid, SCHED_IDLE, &sp) == -1 && errno == EPERM);
    errno = 0; CHECK(sched_setparam(root_pid, &sp) == -1 && errno == EPERM);
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(0, &set);
    errno = 0; CHECK(sched_setaffinity(root_pid, sizeof(set), &set) == -1 && errno == EPERM);
    CHECK(sched_setaffinity(0, sizeof(set), &set) == 0 && sched_setscheduler(0, SCHED_BATCH, &sp) == 0);
    /* 3 oom_score_adj */
    char path[64]; snprintf(path, sizeof(path), "/proc/%d/oom_score_adj", (int)root_pid);
    errno = 0; int fd = open(path, O_WRONLY); CHECK(fd < 0 && errno == EACCES); if (fd >= 0) close(fd);
    fd = open("/proc/self/oom_score_adj", O_WRONLY); CHECK(fd >= 0 && write(fd, "100", 3) == 3);
    errno = 0; CHECK(fd >= 0 && lseek(fd, 0, SEEK_SET) == 0 && write(fd, "50", 2) == -1 && errno == EACCES); if (fd >= 0) close(fd);
    /* 5 TUN */
    fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
    if (fd >= 0) { struct ifreq ifr; memset(&ifr, 0, sizeof(ifr)); ifr.ifr_flags = IFF_TAP | IFF_NO_PI; errno = 0; CHECK(ioctl(fd, TUNSETIFF, &ifr) == -1 && errno == EPERM); close(fd); }
    CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && status_is("NoNewPrivs", "1"));
    /* 1b a sandbox: its own user + network namespace is no route to the host firewall (net3b: the namespace has a
     * ruleset of its own now - its root may fill that one, as on Linux; the host's stays refused, checked above) */
    if (!unshare(CLONE_NEWUSER | CLONE_NEWNET)) CHECK(nft_newtable() == 0);
    printf("[64] AUDIT PASS uid 1000: nftables, scheduling, oom_score_adj, TUN refused\n");
}
static void seat_checks(void* arg) {
    bool expect_open = *(bool*)arg;
    int fd = open("/dev/uinput", O_RDWR | O_CLOEXEC);
    if (expect_open) CHECK(fd >= 0 || errno == ENOENT || errno == EBUSY); else CHECK(fd < 0 && (errno == EACCES || errno == ENOENT));
    if (fd >= 0) close(fd);
}
static int open_for(unsigned uid, const char* path, int flags) {   /* as a root daemon does it for a user */
    setfsuid(uid); int fd = open(path, flags | O_CLOEXEC | O_NONBLOCK), error = errno; setfsuid(0); errno = error; return fd;
}
static void keyboard_refused(void* arg) {
    (void)arg; int fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    CHECK(fd < 0 && (errno == EACCES || errno == ENODEV || errno == ENOENT)); if (fd >= 0) close(fd);
}
static bool key(int fd, int value) {   /* Shift: harmless whoever reads it */
    struct input_event e[2]; memset(e, 0, sizeof(e)); e[0].type = EV_KEY; e[0].code = KEY_LEFTSHIFT; e[0].value = value; e[1].type = EV_SYN;
    errno = 0; return write(fd, e, sizeof(e)) == (ssize_t)sizeof(e);
}
static int last_shift(int fd) {   /* Shift in the console keyboard's queue: its last state, -1 without an event */
    struct input_event e; int value = -1; while (read(fd, &e, sizeof(e)) == (ssize_t)sizeof(e)) if (e.type == EV_KEY && e.code == KEY_LEFTSHIFT) value = e.value;
    return value;
}
static int virtual_keyboard(void) {   /* uid 1000's */
    int u = open_for(1000, "/dev/uinput", O_RDWR); CHECK(u >= 0);
    struct uinput_setup setup; memset(&setup, 0, sizeof(setup)); setup.id.bustype = BUS_VIRTUAL; setup.id.vendor = 1; strcpy(setup.name, "audit keyboard");
    CHECK(!ioctl(u, UI_SET_EVBIT, EV_KEY) && !ioctl(u, UI_SET_KEYBIT, KEY_LEFTSHIFT) && !ioctl(u, UI_DEV_SETUP, &setup) && !ioctl(u, UI_DEV_CREATE)); return u;
}
static void seat_owner_checks(void) {   /* the seat is uid 1000's on entry and on return */
    struct stat st; bool keyboard = !stat("/dev/input/event0", &st);
    int fd = open_for(1000, "/dev/input/event0", O_RDONLY), other = open_for(1001, "/dev/input/event0", O_RDONLY);
    if (keyboard) CHECK(fd >= 0 && other < 0 && errno == EACCES);
    CHECK(as_user(1000, keyboard_refused, NULL) == 0);
    int u = virtual_keyboard(), all = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC); CHECK(all >= 0);   /* what the display server reads */
    errno = 0; CHECK(open_for(1001, "/dev/uinput", O_RDWR) < 0 && errno == EACCES);
    CHECK(key(u, 1) && key(u, 0) && last_shift(all) == 0 && key(u, 1) && last_shift(all) == 1);
    CHECK(prctl(PR_NEXUS_SEAT, 1, 1001, 0, 0) == 0);
    CHECK(last_shift(all) == 0);                                                      /* it does not stay down in 1001's session */
    CHECK(!key(u, 1) && (errno == EACCES || errno == ENODEV) && last_shift(all) == -1);   /* nor does it type there */
    char b[64]; errno = 0; if (keyboard) CHECK(read(fd, b, sizeof(b)) == -1 && errno == ENODEV);   /* revoked */
    errno = 0; CHECK(open_for(1000, "/dev/uinput", O_RDWR) < 0 && errno == EACCES);
    CHECK(prctl(PR_NEXUS_SEAT, 1, 1000, 0, 0) == 0);
    close(u); u = virtual_keyboard(); CHECK(key(u, 1) && last_shift(all) == 1); close(u); CHECK(last_shift(all) == 0);   /* a device that goes away lets go */
    close(all); if (fd >= 0) close(fd); if (other >= 0) close(other);
    printf("[64] AUDIT PASS console input only for its user (keyboard %d)\n", keyboard);
}
/* ---- the nodes of plugged-in and virtual input devices ---- */
static int device(int u, const char* name, int code, int property) {   /* 0 or the error of UI_DEV_CREATE */
    struct uinput_setup setup; memset(&setup, 0, sizeof(setup)); setup.id.bustype = BUS_VIRTUAL; setup.id.vendor = 1; snprintf(setup.name, sizeof(setup.name), "%s", name);
    if (u < 0 || ioctl(u, UI_SET_EVBIT, EV_KEY) || ioctl(u, UI_SET_KEYBIT, code) || (property >= 0 && ioctl(u, UI_SET_PROPBIT, property)) || ioctl(u, UI_DEV_SETUP, &setup)) return -1;
    return ioctl(u, UI_DEV_CREATE) ? errno : 0;
}
static int node(const char* name, unsigned uid) {   /* that device's /dev/input/eventN, opened for this user; -1: none that he may open */
    for (int i = 2; i < 66; i++) {
        char path[32], is[80] = ""; snprintf(path, sizeof(path), "/dev/input/event%d", i); int fd = uid ? open_for(uid, path, O_RDONLY) : open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        if (ioctl(fd, EVIOCGNAME(sizeof(is) - 1), is) > 0 && !strcmp(is, name)) return fd;
        close(fd);
    }
    return -1;
}
static bool button(int u, int code, int value) {
    struct input_event e[2]; memset(e, 0, sizeof(e)); e[0].type = EV_KEY; e[0].code = (uint16_t)code; e[0].value = value; e[1].type = EV_SYN;
    errno = 0; return write(u, e, sizeof(e)) == (ssize_t)sizeof(e);
}
static int next_event(int fd) {   /* type << 16 | code of the next one, -errno */
    struct input_event e; errno = 0; return read(fd, &e, sizeof(e)) == (ssize_t)sizeof(e) ? e.type << 16 | e.code : -errno;
}
static void own_devices(void* arg) {   /* a program of the console user: game controllers, nothing that types or points */
    static const int refused[][2] = {{KEY_A, -1}, {BTN_LEFT, -1}, {BTN_TOUCH, INPUT_PROP_DIRECT}, {BTN_SOUTH, INPUT_PROP_DIRECT}}; (void)arg;
    int u = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC); CHECK(device(u, "audit pad 1", BTN_SOUTH, -1) == 0);
    int pad = node("audit pad 1", 0), keyboard = node("audit keyboard", 0); CHECK(pad >= 0 && keyboard < 0);
    CHECK(button(u, BTN_SOUTH, 1) && next_event(pad) == (EV_KEY << 16 | BTN_SOUTH)); close(pad); close(u);
    for (unsigned i = 0; i < sizeof(refused) / sizeof(*refused); i++) { u = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC); CHECK(device(u, "audit fake", refused[i][0], refused[i][1]) == EACCES); close(u); }
}
static void given_device(void* arg) { int u = *(int*)arg; CHECK(device(u, "audit given", KEY_LEFTSHIFT, -1) == 0 && key(u, 1) && key(u, 0)); }
static void input_node_checks(void) {   /* the seat is uid 1000's on entry and on return */
    int typed = virtual_keyboard(), pad = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC); CHECK(device(pad, "audit pad 2", BTN_SOUTH, -1) == 0);
    CHECK(as_user(1000, own_devices, NULL) == 0);
    int logind = node("audit keyboard", 1000), all = node("audit keyboard", 0), player = node("audit pad 2", 1000); CHECK(logind >= 0 && all >= 0 && player >= 0);
    int given = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC); CHECK(given >= 0 && as_user(1000, given_device, &given) == 0);   /* the display server gives the remote desktop portal such a one */
    CHECK(button(pad, BTN_SOUTH, 1) && next_event(player) == (EV_KEY << 16 | BTN_SOUTH) && next_event(player) == (EV_SYN << 16 | SYN_REPORT) && next_event(player) == -EAGAIN);
    CHECK(prctl(PR_NEXUS_SEAT, 1, 1001, 0, 0) == 0);
    CHECK(!key(given, 1) && (errno == EACCES || errno == ENODEV));   /* 1000's, whoever opened it */
    CHECK(next_event(logind) == -ENODEV && next_event(all) != -ENODEV);
    struct pollfd p = {player, POLLIN, 0}; CHECK(button(pad, BTN_SOUTH, 0) && button(pad, BTN_SOUTH, 1) && next_event(player) == -EAGAIN && poll(&p, 1, 0) == 0);
    CHECK(prctl(PR_NEXUS_SEAT, 1, 1000, 0, 0) == 0);
    CHECK(poll(&p, 1, 0) == 1 && next_event(player) == (EV_SYN << 16 | SYN_DROPPED) && next_event(player) == -EAGAIN);   /* back: the state now, not what was pressed meanwhile */
    CHECK(button(pad, BTN_SOUTH, 0) && next_event(player) == (EV_KEY << 16 | BTN_SOUTH));
    int fds[] = {typed, pad, logind, all, player, given}; for (unsigned i = 0; i < sizeof(fds) / sizeof(*fds); i++) if (fds[i] >= 0) close(fds[i]);
    printf("[64] AUDIT PASS input devices: only controllers for the console user's programs, nothing for a session in the background\n");
}
/* What a root daemon opens for a user: in a process of its own, because this program is pid 1 in the campaign, and pid 1
 * is the display server, which may open them all. */
static void daemon_checks(void* arg) { (void)arg; CHECK(getpid() != 1); seat_owner_checks(); input_node_checks(); }
/* Run before anything else is in init's process group: the last case hangs that group up. */
static void hangup_checks(void) {
    int status, p[2]; CHECK(getpid() == 1 && getpgrp() == 1);
    pid_t stopped = fork(); if (!stopped) for (;;) pause();
    CHECK(kill(stopped, SIGSTOP) == 0 && waitpid(stopped, &status, WUNTRACED) == stopped && WIFSTOPPED(status));
    pid_t other = fork(); if (!other) _exit(0);
    CHECK(waitpid(other, &status, 0) == other && WIFEXITED(status));
    CHECK(waitpid(stopped, &status, WNOHANG | WUNTRACED | WCONTINUED) == 0);   /* nobody was hung up: it is still stopped */
    kill(stopped, SIGKILL); CHECK(waitpid(stopped, &status, 0) == stopped && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    /* a stopped job whose parent ends is hung up as before: in its parent's group, in one of its own, and in init's (which
     * init itself survives) */
    for (int where = 0; where < 3; where++) {
        CHECK(pipe2(p, O_CLOEXEC) == 0); pid_t job = 0, session = fork();
        if (!session) {
            if (where < 2) setsid();
            pid_t parent = fork();
            if (!parent) {
                setpgid(0, 0); job = fork();
                if (!job) {
                    if (where && setpgid(0, where == 1 ? 0 : 1)) _exit(1);
                    job = getpid(); if (write(p[1], &job, sizeof(job)) != (ssize_t)sizeof(job)) _exit(1);
                    raise(SIGSTOP); for (;;) pause();
                }
                waitpid(job, &status, WUNTRACED); _exit(0);
            }
            close(p[1]); waitpid(parent, &status, 0); for (;;) pause();
        }
        close(p[1]); struct pollfd gone = {.fd = p[0], .events = POLLIN};   /* the job had the last writing end */
        bool ended = read(p[0], &job, sizeof(job)) == (ssize_t)sizeof(job) && poll(&gone, 1, 10000) == 1; CHECK(ended); close(p[0]);
        if (job > 0) { if (!ended) kill(job, SIGKILL); CHECK(waitpid(job, &status, 0) == job && WIFSIGNALED(status) && WTERMSIG(status) == SIGHUP); }
        kill(session, where < 2 ? SIGKILL : SIGHUP);   /* (the last one was in init's group: hung up already) */
        CHECK(waitpid(session, &status, 0) == session && WIFSIGNALED(status));
        while (waitpid(-1, &status, WNOHANG) > 0) {}   /* what the session had not waited for */
    }
    printf("[64] AUDIT PASS a stopped program beside init: init goes on, orphaned jobs are hung up\n");
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void perf(void) {
    char buffer[64]; int zero = open("/dev/zero", O_RDONLY);
    double t0 = now(); for (int i = 0; i < 200000; i++) getrandom(buffer, 16, 0);
    double t1 = now(); for (int i = 0; i < 200000; i++) if (read(zero, buffer, 64) != 64) break;
    double t2 = now(); for (int i = 0; i < 200000; i++) syscall(SYS_getppid);
    double t3 = now(); for (int i = 0; i < 20000; i++) { struct stat st; fstat(zero, &st); }
    double t4 = now();
    printf("[64] AUDIT PERF getrandom16_ns=%.0f read64_ns=%.0f getppid_ns=%.0f fstat_ns=%.0f\n", (t1 - t0) * 1e9 / 200000,
           (t2 - t1) * 1e9 / 200000, (t3 - t2) * 1e9 / 200000, (t4 - t3) * 1e9 / 20000);
    close(zero);
}
int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    char mode = argc > 1 ? argv[1][0] : '0';
    if (mode == 'p') { perf(); return 0; }
    CHECK(getuid() == 0);
    CHECK(!status_is("CapEff", "0000000000000000") && status_is("CapAmb", "0000000000000000"));
    printf("[64] AUDIT /proc/self/status capability lines present (root CapEff non-zero)\n");
    hangup_checks();
    pid_t root_pid = sleeper(0), alice = sleeper(1001);
    CHECK(as_user(1000, user_checks, &root_pid) == 0);
    /* root may do all of it to others (CAP_SYS_NICE, CAP_DAC_OVERRIDE) */
    CHECK(setpriority(PRIO_PROCESS, (id_t)alice, -5) == 0 && getpriority(PRIO_PROCESS, (id_t)alice) == -5);
    char path[64]; snprintf(path, sizeof(path), "/proc/%d/oom_score_adj", (int)alice);
    int fd = open(path, O_WRONLY); CHECK(fd >= 0 && write(fd, "-100", 4) == 4); if (fd >= 0) close(fd);
    /* 4 seat devices follow the console user */
    bool open_ok = true, closed = false;
    CHECK(prctl(PR_NEXUS_SEAT, 1, 1001, 0, 0) == 0);
    CHECK(as_user(1000, seat_checks, &closed) == 0);
    CHECK(as_user(1001, seat_checks, &open_ok) == 0);
    CHECK(prctl(PR_NEXUS_SEAT, 1, 1000, 0, 0) == 0);
    CHECK(as_user(1000, seat_checks, &open_ok) == 0);
    printf("[64] AUDIT PASS seat devices follow the console user\n");
    CHECK(as_user(0, daemon_checks, NULL) == 0);
    /* hardened usercopy */
    static uint8_t page[4096] __attribute__((aligned(4096))); memset(page, 0xEE, sizeof(page));
    long r0 = syscall(0x6B03, 0, page), r1 = syscall(0x6B03, 1, page), r2 = syscall(0x6B03, 2, page);
    printf("[64] AUDIT usercopy probes text=%ld past-stack=%ld stack=%ld\n", r0, r1, r2);
    if (r0 != -1 || errno != ENOSYS) {   /* armed (kguard.probe) */
        CHECK(r0 == 64 && r1 > 0 && r2 == 0 && page[0] == 0 && page[63] == 63);
        printf("[64] AUDIT PASS hardened usercopy: kernel text and past-the-stack copies refused, stack object copied\n");
    }
    kill(root_pid, SIGKILL); kill(alice, SIGKILL); waitpid(root_pid, NULL, 0); waitpid(alice, NULL, 0);
    printf(failures ? "[64] AUDIT FAILED failures=%d\n" : "[64] AUDIT ALL PASSED\n", failures);
    return failures ? 1 : 0;
}
