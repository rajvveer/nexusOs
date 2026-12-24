/* Linux ABI conformance, part 2 (kabi, wave 2): System V IPC (semaphores with SEM_UNDO and IPC_RMID of waiters,
 * message queues, shared memory, /proc/sysvipc, the IPC sysctls, IPC namespaces), Landlock ABI v4 (filesystem, REFER,
 * TRUNCATE, TCP ports, inheritance over fork and exec, with seccomp, ptrace scoping), RLIMIT_SIGPENDING for every
 * queued signal, /proc/PID/fdinfo of eventfd/epoll/timerfd/signalfd/pidfd/inotify, the new mount API and the _ALARM
 * clocks waking a suspended machine. Run as /bin/kabi2 by the kernel for /nexus/test-kabi (tests/test_x64_kabi.py):
 * '0' as the desktop user, 'r' as root. Every failure prints "[64] KABI FAIL line=N errno=E" and exits 99. */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/mount.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/auxv.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <time.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { dprintf(2, "[64] KABI FAIL line=%d errno=%d\n", __LINE__, errno); _exit(99); } } while (0)
#define ERR(call, code) do { errno = 0; long _r = (long)(call); if (_r != -1 || errno != (code)) { dprintf(2, "[64] KABI FAIL line=%d result=%ld errno=%d want=%d\n", __LINE__, _r, errno, code); _exit(99); } } while (0)
#define CHILD_OK(pid) do { int _s; CHECK(waitpid((pid), &_s, 0) == (pid)); if (!WIFEXITED(_s) || WEXITSTATUS(_s)) { dprintf(2, "[64] KABI FAIL line=%d child status=%#x\n", __LINE__, _s); _exit(99); } } while (0)
static char* self_path;
static void sleep_ms(unsigned ms) { struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L}; while (nanosleep(&t, &t) && errno == EINTR) {} }
static void block(int s) { sigset_t m; sigemptyset(&m); sigaddset(&m, s); CHECK(sigprocmask(SIG_BLOCK, &m, NULL) == 0); }
static int take(int s, siginfo_t* info) { sigset_t m; sigemptyset(&m); sigaddset(&m, s); struct timespec t = {0, 0}; return sigtimedwait(&m, info, &t); }
static size_t slurp(const char* path, char* out, size_t capacity) {
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    size_t n = 0; ssize_t r; while (n + 1 < capacity && (r = read(fd, out + n, capacity - 1 - n)) > 0) n += (size_t)r;
    out[n] = 0; close(fd); return n;
}
static void fdinfo_of(int fd, char* out, size_t capacity) { char path[64]; snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd); CHECK(slurp(path, out, capacity) > 0); }
static unsigned kdev(dev_t d) { return major(d) << 20 | minor(d); }

/* ---- RLIMIT_SIGPENDING ---- */
static void sigpending_limit(void) {
    struct rlimit saved, low; CHECK(getrlimit(RLIMIT_SIGPENDING, &saved) == 0);
    low = saved; low.rlim_cur = 6; CHECK(setrlimit(RLIMIT_SIGPENDING, &low) == 0);
    int rt = SIGRTMIN + 2; block(rt); block(SIGUSR2);
    union sigval v = {.sival_int = 7}; int queued = 0;
    while (queued < 100 && sigqueue(getpid(), rt, v) == 0) queued++;
    CHECK(errno == EAGAIN && queued >= 1 && queued <= 6);
    CHECK(kill(getpid(), rt) == 0 && kill(getpid(), rt) == 0);   /* kill(): queued once, without its information */
    v.sival_int = 9; CHECK(sigqueue(getpid(), SIGUSR2, v) == 0);   /* a standard signal: delivered, information lost */
    siginfo_t info; int with = 0, without = 0;
    while (take(rt, &info) == rt) {
        if (info.si_code == SI_QUEUE && info.si_value.sival_int == 7) with++;
        else { CHECK(info.si_code == SI_USER && info.si_pid == 0); without++; }
    }
    CHECK(with == queued && without == 1);
    CHECK(take(SIGUSR2, &info) == SIGUSR2 && info.si_code == SI_USER && info.si_pid == 0);
    /* POSIX timers take from the same budget (their signal is preallocated) */
    timer_t timers[8]; int made = 0; struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = rt};
    while (made < 8 && timer_create(CLOCK_MONOTONIC, &ev, &timers[made]) == 0) made++;
    CHECK(errno == EAGAIN && made == queued);
    ERR(sigqueue(getpid(), rt, v), EAGAIN);
    for (int i = 0; i < made; i++) CHECK(timer_delete(timers[i]) == 0);
    CHECK(sigqueue(getpid(), rt, v) == 0 && take(rt, &info) == rt);
    CHECK(setrlimit(RLIMIT_SIGPENDING, &saved) == 0);
    puts("[64] KABI2 PASS: RLIMIT_SIGPENDING for sigqueue, kill (lose info), standard signals, POSIX timers");
    /* PR_SET_PDEATHSIG: a grandchild hears of its parent's exit; PR_GET_PDEATHSIG; MAP_HUGETLB is ENOMEM */
    ERR(prctl(PR_SET_PDEATHSIG, 99), EINVAL);
    int report[2], go[2]; CHECK(pipe(report) == 0 && pipe(go) == 0);
    pid_t middle = fork(); CHECK(middle >= 0);
    if (!middle) {
        pid_t grand = fork(); if (grand < 0) _exit(1);
        if (!grand) {
            block(SIGUSR1); int got = 0;
            if (prctl(PR_SET_PDEATHSIG, SIGUSR1) || prctl(PR_GET_PDEATHSIG, &got) || got != SIGUSR1) _exit(2);
            if (write(go[1], "r", 1) != 1) _exit(3);   /* ready: the middle process may exit */
            sigset_t m; sigemptyset(&m); sigaddset(&m, SIGUSR1); struct timespec t = {20, 0}; siginfo_t i;
            char result = sigtimedwait(&m, &i, &t) == SIGUSR1 ? 'y' : 'n';
            if (write(report[1], &result, 1) != 1) _exit(4);
            _exit(0);
        }
        char ready; if (read(go[0], &ready, 1) != 1) _exit(5);
        _exit(0);
    }
    CHILD_OK(middle);
    char result; CHECK(read(report[0], &result, 1) == 1 && result == 'y');
    close(report[0]); close(report[1]); close(go[0]); close(go[1]);
    int none = -1; CHECK(prctl(PR_GET_PDEATHSIG, &none) == 0 && none == 0);
    ERR(mmap(NULL, 2 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0), ENOMEM);
    puts("[64] KABI2 PASS: PR_SET_PDEATHSIG/PR_GET_PDEATHSIG (the parent's exit signals the child), MAP_HUGETLB ENOMEM");
}

/* ---- preadv/pwritev/preadv2/pwritev2 ---- */
static void vectored(void) {
    int fd = open("/tmp/kabi2-vec", O_RDWR | O_CREAT | O_TRUNC, 0600); CHECK(fd >= 0);
    char a[] = "hello ", b[] = "world"; struct iovec out[2] = {{a, 6}, {b, 5}};
    CHECK(syscall(296, fd, out, 2, 100, 0) == 11);                      /* pwritev at 100: the position stays 0 */
    CHECK(lseek(fd, 0, SEEK_CUR) == 0);
    char x[6] = {0}, y[6] = {0}; struct iovec in[2] = {{x, 5}, {y, 5}};
    CHECK(syscall(295, fd, in, 2, 101, 0) == 10 && !memcmp(x, "ello ", 5) && !memcmp(y, "world", 5));
    CHECK(lseek(fd, 100, SEEK_SET) == 100);
    CHECK(syscall(327, fd, in, 1, -1L, 0L, 0) == 5 && !memcmp(x, "hello", 5) && lseek(fd, 0, SEEK_CUR) == 105);   /* -1: the position */
    CHECK(syscall(328, fd, out, 1, 0, 0, 2 /* RWF_DSYNC */) == 6);
    ERR(syscall(327, fd, in, 1, 0, 0, 0x80), EOPNOTSUPP);
    ERR(syscall(295, fd, in, 1, -5L, 0L), EINVAL);
    ERR(syscall(295, fd, in, 1025, 0, 0), EINVAL);
    ERR(syscall(295, 9999, in, 1, 0, 0), EBADF);
    int ro = open("/tmp/kabi2-vec", O_RDONLY); CHECK(ro >= 0); ERR(syscall(296, ro, out, 1, 0, 0), EBADF); close(ro);
    close(fd); unlink("/tmp/kabi2-vec");
    puts("[64] KABI2 PASS: preadv/pwritev/preadv2/pwritev2 (offsets, -1 = position, RWF flags, errors)");
}

