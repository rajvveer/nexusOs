/* Big-kernel-lock scalability and correctness bench (lock3b, wave 3b). tests/test_x64_lockbench.py boots this as
 * /sbin/init on -smp 1/2/4 (WHPX or TCG) and reads "[64] LOCKBENCH ..." lines.
 *
 * Phases (each announced by "[64] LOCKBENCH PHASE <name> begin|end"; the init sleeps 300 ms around each so the host can
 * take a perfprof snapshot of the big-lock counters at the markers):
 *   micro      per-call throughput with 1..N threads (N = online CPUs, at least 2) for system calls that should not
 *              need the big lock: getrandom, clock_gettime/gettimeofday/time (real syscalls, no vDSO), getpid/gettid/
 *              getppid/getuid, sched_yield, sched_getaffinity, getcpu, nanosleep(0), eventfd and pipe round trips,
 *              epoll_wait/poll/ppoll on a ready eventfd, anonymous mmap+touch+munmap, mprotect, a futex wake, and stat("/")
 *              (a filesystem call, the control). Every result is checked (getrandom bytes differ between calls, eventfd
 *              counts add up, pipe bytes come back in order, ...). Lines: micro op=NAME threads=T ops_s=X scale=Y.
 *   race       correctness under contention: threads hammer one shared eventfd (write 1 / read in semaphore mode) and one
 *              shared pipe (fixed-size records, checked whole and in sequence per writer), a futex ping-pong and
 *              epoll_ctl add/del churn beside epoll_wait; totals must match exactly.
 *   unlocked   the BKL-free paths' semantics: timed futexes (relative, absolute MONOTONIC/REALTIME, expired, EINVAL, EFAULT, a
 *              blocked signal that wakes the waiter must not end or extend the wait), 4 threads mprotect/madvise/mmap/munmap
 *              on one mapping while another reads /proc/self/maps and forks (data verified, DONTNEED reads zero), and an
 *              8 MiB read (stepped, the big lock let go between steps) beside syscall-heavy threads (data verified).
 *   hackbench  hackbench -g 4 -l 200 (10 senders x 10 receivers per group, 100-byte messages, processes) over pipes and
 *              over AF_UNIX socketpairs: wall time; every receiver checks it got exactly its share.
 *   build      a "make -j4": 160 jobs, each fork + exec of this program as a job (reads a 256 KiB input, CPU work, writes
 *              a 64 KiB output, stats 16 "headers"), 4 at a time: wall time; every output is verified.
 * "[64] LOCKBENCH FAIL line=N ..." on any error; "[64] LOCKBENCH DONE" at the end (init then exits 0). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { dprintf(1, "[64] LOCKBENCH FAIL line=%d errno=%d ", __LINE__, errno); dprintf(1, __VA_ARGS__); dprintf(1, "\n"); _exit(99); } while (0)
#define CHECK(x) do { if (!(x)) FAIL("%s", #x); } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void pause_ms(int ms) { struct timespec t = {ms / 1000, (ms % 1000) * 1000000L}; while (nanosleep(&t, &t) && errno == EINTR) {} }
static void phase(const char* name, const char* edge) { printf("[64] LOCKBENCH PHASE %s %s t=%.3f\n", name, edge, now()); pause_ms(300); }
static long cpus;
static double seconds_per_case = 0.5;

/* ---------------- micro ---------------- */
struct worker { int index; int op; volatile int* go; volatile int* stop; uint64_t ops; int efd, pipe[2], sock[2], ep; void* page; uint32_t futex; char error[96]; };
enum { OP_GETRANDOM, OP_CLOCK, OP_GETTIMEOFDAY, OP_TIME, OP_IDS, OP_YIELD, OP_AFFINITY, OP_GETCPU, OP_NANOSLEEP, OP_EVENTFD, OP_PIPE,
       OP_UNIX, OP_EPOLL, OP_POLL, OP_PPOLL, OP_MMAP, OP_MPROTECT, OP_FUTEX, OP_STAT, OP_COUNT };
static const char* op_names[OP_COUNT] = {"getrandom", "clock_gettime", "gettimeofday", "time", "getpid_gettid_getuid", "sched_yield",
    "sched_getaffinity", "getcpu", "nanosleep0", "eventfd_rw", "pipe_rw", "unix_rw", "epoll_wait", "poll", "ppoll", "mmap_munmap", "mprotect",
    "futex_wake", "stat"};
