/* nexus-ipcbench: what a hand-over between two processes costs - one request and its answer, the pattern under every
 * Wine server call, every Wayland request that waits for its reply and every lock handed from thread to thread.
 *
 *   nexus-ipcbench ipc [ROUNDS]            pipes, a socket pair and a futex pair, each with three client patterns:
 *                                          back to back, 100 us of work between calls, 2 ms asleep between calls
 *   nexus-ipcbench exec COUNT PROGRAM...   start PROGRAM COUNT times and wait for it: ms per start (min, average)
 *
 * In a virtual machine a hand-over to a halted CPU is an inter-processor interrupt and a wake-up from HLT: several
 * exits to the hypervisor. The scheduler's idle poll (process.c) is what this measures. Lines start with "IPCBENCH". */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static void spin(double seconds) { double end = now() + seconds; while (now() < end) {} }
static void nap(long microseconds) { struct timespec t = {microseconds / 1000000, (microseconds % 1000000) * 1000}; nanosleep(&t, NULL); }

/* the client's behaviour between two calls */
static const struct { const char* name; double work; long sleep; int divide; } PATTERNS[] = {
    {"back-to-back", 0, 0, 1}, {"work-100us", 100e-6, 0, 4}, {"sleep-2ms", 0, 2000, 40}};
#define PATTERN_COUNT (sizeof(PATTERNS) / sizeof(PATTERNS[0]))

/* One server process that answers each byte; `waits`: it sleeps in poll() before it reads, as the Wine server does. */
static void descriptors(const char* name, int request_read, int request_write, int reply_read, int reply_write, int rounds, int waits) {
    pid_t child = fork();
    if (child < 0) { perror("fork"); exit(1); }
    if (!child) {
        close(request_write); close(reply_read);
        for (;;) {
            char byte;
            if (waits) { struct pollfd p = {request_read, POLLIN, 0}; if (poll(&p, 1, -1) < 0 && errno != EINTR) _exit(1); }
            ssize_t got = read(request_read, &byte, 1);
            if (got == 0) _exit(0);
            if (got < 0) { if (errno == EINTR) continue; _exit(1); }
            if (write(reply_write, &byte, 1) != 1) _exit(1);
        }
    }
    close(request_read); close(reply_write);
    for (unsigned p = 0; p < PATTERN_COUNT; p++) {
        int count = rounds / PATTERNS[p].divide; double total = 0, worst = 0;
        if (count < 10) count = 10;
        for (int i = 0; i < count + 20; i++) {
            char byte = (char)i;
            double start = now();
            if (write(request_write, &byte, 1) != 1 || read(reply_read, &byte, 1) != 1) { perror(name); exit(1); }
            double took = now() - start;
            if (i >= 20) { total += took; if (took > worst) worst = took; }   /* the first rounds warm up */
            if (PATTERNS[p].work > 0) spin(PATTERNS[p].work);
            if (PATTERNS[p].sleep) nap(PATTERNS[p].sleep);
        }
        printf("IPCBENCH %-12s %-13s rounds=%d us_per_round=%.1f worst_us=%.0f\n", name, PATTERNS[p].name, count, total / count * 1e6, worst * 1e6);
        fflush(stdout);
    }
    close(request_write); close(reply_read);
    int status; waitpid(child, &status, 0);
}

/* two threads of one process handing a token back and forth through futexes (a lock passed between threads) */
static volatile int token, stop;
static long futex(volatile int* word, int op, int value) { return syscall(SYS_futex, word, op, value, NULL, NULL, 0); }
static void* futex_server(void* unused) {
    (void)unused;
    for (;;) {
        while (__atomic_load_n(&token, __ATOMIC_ACQUIRE) != 1) { if (stop) return NULL; futex(&token, FUTEX_WAIT, 0); }
        __atomic_store_n(&token, 0, __ATOMIC_RELEASE); futex(&token, FUTEX_WAKE, 1);
    }
}
static void futexes(int rounds) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, futex_server, NULL)) { perror("pthread_create"); exit(1); }
    for (unsigned p = 0; p < PATTERN_COUNT; p++) {
        int count = rounds / PATTERNS[p].divide; double total = 0, worst = 0;
        if (count < 10) count = 10;
        for (int i = 0; i < count + 20; i++) {
            double start = now();
            __atomic_store_n(&token, 1, __ATOMIC_RELEASE); futex(&token, FUTEX_WAKE, 1);
            while (__atomic_load_n(&token, __ATOMIC_ACQUIRE) != 0) futex(&token, FUTEX_WAIT, 1);
            double took = now() - start;
            if (i >= 20) { total += took; if (took > worst) worst = took; }
            if (PATTERNS[p].work > 0) spin(PATTERNS[p].work);
            if (PATTERNS[p].sleep) nap(PATTERNS[p].sleep);
        }
        printf("IPCBENCH %-12s %-13s rounds=%d us_per_round=%.1f worst_us=%.0f\n", "futex", PATTERNS[p].name, count, total / count * 1e6, worst * 1e6);
        fflush(stdout);
    }
    stop = 1; __atomic_store_n(&token, 2, __ATOMIC_RELEASE); futex(&token, FUTEX_WAKE, 1);
    pthread_join(thread, NULL);
}

/* A server that waits like the Wine server: one epoll set with `idle` descriptors nothing ever happens on (its
 * clients' other threads and waited objects) and the one the request comes in on; after each request it changes the
 * events it waits for on that descriptor and sets them back (the server's set_fd_events). What a round costs must not
 * depend on `idle`. */