/* ---- /proc/PID/fdinfo ---- */
static void fdinfo(void) {
    char text[4096], want[256]; struct stat st;
    int efd = eventfd(5, EFD_SEMAPHORE | EFD_CLOEXEC); CHECK(efd >= 0);
    fdinfo_of(efd, text, sizeof(text));
    snprintf(want, sizeof(want), "eventfd-count: %16llx\n", 5ULL); CHECK(strstr(text, want) && strstr(text, "eventfd-semaphore: 1\n") && strstr(text, "eventfd-id: "));
    int ep = epoll_create1(EPOLL_CLOEXEC); CHECK(ep >= 0);
    struct epoll_event e = {.events = EPOLLIN | EPOLLET, .data.u64 = 0x1234}; CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, efd, &e) == 0);
    CHECK(fstat(efd, &st) == 0); fdinfo_of(ep, text, sizeof(text));
    snprintf(want, sizeof(want), "tfd: %8d events: %8x data: %16llx  pos:%lli ino:%lx sdev:%x\n", efd, (unsigned)(EPOLLIN | EPOLLET), 0x1234ULL, 0LL,
             (unsigned long)st.st_ino, kdev(st.st_dev));
    CHECK(strstr(text, want));
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC); CHECK(tfd >= 0);
    struct itimerspec its = {{2, 0}, {100, 0}}; CHECK(timerfd_settime(tfd, 0, &its, NULL) == 0);
    fdinfo_of(tfd, text, sizeof(text));
    CHECK(strstr(text, "clockid: 1\nticks: 0\nsettime flags: 00\nit_value: (") && strstr(text, "it_interval: (2, 0)\n"));
    int rfd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC); CHECK(rfd >= 0);
    struct timespec now; clock_gettime(CLOCK_REALTIME, &now); its.it_value.tv_sec = now.tv_sec + 1000; its.it_interval.tv_sec = 0;
    CHECK(timerfd_settime(rfd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, NULL) == 0);
    fdinfo_of(rfd, text, sizeof(text)); CHECK(strstr(text, "clockid: 0\n") && strstr(text, "settime flags: 03\n") && strstr(text, "it_interval: (0, 0)\n"));
    sigset_t mask; sigemptyset(&mask); sigaddset(&mask, SIGUSR1); sigaddset(&mask, SIGRTMIN + 1); sigaddset(&mask, SIGKILL);
    int sfd = signalfd(-1, &mask, SFD_CLOEXEC); CHECK(sfd >= 0);
    fdinfo_of(sfd, text, sizeof(text));
    snprintf(want, sizeof(want), "sigmask:\t%016llx\n", (1ULL << (SIGUSR1 - 1)) | (1ULL << (SIGRTMIN + 1 - 1)));   /* SIGKILL never */
    CHECK(strstr(text, want));
    pid_t child = fork(); CHECK(child >= 0); if (!child) { pause(); _exit(0); }
    int pfd = syscall(SYS_pidfd_open, child, 0); CHECK(pfd >= 0);
    fdinfo_of(pfd, text, sizeof(text)); snprintf(want, sizeof(want), "Pid:\t%d\nNSpid:\t%d\n", child, child); CHECK(strstr(text, want));
    CHECK(kill(child, SIGKILL) == 0 && waitpid(child, NULL, 0) == child);
    fdinfo_of(pfd, text, sizeof(text)); CHECK(strstr(text, "Pid:\t-1\nNSpid:\t-1\n"));
    int in = inotify_init1(IN_CLOEXEC); CHECK(in >= 0);
    int wd = inotify_add_watch(in, "/tmp", IN_CREATE | IN_DELETE); CHECK(wd >= 1); CHECK(stat("/tmp", &st) == 0);
    fdinfo_of(in, text, sizeof(text));
    snprintf(want, sizeof(want), "inotify wd:%x ino:%lx sdev:%x mask:%x ignored_mask:0 ", wd, (unsigned long)st.st_ino, kdev(st.st_dev), IN_CREATE | IN_DELETE);
    CHECK(strstr(text, want) && strstr(text, "pos:\t0\n"));
    close(efd); close(ep); close(tfd); close(rfd); close(sfd); close(pfd); close(in);
    puts("[64] KABI2 PASS: /proc/PID/fdinfo of eventfd, epoll, timerfd, signalfd, pidfd, inotify in Linux's format");
}

/* ---- System V semaphores ---- */
union semun { int val; struct semid_ds* buf; unsigned short* array; struct seminfo* info; };
static int semops(int id, unsigned short num, short op, short flags) { struct sembuf b = {num, op, flags}; return semop(id, &b, 1); }
static void* undo_waiter(void* id) { return semops(*(int*)id, 0, -1, SEM_UNDO) ? id : NULL; }
static void semaphores(bool root) {
    int id = semget(IPC_PRIVATE, 3, IPC_CREAT | 0600); CHECK(id >= 0);
    union semun arg; struct semid_ds ds; arg.buf = &ds;
    CHECK(semctl(id, 0, IPC_STAT, arg) == 0 && ds.sem_nsems == 3 && (ds.sem_perm.mode & 0777) == 0600 && ds.sem_perm.uid == getuid());
    arg.val = 5; CHECK(semctl(id, 1, SETVAL, arg) == 0 && semctl(id, 1, GETVAL) == 5);
    unsigned short values[3] = {1, 2, 3}; arg.array = values; CHECK(semctl(id, 0, SETALL, arg) == 0);
    unsigned short got[3] = {0}; arg.array = got; CHECK(semctl(id, 0, GETALL, arg) == 0 && got[0] == 1 && got[1] == 2 && got[2] == 3);
    struct sembuf two[2] = {{0, -1, 0}, {2, 4, 0}}; CHECK(semop(id, two, 2) == 0 && semctl(id, 0, GETVAL) == 0 && semctl(id, 2, GETVAL) == 7);
    CHECK(semctl(id, 0, GETPID) == getpid());
    ERR(semops(id, 0, -1, IPC_NOWAIT), EAGAIN);
    struct sembuf all[2] = {{1, -1, 0}, {0, -1, IPC_NOWAIT}}; ERR(semop(id, all, 2), EAGAIN);   /* all or nothing */
    CHECK(semctl(id, 1, GETVAL) == 2);
    struct timespec zero = {0, 20000000}; struct sembuf wait0 = {0, -1, 0}; ERR(semtimedop(id, &wait0, 1, &zero), EAGAIN);
    struct timespec bad = {0, 1000000000}; ERR(semtimedop(id, &wait0, 1, &bad), EINVAL);
    ERR(semops(id, 3, 1, 0), EFBIG);
    ERR(semops(id, 2, 32767, 0), ERANGE);
    arg.val = 40000; ERR(semctl(id, 0, SETVAL, arg), ERANGE);
    ERR(semop(id, NULL, 0), EINVAL);
    ERR(semop(id, two, 501), E2BIG);
    ERR(semops(id + 1, 0, 1, 0), EINVAL);
    /* a blocked semop is woken by another process; GETNCNT sees it */
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) { _exit(semops(id, 0, -2, 0) == 0 ? 0 : 1); }
    for (int i = 0; i < 6000 && semctl(id, 0, GETNCNT) != 1; i++) sleep_ms(10);
    CHECK(semctl(id, 0, GETNCNT) == 1);
    CHECK(semops(id, 0, 2, 0) == 0); CHILD_OK(child); CHECK(semctl(id, 0, GETVAL) == 0 && semctl(id, 0, GETNCNT) == 0);
    /* SEM_UNDO: the child's adjustments are undone at its exit */
    child = fork(); CHECK(child >= 0);
    if (!child) { _exit(semops(id, 2, 3, SEM_UNDO) == 0 && semops(id, 1, -1, SEM_UNDO) == 0 ? 0 : 1); }
    CHILD_OK(child); CHECK(semctl(id, 2, GETVAL) == 7 && semctl(id, 1, GETVAL) == 2);
    /* the process's undo records go (unshare) while one of its threads sleeps in a semop that adds to them */
    child = fork(); CHECK(child >= 0);
    if (!child) {
        pthread_t waiter; void* failed = &waiter; if (pthread_create(&waiter, NULL, undo_waiter, &id)) _exit(1);
        for (int i = 0; i < 200 && semctl(id, 0, GETNCNT) != 1; i++) sleep_ms(10);
        if (semctl(id, 0, GETNCNT) != 1 || unshare(CLONE_SYSVSEM) || semops(id, 0, 1, 0)) _exit(2);
        _exit(pthread_join(waiter, &failed) || failed ? 3 : 0);
    }
    CHILD_OK(child); CHECK(semctl(id, 0, GETVAL) == 1);   /* taken by the waiter, given back at its exit */
    /* a wait for zero; IPC_RMID wakes a blocked waiter with EIDRM */
    child = fork(); CHECK(child >= 0);
    if (!child) { int r = semops(id, 2, 0, 0); _exit(r == -1 && errno == EIDRM ? 0 : 1); }
    for (int i = 0; i < 6000 && semctl(id, 2, GETZCNT) != 1; i++) sleep_ms(10);
    CHECK(semctl(id, 2, GETZCNT) == 1);
    CHECK(semctl(id, 0, IPC_RMID) == 0); CHILD_OK(child);
    ERR(semctl(id, 0, GETVAL), EINVAL);
    /* keys, IPC_EXCL, permissions, IPC_SET, info */
    key_t key = 0x4b414249 + (root ? 1 : 0);
    int k = semget(key, 2, IPC_CREAT | IPC_EXCL | 0640); CHECK(k >= 0);
    ERR(semget(key, 2, IPC_CREAT | IPC_EXCL | 0640), EEXIST);
    CHECK(semget(key, 0, 0) == k); ERR(semget(key, 3, 0), EINVAL); ERR(semget(key + 100, 1, 0), ENOENT);
    arg.buf = &ds; CHECK(semctl(k, 0, IPC_STAT, arg) == 0); ds.sem_perm.mode = 0400; CHECK(semctl(k, 0, IPC_SET, arg) == 0);
    if (!root) { ERR(semops(k, 0, 1, 0), EACCES); CHECK(semops(k, 0, 0, IPC_NOWAIT) == 0); }
    struct seminfo si; arg.info = &si; int top = semctl(0, 0, SEM_INFO, arg); CHECK(top >= 0 && si.semusz >= 1 && si.semvmx == 32767);
    CHECK(semctl(0, 0, IPC_INFO, arg) >= 0 && si.semmsl == 32000 && si.semopm == 500 && si.semmni == 32000);
    arg.buf = &ds; int found = 0;
    for (int i = 0; i <= top; i++) { int sid = semctl(i, 0, SEM_STAT, arg); if (sid == k) found++; }
    CHECK(found == 1);
    char table[8192]; CHECK(slurp("/proc/sysvipc/sem", table, sizeof(table)) > 0);
    char row[128]; snprintf(row, sizeof(row), "%10d %10d  %4o %10u", key, k, 0400, 2); CHECK(strstr(table, "       key      semid perms      nsems") && strstr(table, row));
    CHECK(semctl(k, 0, IPC_RMID) == 0);
    puts("[64] KABI2 PASS: System V semaphores: all-or-nothing semop, IPC_NOWAIT, semtimedop, SEM_UNDO at exit, GETNCNT/GETZCNT, IPC_RMID wakes EIDRM, keys, IPC_SET, SEM_INFO/SEM_STAT, /proc/sysvipc/sem");
}