#define WERR(w, ...) do { snprintf((w)->error, sizeof((w)->error), __VA_ARGS__); return; } while (0)
static void one(struct worker* w) {   /* one operation (a few system calls), result checked */
    switch (w->op) {
    case OP_GETRANDOM: {
        uint64_t a[2] = {0, 0}, b[2] = {0, 0};
        if (syscall(SYS_getrandom, a, 16, 0) != 16 || syscall(SYS_getrandom, b, 16, 0) != 16) WERR(w, "getrandom short");
        if (a[0] == b[0] && a[1] == b[1]) WERR(w, "getrandom repeated");
        w->ops += 2; break;
    }
    case OP_CLOCK: { struct timespec t; if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t) || t.tv_nsec >= 1000000000L) WERR(w, "clock_gettime"); w->ops++; break; }
    case OP_GETTIMEOFDAY: { struct timeval t; if (syscall(SYS_gettimeofday, &t, NULL) || t.tv_usec >= 1000000) WERR(w, "gettimeofday"); w->ops++; break; }
    case OP_TIME: { time_t t = 0; long v = syscall(SYS_time, &t); if (v <= 0 || v != t) WERR(w, "time"); w->ops++; break; }
    case OP_IDS:
        if (syscall(SYS_getpid) != getpid() || syscall(SYS_gettid) <= 0 || syscall(SYS_getuid) < 0 || syscall(SYS_getppid) < 0) WERR(w, "ids");
        w->ops += 4; break;
    case OP_YIELD: if (syscall(SYS_sched_yield)) WERR(w, "sched_yield"); w->ops++; break;
    case OP_AFFINITY: { cpu_set_t set; long n = syscall(SYS_sched_getaffinity, 0, sizeof(set), &set); if (n <= 0 || !CPU_COUNT(&set)) WERR(w, "sched_getaffinity %ld", n); w->ops++; break; }
    case OP_GETCPU: { unsigned c = 99, node = 99; if (syscall(SYS_getcpu, &c, &node, NULL) || c >= (unsigned)cpus + 64 || node) WERR(w, "getcpu"); w->ops++; break; }
    case OP_NANOSLEEP: { struct timespec t = {0, 0}; if (syscall(SYS_nanosleep, &t, NULL)) WERR(w, "nanosleep"); w->ops++; break; }
    case OP_EVENTFD: {
        uint64_t v = 3; if (write(w->efd, &v, 8) != 8) WERR(w, "eventfd write");
        v = 0; if (read(w->efd, &v, 8) != 8 || v != 3) WERR(w, "eventfd read %llu", (unsigned long long)v);
        w->ops += 2; break;
    }
    case OP_PIPE: {
        uint32_t v = (uint32_t)w->ops; if (write(w->pipe[1], &v, 4) != 4) WERR(w, "pipe write");
        uint32_t back = ~v; if (read(w->pipe[0], &back, 4) != 4 || back != v) WERR(w, "pipe read");
        w->ops += 2; break;
    }
    case OP_UNIX: {
        uint32_t v = (uint32_t)w->ops; if (send(w->sock[0], &v, 4, 0) != 4) WERR(w, "unix send");
        uint32_t back = ~v; if (recv(w->sock[1], &back, 4, 0) != 4 || back != v) WERR(w, "unix recv");
        w->ops += 2; break;
    }
    case OP_EPOLL: { struct epoll_event e; if (epoll_wait(w->ep, &e, 1, 0) != 1 || !(e.events & EPOLLIN) || e.data.u32 != 77) WERR(w, "epoll_wait"); w->ops++; break; }
    case OP_POLL: { struct pollfd p = {w->efd, POLLIN, 0}; if (poll(&p, 1, 0) != 1 || !(p.revents & POLLIN)) WERR(w, "poll"); w->ops++; break; }
    case OP_PPOLL: { struct pollfd p = {w->efd, POLLIN, 0}; struct timespec t = {0, 0}; if (ppoll(&p, 1, &t, NULL) != 1 || !(p.revents & POLLIN)) WERR(w, "ppoll"); w->ops++; break; }
    case OP_MMAP: {
        volatile uint8_t* p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) WERR(w, "mmap");
        if (p[100]) WERR(w, "mmap not zero");
        p[100] = 5; if (p[100] != 5 || munmap((void*)p, 4096)) WERR(w, "munmap");
        w->ops += 2; break;
    }
    case OP_MPROTECT: {
        if (mprotect(w->page, 4096, PROT_READ)) WERR(w, "mprotect r");
        if (mprotect(w->page, 4096, PROT_READ | PROT_WRITE)) WERR(w, "mprotect rw");
        ((volatile uint8_t*)w->page)[8]++; w->ops += 2; break;
    }
    case OP_FUTEX: if (syscall(SYS_futex, &w->futex, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0) != 0) WERR(w, "futex"); w->ops++; break;
    case OP_STAT: { struct stat s; if (stat("/", &s) || !S_ISDIR(s.st_mode)) WERR(w, "stat"); w->ops++; break; }
    }
}
static void* micro_thread(void* argument) {
    struct worker* w = argument;
    while (!*w->go) __asm__ volatile("pause");
    while (!*w->stop && !w->error[0]) for (int i = 0; i < 32 && !w->error[0]; i++) one(w);
    return NULL;
}
static void worker_setup(struct worker* w, int op) {
    memset(w, 0, sizeof(*w)); w->op = op; w->efd = w->pipe[0] = w->pipe[1] = w->sock[0] = w->sock[1] = w->ep = -1;
    if (op == OP_EVENTFD) CHECK((w->efd = eventfd(0, EFD_CLOEXEC)) >= 0);
    if (op == OP_EPOLL || op == OP_POLL || op == OP_PPOLL) {
        CHECK((w->efd = eventfd(1, EFD_CLOEXEC)) >= 0);   /* stays readable */
        if (op == OP_EPOLL) { CHECK((w->ep = epoll_create1(EPOLL_CLOEXEC)) >= 0); struct epoll_event e = {EPOLLIN, {.u32 = 77}}; CHECK(epoll_ctl(w->ep, EPOLL_CTL_ADD, w->efd, &e) == 0); }
    }
    if (op == OP_PIPE) CHECK(pipe2(w->pipe, O_CLOEXEC) == 0);
    if (op == OP_UNIX) CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, w->sock) == 0);
    if (op == OP_MPROTECT) CHECK((w->page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) != MAP_FAILED);
}
static void worker_teardown(struct worker* w) {
    int fds[] = {w->efd, w->pipe[0], w->pipe[1], w->sock[0], w->sock[1], w->ep};
    for (unsigned i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) if (fds[i] >= 0) close(fds[i]);
    if (w->page) munmap(w->page, 4096);
}
static double micro_case(int op, int threads) {
    struct worker w[16]; pthread_t t[16]; volatile int go = 0, stop = 0;
    for (int i = 0; i < threads; i++) { worker_setup(&w[i], op); w[i].index = i; w[i].go = &go; w[i].stop = &stop; CHECK(pthread_create(&t[i], NULL, micro_thread, &w[i]) == 0); }
    double start = now(); go = 1; pause_ms((int)(seconds_per_case * 1000)); stop = 1;
    uint64_t total = 0;
    for (int i = 0; i < threads; i++) { CHECK(pthread_join(t[i], NULL) == 0); if (w[i].error[0]) FAIL("micro %s: %s", op_names[op], w[i].error); total += w[i].ops; worker_teardown(&w[i]); }
    return total / (now() - start);
}
static void micro(void) {
    phase("micro", "begin");
    int counts[3] = {1, 2, (int)cpus}, n = cpus > 2 ? 3 : 2;
    for (int op = 0; op < OP_COUNT; op++) {
        double base = 0;
        for (int k = 0; k < n; k++) {
            double rate = micro_case(op, counts[k]); if (!k) base = rate;
            printf("[64] LOCKBENCH micro op=%s threads=%d ops_s=%.0f scale=%.2f\n", op_names[op], counts[k], rate, base > 0 ? rate / base : 0);
        }
    }
    phase("micro", "end");
}