static void epolls(int idle, int rounds) {
    int request[2], reply[2];
    struct rlimit limit;
    if (!getrlimit(RLIMIT_NOFILE, &limit) && limit.rlim_cur < (rlim_t)idle + 64) {
        limit.rlim_cur = limit.rlim_max < (rlim_t)idle + 64 ? limit.rlim_max : (rlim_t)idle + 64; setrlimit(RLIMIT_NOFILE, &limit);
    }
    if (pipe(request) || pipe(reply)) { perror("pipe"); exit(1); }
    pid_t child = fork();
    if (child < 0) { perror("fork"); exit(1); }
    if (!child) {
        close(request[1]); close(reply[0]);
        int set = epoll_create1(0), made = 0;
        if (set < 0) _exit(2);
        for (int i = 0; i < idle; i++) {
            int fd = eventfd(0, 0); if (fd < 0) break;
            struct epoll_event e = {.events = EPOLLIN, .data = {.u32 = (uint32_t)(1000 + i)}};
            if (epoll_ctl(set, EPOLL_CTL_ADD, fd, &e)) break;
            made++;
        }
        struct epoll_event e = {.events = EPOLLIN, .data = {.u32 = 1}};
        if (epoll_ctl(set, EPOLL_CTL_ADD, request[0], &e)) _exit(3);
        char byte = (char)(made == idle);                      /* the first answer says whether every idle watch exists */
        for (;;) {
            struct epoll_event events[128];
            int n = epoll_wait(set, events, 128, -1);
            if (n < 0) { if (errno == EINTR) continue; _exit(4); }
            for (int i = 0; i < n; i++) {
                if (events[i].data.u32 != 1) _exit(5);         /* an idle descriptor reported: wrong */
                char in; ssize_t got = read(request[0], &in, 1);
                if (got == 0) _exit(0);
                if (got < 0) _exit(6);
                e.events = 0; if (epoll_ctl(set, EPOLL_CTL_MOD, request[0], &e)) _exit(7);
                e.events = EPOLLIN; if (epoll_ctl(set, EPOLL_CTL_MOD, request[0], &e)) _exit(7);
                if (write(reply[1], &byte, 1) != 1) _exit(8);
            }
        }
    }
    close(request[0]); close(reply[1]);
    double total = 0, worst = 0; char complete = 0, name[32];
    for (int i = 0; i < rounds + 20; i++) {
        char byte = (char)i;
        double start = now();
        if (write(request[1], &byte, 1) != 1 || read(reply[0], &byte, 1) != 1) { perror("epoll round"); exit(1); }
        double took = now() - start;
        if (!i) complete = byte;
        if (i >= 20) { total += took; if (took > worst) worst = took; }
    }
    snprintf(name, sizeof(name), "epoll-%d%s", idle, complete ? "" : "-INCOMPLETE");
    printf("IPCBENCH %-12s %-13s rounds=%d us_per_round=%.1f worst_us=%.0f\n", name, "back-to-back", rounds, total / rounds * 1e6, worst * 1e6);
    fflush(stdout);
    close(request[1]); close(reply[0]);
    int status; waitpid(child, &status, 0);
}

static int run_ipc(int rounds) {
    int a[2], b[2], s[2];
    signal(SIGPIPE, SIG_IGN);
    if (pipe(a) || pipe(b)) { perror("pipe"); return 1; }
    descriptors("pipe", a[0], a[1], b[0], b[1], rounds, 0);
    if (pipe(a) || pipe(b)) { perror("pipe"); return 1; }
    descriptors("pipe+poll", a[0], a[1], b[0], b[1], rounds, 1);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) { perror("socketpair"); return 1; }
    {
        int client = dup(s[0]), server = dup(s[1]);     /* each side reads and writes its own end */
        if (client < 0 || server < 0) { perror("dup"); return 1; }
        descriptors("socketpair", s[1], s[0], client, server, rounds, 1);
    }
    futexes(rounds);
    epolls(8, rounds); epolls(256, rounds); epolls(1024, rounds / 2); epolls(3000, rounds / 4);
    printf("IPCBENCH done cpus=%ld\n", sysconf(_SC_NPROCESSORS_ONLN)); fflush(stdout);
    return 0;
}

static int run_exec(int count, char** argv) {
    double total = 0, best = 1e9;
    for (int i = 0; i < count; i++) {
        double start = now();
        pid_t child = fork();
        if (child < 0) { perror("fork"); return 1; }
        if (!child) { execv(argv[0], argv); perror(argv[0]); _exit(127); }
        int status; if (waitpid(child, &status, 0) < 0) { perror("waitpid"); return 1; }
        double took = now() - start;
        printf("IPCBENCH exec run=%d ms=%.0f status=%d\n", i, took * 1e3, WIFEXITED(status) ? WEXITSTATUS(status) : -1); fflush(stdout);
        if (i) { total += took; if (took < best) best = took; }       /* the first start fills the caches */
    }
    if (count > 1) printf("IPCBENCH exec summary program=%s runs=%d min_ms=%.0f avg_ms=%.0f (without the first)\n", argv[0], count - 1, best * 1e3, total / (count - 1) * 1e3);
    fflush(stdout);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 2 && !strcmp(argv[1], "ipc")) return run_ipc(argc >= 3 ? atoi(argv[2]) : 4000);
    if (argc >= 4 && !strcmp(argv[1], "exec")) return run_exec(atoi(argv[2]), argv + 3);
    fprintf(stderr, "usage: nexus-ipcbench ipc [ROUNDS] | exec COUNT PROGRAM [ARG...]\n");
    return 64;
}