/* ---- System V message queues ---- */
struct message { long type; char text[64]; };
static void queues(void) {
    int q = msgget(IPC_PRIVATE, IPC_CREAT | 0600); CHECK(q >= 0);
    struct message m = {3, "three"}; CHECK(msgsnd(q, &m, 6, 0) == 0);
    m.type = 1; strcpy(m.text, "one"); CHECK(msgsnd(q, &m, 4, 0) == 0);
    m.type = 2; strcpy(m.text, "two!"); CHECK(msgsnd(q, &m, 5, 0) == 0);
    struct msqid_ds ds; CHECK(msgctl(q, IPC_STAT, &ds) == 0 && ds.msg_qnum == 3 && ds.__msg_cbytes == 15 && ds.msg_lspid == getpid());
    struct message r;
    CHECK(msgrcv(q, &r, sizeof(r.text), -2, 0) == 4 && r.type == 1 && !strcmp(r.text, "one"));   /* lowest type <= 2 */
    CHECK(msgrcv(q, &r, sizeof(r.text), 2, MSG_EXCEPT) == 6 && r.type == 3);
    ERR(msgrcv(q, &r, 2, 0, 0), E2BIG);                                                    /* it stays queued */
    CHECK(msgrcv(q, &r, 2, 0, MSG_NOERROR) == 2 && r.type == 2 && !memcmp(r.text, "tw", 2));
    ERR(msgrcv(q, &r, sizeof(r.text), 0, IPC_NOWAIT), ENOMSG);
    m.type = 0; ERR(msgsnd(q, &m, 1, 0), EINVAL);
    m.type = 9; ERR(msgsnd(q, &m, 9000, 0), EINVAL);   /* above msgmax */
    /* MSG_COPY: the n-th message, not removed */
    m.type = 7; CHECK(msgsnd(q, &m, 3, 0) == 0); m.type = 8; CHECK(msgsnd(q, &m, 3, 0) == 0);
    ERR(msgrcv(q, &r, sizeof(r.text), 1, MSG_COPY), EINVAL);
    CHECK(msgrcv(q, &r, sizeof(r.text), 1, MSG_COPY | IPC_NOWAIT) == 3 && r.type == 8);
    CHECK(msgctl(q, IPC_STAT, &ds) == 0 && ds.msg_qnum == 2);
    CHECK(msgrcv(q, &r, sizeof(r.text), 0, 0) == 3 && msgrcv(q, &r, sizeof(r.text), 0, 0) == 3);
    /* a full queue: IPC_NOWAIT EAGAIN; msg_qbytes lowered by IPC_SET */
    CHECK(msgctl(q, IPC_STAT, &ds) == 0); ds.msg_qbytes = 10; CHECK(msgctl(q, IPC_SET, &ds) == 0);
    m.type = 1; CHECK(msgsnd(q, &m, 8, 0) == 0); ERR(msgsnd(q, &m, 8, IPC_NOWAIT), EAGAIN);
    /* a blocked receiver is woken by a sender; a blocked one gets EIDRM at IPC_RMID */
    CHECK(msgrcv(q, &r, sizeof(r.text), 0, 0) == 8);
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) { struct message x; _exit(msgrcv(q, &x, sizeof(x.text), 5, 0) == 3 && x.type == 5 ? 0 : 1); }
    sleep_ms(100); m.type = 5; CHECK(msgsnd(q, &m, 3, 0) == 0); CHILD_OK(child);
    child = fork(); CHECK(child >= 0);
    if (!child) { struct message x; _exit(msgrcv(q, &x, sizeof(x.text), 0, 0) == -1 && errno == EIDRM ? 0 : 1); }
    sleep_ms(150); CHECK(msgctl(q, IPC_RMID, NULL) == 0); CHILD_OK(child);
    ERR(msgsnd(q, &m, 1, 0), EINVAL);
    struct msginfo info; CHECK(msgctl(0, IPC_INFO, (struct msqid_ds*)&info) >= 0 && info.msgmax == 8192 && info.msgmnb == 16384 && info.msgmni == 32000);
    char table[8192]; CHECK(slurp("/proc/sysvipc/msg", table, sizeof(table)) > 0 && strstr(table, "       key      msqid perms      cbytes       qnum lspid lrpid"));
    puts("[64] KABI2 PASS: System V message queues: types, MSG_EXCEPT, E2BIG/MSG_NOERROR, MSG_COPY, msg_qbytes, blocking send/receive, EIDRM, IPC_INFO, /proc/sysvipc/msg");
}