/* ---------------- race ---------------- */
#define RACE_THREADS 4
#define RACE_N 20000
static int race_efd, race_pipe[2], race_ep; static volatile uint32_t race_futex; static volatile int race_stop;
struct record { uint32_t writer, sequence, check, pad[13]; };   /* 64 bytes <= PIPE_BUF: written atomically */
static void* race_efd_writer(void* a) { (void)a; for (int i = 0; i < RACE_N; i++) { uint64_t v = 1; CHECK(write(race_efd, &v, 8) == 8); } return NULL; }
static void* race_efd_reader(void* a) {
    uint64_t* got = a;
    for (int i = 0; i < RACE_N; i++) { uint64_t v = 0; CHECK(read(race_efd, &v, 8) == 8 && v == 1); (*got)++; }
    return NULL;
}
static void* race_pipe_writer(void* a) {
    uint32_t id = (uint32_t)(uintptr_t)a;
    for (uint32_t i = 0; i < RACE_N / 4; i++) { struct record r = {id, i, id * 2654435761U ^ i, {0}}; CHECK(write(race_pipe[1], &r, sizeof(r)) == sizeof(r)); }
    return NULL;
}
static void* race_futex_partner(void* a) {   /* ping-pong: wait for odd, set even */
    (void)a;
    for (uint32_t i = 0; i < 2000; i++) {
        while (__atomic_load_n(&race_futex, __ATOMIC_ACQUIRE) != 2 * i + 1) syscall(SYS_futex, &race_futex, FUTEX_WAIT_PRIVATE, 2 * i, NULL, NULL, 0);
        __atomic_store_n(&race_futex, 2 * i + 2, __ATOMIC_RELEASE); syscall(SYS_futex, &race_futex, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
    }
    return NULL;
}
static void* race_epoll_churn(void* a) {   /* add/del a second eventfd while another thread waits on the set */
    (void)a; int extra = eventfd(0, EFD_CLOEXEC); CHECK(extra >= 0);
    for (int i = 0; i < 3000; i++) {
        struct epoll_event e = {EPOLLIN, {.u32 = 2}};
        CHECK(epoll_ctl(race_ep, EPOLL_CTL_ADD, extra, &e) == 0); CHECK(epoll_ctl(race_ep, EPOLL_CTL_DEL, extra, NULL) == 0);
    }
    close(extra); return NULL;
}
static void* race_epoll_waiter(void* a) {
    int* hits = a;
    while (!race_stop) {
        struct epoll_event e[4]; int n = epoll_wait(race_ep, e, 4, 5);
        CHECK(n >= 0 || errno == EINTR);
        for (int i = 0; i < n; i++) { CHECK(e[i].data.u32 == 1 || e[i].data.u32 == 2); if (e[i].data.u32 == 1) { uint64_t v; CHECK(read(race_efd, &v, 8) == 8); (*hits)++; } }
    }
    return NULL;
}
static void race(void) {
    phase("race", "begin");
    double start = now();
    /* one eventfd (semaphore mode), RACE_THREADS writers and readers */
    CHECK((race_efd = eventfd(0, EFD_SEMAPHORE | EFD_CLOEXEC)) >= 0);
    pthread_t w[RACE_THREADS], r[RACE_THREADS]; uint64_t got[RACE_THREADS] = {0};
    for (int i = 0; i < RACE_THREADS; i++) { CHECK(pthread_create(&w[i], NULL, race_efd_writer, NULL) == 0); CHECK(pthread_create(&r[i], NULL, race_efd_reader, &got[i]) == 0); }
    uint64_t sum = 0; for (int i = 0; i < RACE_THREADS; i++) { pthread_join(w[i], NULL); pthread_join(r[i], NULL); sum += got[i]; }
    uint64_t left = 0; CHECK(fcntl(race_efd, F_SETFL, O_NONBLOCK) == 0); CHECK(read(race_efd, &left, 8) < 0 && errno == EAGAIN);
    CHECK(sum == (uint64_t)RACE_THREADS * RACE_N); close(race_efd);
    /* one pipe, 4 writers of 64-byte records, one reader: every record whole, per-writer sequence in order */
    CHECK(pipe2(race_pipe, O_CLOEXEC) == 0);
    pthread_t pw[4]; for (uintptr_t i = 0; i < 4; i++) CHECK(pthread_create(&pw[i], NULL, race_pipe_writer, (void*)i) == 0);
    uint32_t next[4] = {0};
    for (int k = 0; k < RACE_N; k++) {
        struct record rec; size_t have = 0;
        while (have < sizeof(rec)) { ssize_t n = read(race_pipe[0], (char*)&rec + have, sizeof(rec) - have); CHECK(n > 0); have += (size_t)n; }
        CHECK(rec.writer < 4 && rec.sequence == next[rec.writer] && rec.check == (rec.writer * 2654435761U ^ rec.sequence)); next[rec.writer]++;
    }
    for (int i = 0; i < 4; i++) { pthread_join(pw[i], NULL); CHECK(next[i] == RACE_N / 4); }
    close(race_pipe[0]); close(race_pipe[1]);
    /* futex ping-pong */
    pthread_t fp; race_futex = 0; CHECK(pthread_create(&fp, NULL, race_futex_partner, NULL) == 0);
    for (uint32_t i = 0; i < 2000; i++) {
        __atomic_store_n(&race_futex, 2 * i + 1, __ATOMIC_RELEASE); syscall(SYS_futex, &race_futex, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
        while (__atomic_load_n(&race_futex, __ATOMIC_ACQUIRE) != 2 * i + 2) syscall(SYS_futex, &race_futex, FUTEX_WAIT_PRIVATE, 2 * i + 1, NULL, NULL, 0);
    }
    pthread_join(fp, NULL); CHECK(race_futex == 4000);
    /* epoll: churn the interest list while a waiter consumes events written by this thread */
    CHECK((race_efd = eventfd(0, EFD_SEMAPHORE | EFD_CLOEXEC)) >= 0 && (race_ep = epoll_create1(EPOLL_CLOEXEC)) >= 0);
    struct epoll_event e = {EPOLLIN, {.u32 = 1}}; CHECK(epoll_ctl(race_ep, EPOLL_CTL_ADD, race_efd, &e) == 0);
    int hits = 0; race_stop = 0; pthread_t churn, waiter;
    CHECK(pthread_create(&churn, NULL, race_epoll_churn, NULL) == 0 && pthread_create(&waiter, NULL, race_epoll_waiter, &hits) == 0);
    for (int i = 0; i < 3000; i++) { uint64_t v = 1; CHECK(write(race_efd, &v, 8) == 8); if (!(i & 63)) sched_yield(); }
    pthread_join(churn, NULL);
    double until = now() + 10; while (__atomic_load_n(&hits, __ATOMIC_RELAXED) < 3000 && now() < until) pause_ms(2);
    race_stop = 1; pthread_join(waiter, NULL); CHECK(hits == 3000);
    close(race_ep); close(race_efd);
    printf("[64] LOCKBENCH race ok eventfd=%d pipe_records=%d futex_rounds=2000 epoll_events=%d seconds=%.3f\n", RACE_THREADS * RACE_N, RACE_N, hits, now() - start);
    phase("race", "end");
}

/* ---------------- unlocked paths: timed futexes, anonymous VM ops, big reads (lock3b) ---------------- */
static double since(double t) { return now() - t; }
static volatile int sig_hits;
static void on_usr1(int s) { (void)s; sig_hits++; }
static volatile uint32_t tf_word; static volatile int tf_tid;
static void* timed_futex_waiter(void* a) {   /* blocks SIGUSR1: the signal sent meanwhile must neither end nor extend the wait */
    double* took = a; sigset_t set; sigemptyset(&set); sigaddset(&set, SIGUSR1); pthread_sigmask(SIG_BLOCK, &set, NULL);
    tf_tid = (int)syscall(SYS_gettid);
    struct timespec rel = {0, 200000000}; double t = now();
    long r = syscall(SYS_futex, &tf_word, FUTEX_WAIT_PRIVATE, 0, &rel, NULL, 0);
    *took = since(t); CHECK(r == -1 && errno == ETIMEDOUT);
    return NULL;
}
struct vmw { int index; uint8_t* base; int rounds; char error[80]; };
static void* vm_worker(void* a) {   /* its own 16 pages of a shared mapping: write, mprotect r/rw, verify, DONTNEED -> zero */
    struct vmw* w = a; uint8_t* p = w->base + (size_t)w->index * 16 * 4096;
    for (int round = 0; round < w->rounds; round++) {
        for (int i = 0; i < 16; i++) memset(p + i * 4096, (uint8_t)(w->index * 31 + round + i), 4096);
        if (mprotect(p, 16 * 4096, PROT_READ)) { snprintf(w->error, sizeof(w->error), "mprotect r"); return NULL; }
        for (int i = 0; i < 16; i++) if (p[i * 4096 + 77] != (uint8_t)(w->index * 31 + round + i)) { snprintf(w->error, sizeof(w->error), "data after mprotect"); return NULL; }
        if (mprotect(p, 16 * 4096, PROT_READ | PROT_WRITE)) { snprintf(w->error, sizeof(w->error), "mprotect rw"); return NULL; }
        if (round % 4 == 3) {
            if (madvise(p, 16 * 4096, MADV_DONTNEED)) { snprintf(w->error, sizeof(w->error), "madvise"); return NULL; }
            for (int i = 0; i < 16; i++) if (p[i * 4096 + 5]) { snprintf(w->error, sizeof(w->error), "not zero after DONTNEED"); return NULL; }
        }
        void* q = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);   /* insert/free churn */
        if (q == MAP_FAILED) { snprintf(w->error, sizeof(w->error), "mmap"); return NULL; }
        ((volatile uint8_t*)q)[4096] = 1; munmap(q, 3 * 4096);
    }
    return NULL;
}
static volatile int vm_stop;
static void* vm_observer(void* a) {   /* /proc/self/maps (a BKL reader of the VMA list) and forks (VMA copy) while they run */
    int* forks = a; static char buffer[65536];
    while (!vm_stop) {
        int fd = open("/proc/self/maps", O_RDONLY); CHECK(fd >= 0);
        ssize_t n; while ((n = read(fd, buffer, sizeof(buffer))) > 0) {}
        CHECK(n == 0); close(fd);
        pid_t c = fork(); CHECK(c >= 0);
        if (!c) _exit(0);
        int status; CHECK(waitpid(c, &status, 0) == c && WIFEXITED(status)); (*forks)++;
    }
    return NULL;
}
static uint8_t* big_expected;
static void* big_reader(void* a) {
    int* ok = a; uint8_t* buffer = malloc(8 << 20); CHECK(buffer);
    for (int k = 0; k < 4; k++) {
        int fd = open("/tmp/lockbench/big", O_RDONLY); CHECK(fd >= 0);
        ssize_t got = read(fd, buffer, 8 << 20); close(fd);
        CHECK(got == (8 << 20) && !memcmp(buffer, big_expected, 8 << 20)); (*ok)++;
    }
    free(buffer); return NULL;
}
static void* syscall_spinner(void* a) { uint64_t* n = a; while (!vm_stop) { syscall(SYS_getppid); struct stat st; stat("/", &st); (*n)++; } return NULL; }
static void unlocked(void) {
    phase("unlocked", "begin");
    double start = now();
    /* timed futexes on the fast path: relative and absolute (MONOTONIC, REALTIME) timeouts, expired, EINVAL, EFAULT */
    { uint32_t w = 0; struct timespec rel = {0, 20000000}; double t = now();
      CHECK(syscall(SYS_futex, &w, FUTEX_WAIT_PRIVATE, 0, &rel, NULL, 0) == -1 && errno == ETIMEDOUT); double d = since(t); CHECK(d >= 0.019 && d < 0.5);
      struct timespec abs; clock_gettime(CLOCK_MONOTONIC, &abs); abs.tv_nsec += 15000000; if (abs.tv_nsec >= 1000000000) { abs.tv_sec++; abs.tv_nsec -= 1000000000; }
      t = now(); CHECK(syscall(SYS_futex, &w, FUTEX_WAIT_BITSET_PRIVATE, 0, &abs, NULL, FUTEX_BITSET_MATCH_ANY) == -1 && errno == ETIMEDOUT); d = since(t); CHECK(d >= 0.013 && d < 0.5);
      clock_gettime(CLOCK_REALTIME, &abs); abs.tv_nsec += 15000000; if (abs.tv_nsec >= 1000000000) { abs.tv_sec++; abs.tv_nsec -= 1000000000; }
      t = now(); CHECK(syscall(SYS_futex, &w, FUTEX_WAIT_BITSET_PRIVATE | FUTEX_CLOCK_REALTIME, 0, &abs, NULL, FUTEX_BITSET_MATCH_ANY) == -1 && errno == ETIMEDOUT); d = since(t); CHECK(d >= 0.010 && d < 0.5);
      clock_gettime(CLOCK_MONOTONIC, &abs); abs.tv_sec -= 1;   /* already expired, value matches: ETIMEDOUT; value differs: EAGAIN first */
      CHECK(syscall(SYS_futex, &w, FUTEX_WAIT_BITSET_PRIVATE, 0, &abs, NULL, FUTEX_BITSET_MATCH_ANY) == -1 && errno == ETIMEDOUT);
      CHECK(syscall(SYS_futex, &w, FUTEX_WAIT_BITSET_PRIVATE, 1, &abs, NULL, FUTEX_BITSET_MATCH_ANY) == -1 && errno == EAGAIN);
      rel.tv_nsec = 2000000000L; CHECK(syscall(SYS_futex, &w, FUTEX_WAIT_PRIVATE, 0, &rel, NULL, 0) == -1 && errno == EINVAL);
      CHECK(syscall(SYS_futex, &w, FUTEX_WAIT_PRIVATE, 0, (void*)8, NULL, 0) == -1 && errno == EFAULT); }
    /* a blocked signal wakes a timed waiter (wake_process): the wait goes on to its deadline, neither shorter nor restarted */
    { struct sigaction sa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = on_usr1; sigaction(SIGUSR1, &sa, NULL);
      double took = 0; pthread_t t; tf_word = 0; tf_tid = 0; CHECK(pthread_create(&t, NULL, timed_futex_waiter, &took) == 0);
      while (!tf_tid) pause_ms(1);
      pause_ms(150); syscall(SYS_tgkill, getpid(), tf_tid, SIGUSR1);
      pthread_join(t, NULL); CHECK(took >= 0.199 && took < 0.33); }   /* (a restarted timeout: >= 0.35) */
    /* anonymous VM ops: 4 workers on one shared mapping while /proc/self/maps is read and the process forks */
    int forks = 0; uint8_t* base = mmap(NULL, 4 * 16 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); CHECK(base != MAP_FAILED);
    struct vmw w[4]; pthread_t vt[4], obs; vm_stop = 0;
    CHECK(pthread_create(&obs, NULL, vm_observer, &forks) == 0);
    for (int i = 0; i < 4; i++) { memset(&w[i], 0, sizeof(w[i])); w[i].index = i; w[i].base = base; w[i].rounds = 400; CHECK(pthread_create(&vt[i], NULL, vm_worker, &w[i]) == 0); }
    for (int i = 0; i < 4; i++) { pthread_join(vt[i], NULL); if (w[i].error[0]) FAIL("vm worker %d: %s", i, w[i].error); }
    vm_stop = 1; pthread_join(obs, NULL); CHECK(munmap(base, 4 * 16 * 4096) == 0);
    /* a big read (stepped, the big lock let go between steps) beside syscall-heavy threads: the data is exact */
    big_expected = malloc(8 << 20); CHECK(big_expected);
    for (size_t i = 0; i < (8u << 20); i++) big_expected[i] = (uint8_t)(i * 7 + (i >> 13));
    int fd = open("/tmp/lockbench/big", O_WRONLY | O_CREAT | O_TRUNC, 0644); CHECK(fd >= 0);
    CHECK(write(fd, big_expected, 8 << 20) == (8 << 20)); CHECK(close(fd) == 0);
    int reads[2] = {0, 0}; uint64_t spins[2] = {0, 0}; pthread_t br[2], sp[2]; vm_stop = 0;
    for (int i = 0; i < 2; i++) { CHECK(pthread_create(&sp[i], NULL, syscall_spinner, &spins[i]) == 0); CHECK(pthread_create(&br[i], NULL, big_reader, &reads[i]) == 0); }
    for (int i = 0; i < 2; i++) pthread_join(br[i], NULL);
    vm_stop = 1; for (int i = 0; i < 2; i++) pthread_join(sp[i], NULL);
    CHECK(reads[0] == 4 && reads[1] == 4); unlink("/tmp/lockbench/big"); free(big_expected);
    printf("[64] LOCKBENCH unlocked ok timed_futex=8 vm_rounds=1600 forks=%d big_reads=8 spinner_calls=%llu seconds=%.3f\n", forks,
           (unsigned long long)(spins[0] + spins[1]), since(start));
    phase("unlocked", "end");
}

/* ---------------- hackbench ---------------- */
#define HB_GROUPS 4
#define HB_PAIRS 10
#define HB_LOOPS 200
#define HB_MSG 100
static void hb_receiver(int fd, unsigned expect) {
    char buffer[HB_MSG * 16]; uint64_t bytes = 0, need = (uint64_t)expect * HB_MSG;
    while (bytes < need) { ssize_t n = read(fd, buffer, sizeof(buffer) < need - bytes ? sizeof(buffer) : need - bytes); if (n <= 0) FAIL("hackbench read %zd", n); bytes += (uint64_t)n; }
    _exit(0);
}
static double hackbench(int sockets) {
    double start = now(); pid_t pids[HB_GROUPS * HB_PAIRS * 2]; int count = 0;
    for (int g = 0; g < HB_GROUPS; g++) {
        int wr[HB_PAIRS];
        for (int i = 0; i < HB_PAIRS; i++) {
            int fds[2];
            if (sockets) CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0); else CHECK(pipe(fds) == 0);
            pid_t p = fork(); CHECK(p >= 0);
            if (!p) { close(fds[1]); for (int k = 0; k < i; k++) close(wr[k]); hb_receiver(fds[0], HB_PAIRS * HB_LOOPS); }
            close(fds[0]); wr[i] = fds[1]; pids[count++] = p;
        }
        for (int s = 0; s < HB_PAIRS; s++) {
            pid_t p = fork(); CHECK(p >= 0);
            if (!p) {
                char msg[HB_MSG]; memset(msg, 's', sizeof(msg));
                for (int l = 0; l < HB_LOOPS; l++) for (int i = 0; i < HB_PAIRS; i++)
                    for (size_t done = 0; done < sizeof(msg);) { ssize_t n = write(wr[i], msg + done, sizeof(msg) - done); if (n <= 0) FAIL("hackbench write"); done += (size_t)n; }
                _exit(0);
            }
            pids[count++] = p;
        }
        for (int i = 0; i < HB_PAIRS; i++) close(wr[i]);
    }
    for (int i = 0; i < count; i++) { int status; CHECK(waitpid(pids[i], &status, 0) == pids[i]); if (!WIFEXITED(status) || WEXITSTATUS(status)) FAIL("hackbench child status %#x", status); }
    return now() - start;
}