/* ---- System V shared memory ---- */
static void shared_memory(void) {
    int id = shmget(IPC_PRIVATE, 10000, IPC_CREAT | 0600); CHECK(id >= 0);
    char* p = shmat(id, NULL, 0); CHECK(p != (void*)-1);
    strcpy(p, "parent"); p[9999] = 'z';
    struct shmid_ds ds; CHECK(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_segsz == 10000 && ds.shm_nattch == 1 && ds.shm_cpid == getpid());
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) {
        struct shmid_ds c; if (shmctl(id, IPC_STAT, &c) || c.shm_nattch != 2) _exit(1);
        if (strcmp(p, "parent") || p[9999] != 'z') _exit(2);
        strcpy(p, "child"); _exit(0);
    }
    CHILD_OK(child); CHECK(!strcmp(p, "child"));
    CHECK(shmctl(id, IPC_STAT, &ds) == 0);
    if (ds.shm_nattch != 1) { dprintf(2, "[64] KABI2 nattch=%lu\n", (unsigned long)ds.shm_nattch); CHECK(0); }
    char maps[65536]; CHECK(slurp("/proc/self/maps", maps, sizeof(maps)) > 0 && strstr(maps, "/SYSV00000000 (deleted)"));
    /* fixed addresses: SHM_RND, EINVAL without it, SHM_REMAP over a mapping */
    char* fixed = mmap(NULL, 3 * 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); CHECK(fixed != MAP_FAILED);
    ERR((long)shmat(id, fixed + 1, 0), EINVAL);
    ERR((long)shmat(id, fixed, 0), EINVAL);   /* occupied, no SHM_REMAP */
    char* q = shmat(id, fixed + 1, SHM_RND | SHM_REMAP); CHECK(q == fixed && !strcmp(q, "child"));
    CHECK(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_nattch == 2);
    CHECK(shmdt(q) == 0); ERR(shmdt(q), EINVAL); ERR(shmdt(p + 1), EINVAL);
    /* read-only attach: writing faults */
    child = fork(); CHECK(child >= 0);
    if (!child) { volatile char* r = shmat(id, NULL, SHM_RDONLY); if (r == (void*)-1 || r[0] != 'c') _exit(3); r[0] = 'x'; _exit(4); }
    int status; CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    /* IPC_RMID while attached: SHM_DEST, key IPC_PRIVATE, still usable; gone after the last detach */
    CHECK(shmctl(id, IPC_RMID, NULL) == 0);
    CHECK(shmctl(id, IPC_STAT, &ds) == 0 && (ds.shm_perm.mode & SHM_DEST) && ds.shm_perm.__key == IPC_PRIVATE && !strcmp(p, "child"));
    CHECK(shmdt(p) == 0);
    ERR(shmctl(id, IPC_STAT, &ds), EINVAL);
    ERR(shmget(IPC_PRIVATE, 0, IPC_CREAT | 0600), EINVAL);
    struct shminfo si; CHECK(shmctl(0, IPC_INFO, (struct shmid_ds*)&si) >= 0 && si.shmmni == 4096 && si.shmmin == 1 && si.shmmax == 18446744073692774399UL);
    char table[8192]; CHECK(slurp("/proc/sysvipc/shm", table, sizeof(table)) > 0 && strstr(table, "       key      shmid perms                  size  cpid  lpid nattch"));
    puts("[64] KABI2 PASS: System V shared memory: shmat/shmdt, nattch over fork, SHM_RND/SHM_REMAP, SHM_RDONLY faults, SHM_DEST, /proc/self/maps SYSV, IPC_INFO, /proc/sysvipc/shm");
}
static void sysvipc_root(void) {
    char text[256]; CHECK(slurp("/proc/sys/kernel/sem", text, sizeof(text)) > 0 && !strcmp(text, "32000\t1024000000\t500\t32000\n"));
    CHECK(slurp("/proc/sys/kernel/shmmax", text, sizeof(text)) > 0 && !strcmp(text, "18446744073692774399\n"));
    int fd = open("/proc/sys/kernel/msgmax", O_WRONLY); CHECK(fd >= 0 && write(fd, "4096\n", 5) == 5); close(fd);
    int q = msgget(IPC_PRIVATE, 0600); CHECK(q >= 0); struct message m = {1, ""}; ERR(msgsnd(q, &m, 5000, IPC_NOWAIT), EINVAL); CHECK(msgctl(q, IPC_RMID, NULL) == 0);
    fd = open("/proc/sys/kernel/msgmax", O_WRONLY); CHECK(fd >= 0 && write(fd, "8192", 4) == 4); close(fd);
    fd = open("/proc/sys/kernel/msgmni", O_WRONLY); CHECK(fd >= 0); ERR(write(fd, "40000", 5), EINVAL); close(fd);
    /* an IPC namespace sees its own objects and limits; they go with it */
    int outer = semget(0x51504349, 1, IPC_CREAT | 0600); CHECK(outer >= 0);
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) {
        if (unshare(CLONE_NEWIPC)) _exit(1);
        if (semget(0x51504349, 1, 0) != -1 || errno != ENOENT) _exit(2);
        char t[8192]; if (!slurp("/proc/sysvipc/sem", t, sizeof(t)) || strchr(strchr(t, '\n') + 1, '\n')) _exit(3);   /* header only */
        int inner = semget(0x51504349, 1, IPC_CREAT | 0600); if (inner < 0) _exit(4);
        int f = open("/proc/sys/kernel/msgmax", O_WRONLY); if (f < 0 || write(f, "100", 3) != 3) _exit(5); close(f);
        _exit(0);
    }
    CHILD_OK(child);
    CHECK(slurp("/proc/sys/kernel/msgmax", text, sizeof(text)) > 0 && !strcmp(text, "8192\n"));
    CHECK(semget(0x51504349, 1, 0) == outer && semctl(outer, 0, IPC_RMID) == 0);
    puts("[64] KABI2 PASS: IPC sysctls (kernel.sem, shmmax, msgmax writable, msgmni range), IPC namespaces isolate objects and limits");
}

/* ---- Landlock ---- */
struct ll_ruleset_attr { uint64_t fs, net; };
struct ll_path_attr { uint64_t access; int32_t fd; } __attribute__((packed));
struct ll_net_attr { uint64_t access, port; };
#define LL_EXECUTE 1ULL
#define LL_WRITE 2ULL
#define LL_READ 4ULL
#define LL_READ_DIR 8ULL
#define LL_REMOVE_DIR 16ULL
#define LL_REMOVE_FILE 32ULL
#define LL_MAKE_DIR 128ULL
#define LL_MAKE_REG 256ULL
#define LL_MAKE_SOCK 512ULL
#define LL_MAKE_SYM 4096ULL
#define LL_REFER 8192ULL
#define LL_TRUNCATE 16384ULL
#define LL_FS_ALL 0x7FFFULL
static long ll_create(void* attr, size_t size, unsigned flags) { return syscall(444, attr, size, flags); }
static long ll_add(int fd, int type, void* attr, unsigned flags) { return syscall(445, fd, type, attr, flags); }
static long ll_restrict(int fd, unsigned flags) { return syscall(446, fd, flags); }
static void ll_rule(int ruleset, const char* path, uint64_t access) {   /* (/proc refuses O_PATH here: a plain descriptor) */
    int fd = open(path, (strncmp(path, "/proc", 5) ? O_PATH : O_RDONLY) | O_CLOEXEC); if (fd < 0) dprintf(2, "[64] KABI2 rule path %s\n", path); CHECK(fd >= 0);
    struct ll_path_attr a = {access, fd}; CHECK(ll_add(ruleset, 1, &a, 0) == 0); close(fd);
}
static void mkfile(const char* path, const char* text) { int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644); CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text)); close(fd); }
static int tcp_bind(int port) { int s = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}; int r = bind(s, (void*)&a, sizeof(a)); int e = errno; close(s); errno = e; return r; }
static int tcp_connect(int port) { int s = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}; int r = connect(s, (void*)&a, sizeof(a)); int e = errno; close(s); errno = e; return r; }
static void landlock_sandboxed(int before) {   /* in a child, after restrict_self */
    char buffer[16];
    int fd = open("/tmp/ll/ok/a", O_RDWR); CHECK(fd >= 0 && read(fd, buffer, 1) == 1); close(fd);
    fd = open("/tmp/ll/ro/b", O_RDONLY); CHECK(fd >= 0); close(fd);
    ERR(open("/tmp/ll/ro/b", O_WRONLY), EACCES);
    ERR(open("/tmp/ll/ro/new", O_WRONLY | O_CREAT, 0644), EACCES);
    ERR(unlink("/tmp/ll/ro/b"), EACCES);
    ERR(mkdir("/tmp/ll/ro/d", 0755), EACCES); ERR(mkdir("/tmp/ll/ro/d/", 0755), EACCES);
    ERR(open("/tmp/ll/ro", O_TMPFILE | O_RDWR, 0600), EACCES);
    {   /* the path that is checked is the one that openat2 finds from its root; O_PATH itself is not checked */
        struct { uint64_t flags, mode, resolve; } how = {O_RDONLY, 0, 0x10 /* RESOLVE_IN_ROOT */};
        int d = open("/tmp/ll/other", O_PATH | O_DIRECTORY); CHECK(d >= 0); ERR(syscall(437, d, "/c", &how, sizeof(how)), EACCES); close(d);
        d = open("/tmp/ll/ok", O_PATH | O_DIRECTORY); CHECK(d >= 0); fd = syscall(437, d, "/a", &how, sizeof(how)); CHECK(fd >= 0); close(fd); close(d);
        char again[40]; d = memfd_create("ll", 0); snprintf(again, sizeof(again), "/proc/self/fd/%d", d); fd = open(again, O_RDWR); CHECK(fd >= 0); close(fd); close(d);
    }
    { int d = open("/tmp/ll/ro", O_RDONLY | O_DIRECTORY); CHECK(d >= 0); close(d); }   /* READ_DIR */
    ERR(open("/tmp/ll/other/c", O_RDONLY), EACCES);        /* no rule */
    ERR(truncate("/tmp/ll/ro/b", 0), EACCES);               /* TRUNCATE */
    ERR(open("/tmp/ll/ro/b", O_RDONLY | O_TRUNC), EACCES);
    CHECK(ftruncate(before, 0) == 0);                       /* opened before the domain: allowed */
    fd = open("/tmp/ll/ok/a", O_RDWR | O_TRUNC); CHECK(fd >= 0 && ftruncate(fd, 1) == 0); close(fd);
    mkfile("/tmp/ll/ok/n", "x"); CHECK(rename("/tmp/ll/ok/n", "/tmp/ll/ok/m") == 0);   /* same directory */
    ERR(rename("/tmp/ll/ok/m", "/tmp/ll/ro/m"), EACCES);   /* MAKE_REG missing in ro */
    ERR(link("/tmp/ll/ok/m", "/tmp/ll/ok2/m"), EXDEV);     /* reparenting needs REFER */
    ERR(rename("/tmp/ll/ok/m", "/tmp/ll/ok2/m"), EXDEV);
    CHECK(symlink("m", "/tmp/ll/ok/s") == 0 && unlink("/tmp/ll/ok/s") == 0);
    CHECK(tcp_bind(17771) == 0);
    ERR(tcp_bind(17772), EACCES);
    ERR(tcp_connect(17773), EACCES);
    { int s = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr un = {.sa_family = AF_UNSPEC}; connect(s, &un, sizeof(struct sockaddr_in)); CHECK(errno != EACCES); close(s); }
    int u = socket(AF_UNIX, SOCK_STREAM, 0); struct sockaddr_un { sa_family_t f; char p[108]; } ua = {AF_UNIX, "/tmp/ll/ro/sock"};
    ERR(bind(u, (void*)&ua, sizeof(ua)), EACCES); close(u);
    char environ_path[64]; snprintf(environ_path, sizeof(environ_path), "/proc/%d/environ", getppid());
    ERR(open(environ_path, O_RDONLY), EACCES);              /* the parent is outside the domain */
}
static void landlock_tests(void) {
    CHECK(ll_create(NULL, 0, 1) == 4);                      /* ABI version */
    ERR(ll_create(NULL, 0, 2), EINVAL);
    struct ll_ruleset_attr attr = {LL_READ, 0};
    ERR(ll_create(&attr, 4, 0), EINVAL);
    ERR(ll_create(NULL, sizeof(attr), 0), EFAULT);
    char big[24] = {0}; memcpy(big, &attr, sizeof(attr)); big[20] = 1; ERR(ll_create(big, sizeof(big), 0), E2BIG);
    attr.fs = 1ULL << 20; ERR(ll_create(&attr, sizeof(attr), 0), EINVAL);
    attr.fs = 0; ERR(ll_create(&attr, sizeof(attr), 0), ENOMSG);
    attr.net = 4; ERR(ll_create(&attr, sizeof(attr), 0), EINVAL);
    attr.fs = LL_READ; attr.net = 0; int rs = ll_create(&attr, 8, 0); CHECK(rs >= 0 && (fcntl(rs, F_GETFD) & FD_CLOEXEC));
    char buffer[8]; ERR(read(rs, buffer, 8), EINVAL);
    struct ll_path_attr pa = {0, AT_FDCWD}; ERR(ll_add(rs, 1, &pa, 0), ENOMSG);
    pa.access = LL_WRITE; ERR(ll_add(rs, 1, &pa, 0), EINVAL);    /* not handled */
    pa.access = LL_READ; pa.fd = -1; ERR(ll_add(rs, 1, &pa, 0), EBADF);
    pa.fd = rs; ERR(ll_add(rs, 1, &pa, 0), EBADFD);
    int pipes[2]; CHECK(pipe(pipes) == 0); ERR(ll_add(pipes[0], 1, &pa, 0), EBADFD); close(pipes[0]); close(pipes[1]);
    ERR(ll_add(rs, 3, &pa, 0), EINVAL); ERR(ll_add(rs, 1, &pa, 1), EINVAL);
    ERR(ll_restrict(rs, 0), EPERM);                          /* neither no_new_privs nor CAP_SYS_ADMIN */
    close(rs);
    /* the sandbox: ok (all rights), ok2 (all but REFER), ro (read), bin (execute) */
    mkdir("/tmp/ll", 0755); mkdir("/tmp/ll/ok", 0755); mkdir("/tmp/ll/ok2", 0755); mkdir("/tmp/ll/ro", 0755); mkdir("/tmp/ll/other", 0755);
    mkfile("/tmp/ll/ok/a", "abc"); mkfile("/tmp/ll/ro/b", "bcd"); mkfile("/tmp/ll/other/c", "cde"); mkfile("/tmp/ll/ok/t", "t");
    unlink("/tmp/ll/ok/m"); unlink("/tmp/ll/ok2/m"); unlink("/tmp/ll/ok/n");
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) {
        int before = open("/tmp/ll/ok/t", O_RDWR); CHECK(before >= 0);
        struct ll_ruleset_attr a = {LL_FS_ALL, 3}; int r = ll_create(&a, sizeof(a), 0); CHECK(r >= 0);
        ll_rule(r, "/tmp/ll/ok", LL_FS_ALL); ll_rule(r, "/tmp/ll/ok2", LL_FS_ALL & ~LL_REFER); ll_rule(r, "/tmp/ll/ro", LL_READ | LL_READ_DIR);
        ll_rule(r, "/bin", LL_EXECUTE | LL_READ | LL_READ_DIR); ll_rule(r, "/proc", LL_READ | LL_READ_DIR);
        const char* libraries[] = {"/lib", "/lib64", "/usr", "/etc/ld.so.cache"};   /* what an exec'd program loads */
        for (unsigned i = 0; i < 4; i++) { struct stat st; if (!stat(libraries[i], &st)) ll_rule(r, libraries[i], S_ISDIR(st.st_mode) ? LL_EXECUTE | LL_READ | LL_READ_DIR : LL_READ); }
        int file = open("/tmp/ll/ro/b", O_PATH); struct ll_path_attr bad = {LL_READ_DIR, file}; ERR(ll_add(r, 1, &bad, 0), EINVAL); close(file);
        struct ll_net_attr n = {1, 17771}; CHECK(ll_add(r, 2, &n, 0) == 0);
        n.port = 70000; ERR(ll_add(r, 2, &n, 0), EINVAL);
        CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
        /* with seccomp: an allow-all filter that fails getpriority with ENOTSUP */
        struct sock_filter f[] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getpriority, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOTSUP),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)};
        struct sock_fprog prog = {sizeof(f) / sizeof(f[0]), f}; CHECK(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) == 0);
        CHECK(ll_restrict(r, 0) == 0); close(r);
        ERR(getpriority(PRIO_PROCESS, 0), ENOTSUP);
        landlock_sandboxed(before);
        pid_t grand = fork(); CHECK(grand >= 0);   /* inherited by fork */
        if (!grand) { ERR(open("/tmp/ll/other/c", O_RDONLY), EACCES); _exit(0); }
        CHILD_OK(grand);
        grand = fork(); CHECK(grand >= 0);         /* and kept over exec (EXECUTE on /bin) */
        if (!grand) { execl(self_path, self_path, "L", (char*)NULL); _exit(98); }
        CHILD_OK(grand);
        mkfile("/tmp/ll/ok/x", "#!/bin/sh\n"); chmod("/tmp/ll/ok/x", 0755);
        struct ll_ruleset_attr e = {LL_EXECUTE, 0}; int r2 = ll_create(&e, sizeof(e), 0); CHECK(r2 >= 0);
        ll_rule(r2, "/bin", LL_EXECUTE); CHECK(ll_restrict(r2, 0) == 0); close(r2);   /* a second layer */
        grand = fork(); CHECK(grand >= 0);
        if (!grand) { execl("/tmp/ll/ok/x", "x", (char*)NULL); _exit(errno == EACCES ? 0 : 1); }
        CHILD_OK(grand);
        for (int i = 2; i < 16; i++) { int r3 = ll_create(&e, sizeof(e), 0); CHECK(r3 >= 0 && ll_restrict(r3, 0) == 0); close(r3); }
        int r4 = ll_create(&e, sizeof(e), 0); ERR(ll_restrict(r4, 0), E2BIG);
        _exit(0);
    }
    CHILD_OK(child);
    for (int allow = 0; allow < 2; allow++) {   /* a script needs EXECUTE on its interpreter too (this program, see main) */
        char script[128]; snprintf(script, sizeof(script), "#!%s\n", self_path); mkfile("/tmp/ll/ok/i", script); CHECK(chmod("/tmp/ll/ok/i", 0755) == 0);
        child = fork(); CHECK(child >= 0);
        if (!child) {
            struct ll_ruleset_attr e = {LL_EXECUTE, 0}; int r = ll_create(&e, sizeof(e), 0); CHECK(r >= 0);
            ll_rule(r, allow ? "/" : "/tmp/ll/ok", LL_EXECUTE); CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && ll_restrict(r, 0) == 0);
            execl("/tmp/ll/ok/i", "i", (char*)NULL); _exit(errno == EACCES && !allow ? 0 : 1);
        }
        CHILD_OK(child);
    }
    int fd = open("/tmp/ll/other/c", O_RDONLY); CHECK(fd >= 0); close(fd);   /* the parent is not restricted */
    puts("[64] KABI2 PASS: Landlock ABI v4: errors, PATH_BENEATH/NET_PORT rules, read/write/create/remove/TRUNCATE/REFER (EXDEV), TCP bind/connect, AF_UNIX MAKE_SOCK, inherited over fork and exec, with seccomp, ptrace scope, 16 layers");
}