/* ---------------- build (make -j4) ---------------- */
#define JOBS 160
#define JOB_INPUT (256 * 1024)
#define JOB_OUTPUT (64 * 1024)
static uint64_t mix(uint64_t h, const uint8_t* p, size_t n) { for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ULL; return h; }
static int job(int index) {   /* runs as an exec'ed child: argv = lockbench-job INDEX */
    static uint8_t in[JOB_INPUT], out[JOB_OUTPUT];
    char path[64]; snprintf(path, sizeof(path), "/tmp/lockbench/src%d", index % 8);
    int fd = open(path, O_RDONLY); if (fd < 0) return 2;
    size_t have = 0; while (have < sizeof(in)) { ssize_t n = read(fd, in + have, sizeof(in) - have); if (n <= 0) return 3; have += (size_t)n; }
    close(fd);
    for (int k = 0; k < 16; k++) { struct stat s; snprintf(path, sizeof(path), "/tmp/lockbench/src%d", k % 8); if (stat(path, &s) || s.st_size != JOB_INPUT) return 4; }
    uint64_t h = 0xCBF29CE484222325ULL; for (int round = 0; round < 8; round++) h = mix(h, in, sizeof(in));   /* the "compiler" (~2 ms) */
    for (size_t i = 0; i < sizeof(out); i += 8) { h = h * 6364136223846793005ULL + 1442695040888963407ULL; memcpy(out + i, &h, 8); }
    snprintf(path, sizeof(path), "/tmp/lockbench/out%d", index);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (fd < 0) return 5;
    if (write(fd, out, sizeof(out)) != (ssize_t)sizeof(out)) return 6;
    uint64_t tag = mix(0xCBF29CE484222325ULL, out, sizeof(out)); if (write(fd, &tag, 8) != 8) return 7;
    return close(fd) ? 8 : 0;
}
static void build_prepare(void) {
    mkdir("/tmp", 0777); mkdir("/tmp/lockbench", 0755);
    static uint8_t data[JOB_INPUT];
    for (int k = 0; k < 8; k++) {
        for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i * 131 + k * 7 + (i >> 9));
        char path[64]; snprintf(path, sizeof(path), "/tmp/lockbench/src%d", k);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644); CHECK(fd >= 0);
        CHECK(write(fd, data, sizeof(data)) == (ssize_t)sizeof(data)); CHECK(close(fd) == 0);
    }
}
static double build(int parallel) {
    double start = now(); int next = 0, running = 0, finished = 0;
    while (finished < JOBS) {
        while (running < parallel && next < JOBS) {
            pid_t p = fork(); CHECK(p >= 0);
            if (!p) { char index[16]; snprintf(index, sizeof(index), "%d", next); char* argv[] = {"lockbench-job", index, NULL}; char* envp[] = {NULL}; execve("/sbin/init", argv, envp); _exit(127); }
            next++; running++;
        }
        int status; pid_t done = wait(&status); CHECK(done > 0);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) FAIL("build job status %#x", status);
        running--; finished++;
    }
    double took = now() - start;
    for (int i = 0; i < JOBS; i++) {   /* verify every output */
        char path[64]; snprintf(path, sizeof(path), "/tmp/lockbench/out%d", i);
        static uint8_t out[JOB_OUTPUT]; uint64_t tag = 0; int fd = open(path, O_RDONLY); CHECK(fd >= 0);
        CHECK(read(fd, out, sizeof(out)) == (ssize_t)sizeof(out) && read(fd, &tag, 8) == 8); close(fd);
        CHECK(tag == mix(0xCBF29CE484222325ULL, out, sizeof(out))); CHECK(unlink(path) == 0);
    }
    return took;
}