/* ---- the new mount API (root) ---- */
#ifndef FSCONFIG_SET_FLAG
#define FSCONFIG_SET_FLAG 0
#endif
#ifndef FSCONFIG_SET_STRING
#define FSCONFIG_SET_STRING 1
#endif
#ifndef FSCONFIG_SET_BINARY
#define FSCONFIG_SET_BINARY 2
#endif
#ifndef FSCONFIG_CMD_CREATE
#define FSCONFIG_CMD_CREATE 6
#endif
#ifndef FSCONFIG_CMD_RECONFIGURE
#define FSCONFIG_CMD_RECONFIGURE 7
#endif
#ifndef MOVE_MOUNT_F_EMPTY_PATH
#define MOVE_MOUNT_F_EMPTY_PATH 4
#endif
#define OPEN_TREE_CLONE_ 1
#define MOUNT_ATTR_RDONLY_ 1ULL
struct mount_attr_ { uint64_t set, clr, propagation, userns; };
static void mount_api(bool root) {
    if (!root) {
        ERR(syscall(430, "vfat", 0), EPERM); ERR(syscall(428, AT_FDCWD, "/tmp", 1), EPERM);
        struct mount_attr_ a = {MOUNT_ATTR_RDONLY_, 0, 0, 0}; ERR(syscall(442, AT_FDCWD, "/tmp", 0, &a, sizeof(a)), EPERM);
        puts("[64] KABI2 PASS: new mount API: EPERM without CAP_SYS_ADMIN");
        return;
    }
    ERR(syscall(430, NULL, 0), EFAULT); ERR(syscall(430, "nosuchfs", 0), ENODEV); ERR(syscall(430, "vfat", 2), EINVAL);
    int fs = syscall(430, "vfat", 1); CHECK(fs >= 0 && (fcntl(fs, F_GETFD) & FD_CLOEXEC));
    ERR(syscall(431, fs, FSCONFIG_SET_FLAG, "ro", "x", 0), EINVAL);
    ERR(syscall(431, fs, 99, NULL, NULL, 0), EOPNOTSUPP);
    ERR(syscall(431, fs, FSCONFIG_SET_BINARY, "k", "v", 1), EOPNOTSUPP);
    ERR(syscall(432, fs, 0, 0), EBUSY);                            /* not created yet */
    CHECK(syscall(431, fs, FSCONFIG_SET_STRING, "source", "/dev/nonexistent", 0) == 0);
    ERR(syscall(431, fs, FSCONFIG_SET_STRING, "source", "/dev/other", 0), EINVAL);
    char message[128]; CHECK(read(fs, message, sizeof(message)) > 0 && !strncmp(message, "e ", 2)); ERR(read(fs, message, sizeof(message)), ENODATA);
    CHECK(syscall(431, fs, FSCONFIG_SET_FLAG, "ro", NULL, 0) == 0 && syscall(431, fs, FSCONFIG_SET_STRING, "uid", "0", 0) == 0);
    CHECK(syscall(431, fs, FSCONFIG_CMD_CREATE, NULL, NULL, 0) == 0);
    ERR(syscall(431, fs, FSCONFIG_SET_FLAG, "rw", NULL, 0), EBUSY);
    int mnt = syscall(432, fs, 1, 0); CHECK(mnt >= 0);
    ERR(syscall(432, fs, 0, 0), EBUSY);
    mkdir("/tmp/mapi", 0755); mkdir("/tmp/mapi/src", 0755); mkdir("/tmp/mapi/dst", 0755); mkdir("/tmp/mapi/dst2", 0755);
    ERR(syscall(429, mnt, "", AT_FDCWD, "/tmp/mapi/dst", MOVE_MOUNT_F_EMPTY_PATH), ENOENT);   /* the device: when attached here */
    close(mnt); close(fs);
    /* a bind mount through open_tree(OPEN_TREE_CLONE) + mount_setattr + move_mount */
    mkfile("/tmp/mapi/src/file", "bound");
    ERR(syscall(428, AT_FDCWD, "/tmp/mapi/src", AT_RECURSIVE), EINVAL);
    int tree = syscall(428, AT_FDCWD, "/tmp/mapi/src", OPEN_TREE_CLONE_ | O_CLOEXEC); CHECK(tree >= 0);
    struct stat a, b; CHECK(fstat(tree, &a) == 0 && stat("/tmp/mapi/src", &b) == 0 && a.st_ino == b.st_ino);
    struct mount_attr_ attr = {MOUNT_ATTR_RDONLY_, 0, 0, 0};
    ERR(syscall(442, tree, "", AT_EMPTY_PATH, &attr, 8), EINVAL);
    struct mount_attr_ idmap = {0x100000, 0, 0, 0}; ERR(syscall(442, tree, "", AT_EMPTY_PATH, &idmap, sizeof(idmap)), EINVAL);
    CHECK(syscall(442, tree, "", AT_EMPTY_PATH, &attr, sizeof(attr)) == 0);
    CHECK(syscall(429, tree, "", AT_FDCWD, "/tmp/mapi/dst", MOVE_MOUNT_F_EMPTY_PATH) == 0);
    char text[64]; CHECK(slurp("/tmp/mapi/dst/file", text, sizeof(text)) == 5 && !strcmp(text, "bound"));
    ERR(open("/tmp/mapi/dst/new", O_WRONLY | O_CREAT, 0644), EROFS);
    char info[16384]; CHECK(slurp("/proc/self/mountinfo", info, sizeof(info)) > 0 && strstr(info, " /tmp/mapi/dst "));
    attr.set = 0; attr.clr = MOUNT_ATTR_RDONLY_;
    CHECK(syscall(442, AT_FDCWD, "/tmp/mapi/dst", 0, &attr, sizeof(attr)) == 0);
    mkfile("/tmp/mapi/dst/new", "rw");
    /* fspick + reconfigure: read-only again */
    int pick = syscall(433, AT_FDCWD, "/tmp/mapi/dst", 1); CHECK(pick >= 0);
    ERR(syscall(431, pick, FSCONFIG_CMD_CREATE, NULL, NULL, 0), EBUSY);
    CHECK(syscall(431, pick, FSCONFIG_SET_FLAG, "ro", NULL, 0) == 0 && syscall(431, pick, FSCONFIG_CMD_RECONFIGURE, NULL, NULL, 0) == 0);
    ERR(open("/tmp/mapi/dst/new2", O_WRONLY | O_CREAT, 0644), EROFS); close(pick);
    ERR(syscall(433, AT_FDCWD, "/tmp/mapi/src", 0), EINVAL);   /* not a mount root */
    /* open_tree without CLONE: move the attached mount */
    int ref = syscall(428, AT_FDCWD, "/tmp/mapi/dst", O_CLOEXEC); CHECK(ref >= 0);
    CHECK(syscall(429, ref, "", AT_FDCWD, "/tmp/mapi/dst2", MOVE_MOUNT_F_EMPTY_PATH) == 0); close(ref);
    CHECK(slurp("/tmp/mapi/dst2/file", text, sizeof(text)) == 5);
    CHECK(umount2("/tmp/mapi/dst2", 0) == 0);
    struct mount_attr_ nop = {0, 0, 0, 0}; CHECK(syscall(442, AT_FDCWD, "/", 0, &nop, sizeof(nop)) == 0);
    struct mount_attr_ prop = {0, 0, MS_SHARED, 0}; CHECK(syscall(442, AT_FDCWD, "/", 0, &prop, sizeof(prop)) == 0);
    prop.propagation = 5; ERR(syscall(442, AT_FDCWD, "/", 0, &prop, sizeof(prop)), EINVAL);
    puts("[64] KABI2 PASS: new mount API: fsopen/fsconfig/fsmount errors and phases, open_tree clone + mount_setattr + move_mount, fspick reconfigure, moves, mount_setattr");
}

/* ---- _ALARM clocks wake a suspended machine (root) ---- */
static void alarm_wake(void) {
    /* S3 ("mem"): QEMU wakes a suspended machine on the RTC alarm (as test_x64_suspend's rtc case); suspend-to-idle
     * only ends on an SCI, which QEMU's RTC alarm does not raise */
    char states[128]; if (!slurp("/sys/power/state", states, sizeof(states)) || !strstr(states, "mem")) { puts("[64] KABI2 SKIP: no S3"); return; }
    int fd = timerfd_create(CLOCK_BOOTTIME_ALARM, TFD_CLOEXEC); CHECK(fd >= 0);
    struct itimerspec its = {{0, 0}, {1, 0}}; CHECK(timerfd_settime(fd, 0, &its, NULL) == 0);
    int power = open("/sys/power/state", O_WRONLY); CHECK(power >= 0);
    ERR(write(power, "mem", 3), EBUSY);   /* due within 2 s: the suspend is refused */
    uint64_t ticks; CHECK(read(fd, &ticks, 8) == 8);
    struct timespec t0, t1; ssize_t slept = -1;
    for (int i = 0; i < 5 && slept != 3; i++) {   /* (refused once more when the machine stood still for two seconds in between) */
        its.it_value.tv_sec = 4; CHECK(timerfd_settime(fd, 0, &its, NULL) == 0);
        clock_gettime(CLOCK_BOOTTIME, &t0); slept = write(power, "mem", 3); if (slept != 3 && errno != EBUSY) break;
    }
    CHECK(slept == 3);   /* the RTC alarm wakes it */
    clock_gettime(CLOCK_BOOTTIME, &t1); close(power);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    CHECK(ms >= 2000 && ms < 60000);
    CHECK(read(fd, &ticks, 8) == 8 && ticks >= 1); close(fd);
    printf("[64] KABI2 PASS: CLOCK_BOOTTIME_ALARM: EBUSY within 2 s, the RTC alarm woke S3 after %ld ms\n", ms);
}

/* ---- whose signals and whose rights: the owner of a file's signals, PR_SET_PDEATHSIG, what a set-user-ID program
 * starts with, RLIMIT_NPROC, the number of program headers, fs.protected_* ---- */