int main(int argc, char** argv) {
    if (argc >= 2 && !strcmp(argv[0], "lockbench-job")) return job(atoi(argv[1]));
    setvbuf(stdout, NULL, _IONBF, 0);
    cpus = sysconf(_SC_NPROCESSORS_ONLN); if (cpus < 1) cpus = 1; if (cpus > 16) cpus = 16;
    const char* only = getenv("LOCKBENCH");   /* the harness may restrict the phases (kernel option init.env is not needed: default all) */
    int fd = open("/nexus/lockbench.cfg", O_RDONLY); char cfg[128] = {0};
    if (fd >= 0) { ssize_t n = read(fd, cfg, sizeof(cfg) - 1); if (n > 0) cfg[n] = 0; close(fd); only = cfg; }
    if (only && strstr(only, "quick")) seconds_per_case = 0.25;
    printf("[64] LOCKBENCH start cpus=%ld config=%s\n", cpus, only ? only : "all");
    double t0 = now();
    if (!only || strstr(only, "micro")) micro();
    if (!only || strstr(only, "race")) race();
    if (!only || strstr(only, "unlocked")) { mkdir("/tmp", 0777); mkdir("/tmp/lockbench", 0755); unlocked(); }
    if (!only || strstr(only, "hackbench")) {
        phase("hackbench", "begin");
        double p = hackbench(0), s = hackbench(1);
        printf("[64] LOCKBENCH hackbench pipe_s=%.3f socket_s=%.3f groups=%d pairs=%d loops=%d\n", p, s, HB_GROUPS, HB_PAIRS, HB_LOOPS);
        phase("hackbench", "end");
    }
    if (!only || strstr(only, "build")) {
        build_prepare();
        phase("build", "begin");
        double j4 = build(4);
        printf("[64] LOCKBENCH build jobs=%d parallel=4 wall_s=%.3f\n", JOBS, j4);
        phase("build", "end");
    }
    printf("[64] LOCKBENCH DONE total_s=%.1f\n", now() - t0);
    return 0;
}