static int nothing(void* unused) { (void)unused; return 0; }
static pid_t sleeper(void) { pid_t p = fork(); CHECK(p >= 0); if (!p) for (;;) pause(); return p; }
static void async_kill(pid_t target) {   /* SIGKILL for `target` when this pipe has data */
    int p[2]; CHECK(pipe(p) == 0 && fcntl(p[0], F_SETOWN, target) == 0 && fcntl(p[0], F_SETSIG, SIGKILL) == 0);
    CHECK(fcntl(p[0], F_SETFL, O_ASYNC) == 0 && write(p[1], "x", 1) == 1); sleep_ms(50); close(p[0]); close(p[1]);
}
static void headers(unsigned count, int result) {   /* a program of `count` headers, exit(0) as its code */
    static const uint8_t code[] = {0x31, 0xff, 0xb8, 60, 0, 0, 0, 0x0f, 0x05};
    size_t at = 64 + 56 * (size_t)count, size = at + sizeof(code); uint8_t* image = calloc(1, size); CHECK(image);
    Elf64_Ehdr h = {.e_ident = "\177ELF\2\1\1", .e_type = ET_EXEC, .e_machine = EM_X86_64, .e_version = 1, .e_entry = 0x400000 + at, .e_phoff = 64,
                    .e_ehsize = 64, .e_phentsize = 56, .e_phnum = (uint16_t)count, .e_shentsize = 64};
    Elf64_Phdr p = {.p_type = PT_LOAD, .p_flags = PF_R | PF_X, .p_vaddr = 0x400000, .p_paddr = 0x400000, .p_filesz = size, .p_memsz = size, .p_align = 4096};
    memcpy(image, &h, sizeof(h)); memcpy(image + 64, &p, sizeof(p)); memcpy(image + at, code, sizeof(code));
    int fd = open("/tmp/headers", O_WRONLY | O_CREAT | O_TRUNC, 0755); CHECK(fd >= 0 && write(fd, image, size) == (ssize_t)size); close(fd); free(image);
    pid_t c = fork(); CHECK(c >= 0); if (!c) { execl("/tmp/headers", "headers", (char*)NULL); _exit(errno); }
    int s; CHECK(waitpid(c, &s, 0) == c && WIFEXITED(s) && WEXITSTATUS(s) == result); unlink("/tmp/headers");
}
static int set_id_started(bool raised) {   /* "S1": as a set-user-ID program; "S0": the same file without that bit (FAT has none) */
    char name[16] = ""; int got = -1; struct rlimit stack;
    CHECK((geteuid() != getuid()) == raised && getauxval(AT_SECURE) == raised);
    CHECK(prctl(PR_GET_NAME, name) == 0 && !strcmp(name, "setid"));
    CHECK(prctl(PR_GET_PDEATHSIG, &got) == 0 && got == (raised ? 0 : SIGUSR1));
    CHECK(!(personality(0xffffffff) & ADDR_NO_RANDOMIZE) == raised);
    CHECK(getrlimit(RLIMIT_STACK, &stack) == 0 && stack.rlim_cur == (raised ? 8UL << 20 : 64UL << 20));
    return 0;
}
static void start_set_id(const char* how) {   /* /tmp/setid by uid 1000, with everything that a program with other rights does not keep */
    pid_t c = fork(); CHECK(c >= 0);
    if (!c) {
        struct rlimit big = {64UL << 20, RLIM_INFINITY}; CHECK(setrlimit(RLIMIT_STACK, &big) == 0 && setresuid(1000, 1000, 1000) == 0);
        CHECK(personality(ADDR_NO_RANDOMIZE) >= 0 && prctl(PR_SET_NAME, "disguise") == 0 && prctl(PR_SET_PDEATHSIG, SIGUSR1) == 0);
        execl("/tmp/setid", "setid", how, (char*)NULL); _exit(97);
    }
    CHILD_OK(c);
}
#define THREAD (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM)
static void ring_timeout(void) {   /* a timeout of a ring whose program never comes back to io_uring_enter: it polls the descriptor */
    uint32_t p[30] = {0}; int ring = (int)syscall(425, 4, p); CHECK(ring >= 0);   /* struct io_uring_params: sq_off at [10], cq_off at [20] */
    uint8_t* sq = mmap(NULL, p[16] + p[0] * 4UL, PROT_READ | PROT_WRITE, MAP_SHARED, ring, 0);
    uint8_t* cq = mmap(NULL, p[25] + p[1] * 16UL, PROT_READ | PROT_WRITE, MAP_SHARED, ring, 0x8000000);
    uint64_t* sqe = mmap(NULL, p[0] * 64UL, PROT_READ | PROT_WRITE, MAP_SHARED, ring, 0x10000000); CHECK(sq != MAP_FAILED && cq != MAP_FAILED && sqe != MAP_FAILED);
    int64_t after[2] = {0, 20000000}; uint64_t timeout[8] = {11 | 0xFFFFFFFFULL << 32, 0, (uintptr_t)after, 1, 7};   /* IORING_OP_TIMEOUT, one timespec, user_data 7 */
    memcpy(sqe, timeout, sizeof(timeout)); *(uint32_t*)(sq + p[16]) = 0; __atomic_store_n((uint32_t*)(sq + p[11]), 1, __ATOMIC_RELEASE);
    struct pollfd w = {ring, POLLIN, 0}; CHECK(syscall(426, ring, 1, 0, 0, NULL, 0) == 1 && poll(&w, 1, 5000) == 1);
    struct { uint64_t user_data; int32_t res; uint32_t flags; } done; memcpy(&done, cq + p[25], sizeof(done)); CHECK(done.user_data == 7 && done.res == -ETIME);
    munmap(sq, p[16] + p[0] * 4UL); munmap(cq, p[25] + p[1] * 16UL); munmap(sqe, p[0] * 64UL); close(ring);
}
static int other_file;
static int busy_thread(void* unused) {   /* takes every descriptor number and changes the directory while the other thread dies */
    (void)unused;
    for (;;) for (int n = 3; n < 20; n++) if (n != other_file) { dup2(other_file, n); close(n); if (chdir("..") || chdir("cores")) _exit(96); }
    return 0;
}
static void core_beside_thread(void) {
    char name[64], text[16]; struct stat st; int s;
    mkdir("/tmp/cores", 0700); mkfile("/tmp/cores/other", "untouched");
    for (int round = 0; round < 4; round++) {
        pid_t c = fork(); CHECK(c >= 0);
        if (!c) {
            static char stack[16384] __attribute__((aligned(16))); struct rlimit core; CHECK(getrlimit(RLIMIT_CORE, &core) == 0); core.rlim_cur = core.rlim_max;
            CHECK(setrlimit(RLIMIT_CORE, &core) == 0 && chdir("/tmp/cores") == 0 && (other_file = open("other", O_RDWR)) >= 0);
            CHECK(clone(busy_thread, stack + sizeof(stack), THREAD, NULL) > 0); sleep_ms(20); abort();
        }
        CHECK(waitpid(c, &s, 0) == c && WIFSIGNALED(s) && WTERMSIG(s) == SIGABRT && WCOREDUMP(s));
        snprintf(name, sizeof(name), "/tmp/cores/core.%d", c); if (stat(name, &st)) { snprintf(name, sizeof(name), "/tmp/core.%d", c); CHECK(stat(name, &st) == 0); }
        CHECK(S_ISREG(st.st_mode) && st.st_size > 4096 && unlink(name) == 0 && slurp("/tmp/cores/other", text, sizeof(text)) == 9 && !strcmp(text, "untouched"));
    }
    unlink("/tmp/cores/other"); rmdir("/tmp/cores");
}
static void rights(bool root) {
    int p[2], s; CHECK(pipe(p) == 0);
    ERR(fcntl(p[0], F_SETOWN, 4194000), ESRCH); ERR(fcntl(p[0], F_SETOWN, INT32_MIN), EINVAL);
    pid_t t = sleeper(); CHECK(fcntl(p[0], F_SETOWN, t) == 0 && fcntl(p[0], F_GETOWN) == t);
    CHECK(kill(t, SIGKILL) == 0 && waitpid(t, &s, 0) == t && fcntl(p[0], F_GETOWN) == 0);   /* its number names nobody now */
    close(p[0]); close(p[1]);
    t = sleeper(); async_kill(t); CHECK(waitpid(t, &s, 0) == t && WIFSIGNALED(s) && WTERMSIG(s) == SIGKILL);
    headers(1170, 0); headers(1171, ENOEXEC);   /* 64 KiB of them at most */
    if (!root) {
        struct rlimit old, one; CHECK(getrlimit(RLIMIT_NPROC, &old) == 0 && old.rlim_cur >= 1024); one = old; one.rlim_cur = 1;
        static char stack[16384] __attribute__((aligned(16)));
        CHECK(setrlimit(RLIMIT_NPROC, &one) == 0); ERR(clone(nothing, stack + sizeof(stack), THREAD, NULL), EAGAIN);   /* a thread counts */
        ring_timeout();   /* (Linux needs no thread for this) */
        CHECK(setrlimit(RLIMIT_NPROC, &old) == 0 && clone(nothing, stack + sizeof(stack), THREAD, NULL) > 0); sleep_ms(50);
        core_beside_thread();
        ERR(link("/etc/passwd", "/tmp/hard"), access("/etc/passwd", F_OK) ? ENOENT : EPERM);
        ERR(open("/proc/sys/fs/protected_hardlinks", O_RDONLY), EACCES);
        puts("[64] KABI2 PASS: file owners (ESRCH, gone targets), RLIMIT_NPROC counts threads, 64 KiB of program headers, protected hard links, a core dump beside a busy thread");
        return;
    }
    t = sleeper(); pid_t c = fork(); CHECK(c >= 0);
    if (!c) { CHECK(setresuid(1000, 1000, 1000) == 0); ERR(kill(t, 0), EPERM); async_kill(t); _exit(0); }
    CHILD_OK(c); CHECK(waitpid(t, &s, WNOHANG) == 0 && kill(t, SIGKILL) == 0 && waitpid(t, &s, 0) == t);   /* not another user's process */
    c = fork(); CHECK(c >= 0);
    if (!c) { int got = -1; CHECK(prctl(PR_SET_PDEATHSIG, SIGUSR1) == 0 && setresuid(-1, 1000, -1) == 0 && prctl(PR_GET_PDEATHSIG, &got) == 0 && got == 0); _exit(0); }
    CHILD_OK(c);
    static char buffer[65536]; ssize_t n; struct stat st;
    int in = open(self_path, O_RDONLY), out = open("/tmp/setid", O_WRONLY | O_CREAT | O_TRUNC, 0755); CHECK(in >= 0 && out >= 0);
    while ((n = read(in, buffer, sizeof(buffer))) > 0) CHECK(write(out, buffer, (size_t)n) == n);
    fchmod(out, 04755); CHECK(n == 0 && fstat(out, &st) == 0); close(in); close(out);
    if (!(st.st_mode & S_ISUID)) start_set_id("S0");
    else {
        start_set_id("S1");
        in = open("/tmp/setid", O_RDONLY); CHECK(in >= 0 && chmod("/tmp/setid", 0755) == 0); start_set_id("S0"); close(in);   /* taken away while somebody has the file open */
        out = open("/tmp/setid", O_RDWR); CHECK(out >= 0);
        for (int way = 0; way < 4; way++) {   /* new contents take the bits away: written, allocated, punched, cut */
            CHECK(fchmod(out, 06777) == 0 && fstat(out, &st) == 0 && (st.st_mode & 07777) == 06777); c = fork(); CHECK(c >= 0);
            if (!c) {
                CHECK(setresuid(1000, 1000, 1000) == 0);
                CHECK(way == 0 ? pwrite(out, "x", 1, 64) == 1 : way == 1 ? !fallocate(out, 0, 0, 4096) : way == 2 ? !fallocate(out, FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE, 0, 4096) : !ftruncate(out, 100));
                _exit(0);
            }
            CHILD_OK(c); CHECK(fstat(out, &st) == 0 && (st.st_mode & 07777) == 0777 && stat("/tmp/setid", &st) == 0 && (st.st_mode & 07777) == 0777);
        }
        close(out);
    }
    unlink("/tmp/setid");
    char knob[8]; CHECK(slurp("/proc/sys/fs/protected_symlinks", knob, sizeof(knob)) == 2 && knob[0] == '1');
    mkdir("/tmp/sticky", 0777); chmod("/tmp/sticky", 01777); CHECK(stat("/tmp/sticky", &st) == 0); mkfile("/tmp/plain", "p");
    if (st.st_mode & S_ISVTX) {   /* a link that somebody else left there is not followed */
        c = fork(); CHECK(c >= 0);
        if (!c) { CHECK(setresuid(1000, 1000, 1000) == 0 && symlink("/tmp/plain", "/tmp/sticky/s") == 0 && access("/tmp/sticky/s", R_OK) == 0); _exit(0); }
        CHILD_OK(c); ERR(open("/tmp/sticky/s", O_RDONLY), EACCES); CHECK(unlink("/tmp/sticky/s") == 0);
    }
    rmdir("/tmp/sticky"); unlink("/tmp/plain");
    printf("[64] KABI2 PASS: O_ASYNC signals need the owner's rights, PR_SET_PDEATHSIG, set-user-ID exec (%s), protected symlinks\n", st.st_mode & S_ISVTX ? "done" : "no such bits here");
}

static void time_up(int number) {   /* the test may be init, which no signal ends that it does not handle */
    (void)number; static const char text[] = "[64] KABI2 FAIL: the time limit ended the test\n";
    if (write(1, text, sizeof(text) - 1) < 0) {}
    _exit(142);
}
int main(int argc, char** argv) {
    self_path = argv[0]; setvbuf(stdout, NULL, _IONBF, 0);
    if (argc == 2 && argv[1][0] == 'S') return set_id_started(argv[1][1] == '1');
    if (argc == 2 && argv[1][0] == '/') return 0;   /* the interpreter of a script (landlock_tests) */
    if (argc == 2 && argv[1][0] == 'L') {   /* exec'd inside the Landlock domain */
        ERR(open("/tmp/ll/other/c", O_RDONLY), EACCES);
        int fd = open("/tmp/ll/ro/b", O_RDONLY); CHECK(fd >= 0); close(fd);
        return 0;
    }
    bool root = argc == 2 && argv[1][0] == 'r';
    signal(SIGALRM, time_up); alarm(300);
    sigpending_limit(); rights(root); vectored(); fdinfo(); semaphores(root); queues(); shared_memory(); mount_api(root);
    if (root) { sysvipc_root(); alarm_wake(); }
    else landlock_tests();
    alarm(0);
    printf("[64] KABI2 ALL PASSED (%s)\n", root ? "root" : "user");
    return 0;
}
