/* nexus-sigunblock: is a signal that arrived while it was blocked delivered when it is unblocked?
 * Wine blocks its signals around every server call and unblocks them right before it sleeps in read() for the
 * answer. A thread-directed signal that arrives in between (SIGUSR1: "suspend yourself and report your registers",
 * sent by the Wine server for SuspendThread / GetThreadContext) must be delivered at the unblock - if the kernel only
 * looks at pending signals when one is sent, the thread sleeps in read() with the signal pending, the thread that
 * asked for the suspend waits for ever, and (Chromium's stack sampler does this to the main thread ten times a
 * second) the program stands still.
 *
 *   nexus-sigunblock [ROUNDS]
 * Each round, in several variants: a thread blocks SIGUSR1, another thread (or another process) sends it with tgkill,
 * the first unblocks it and at once sleeps in a blocking call. The handler must have run within 300 ms of the unblock.
 * Lines start with "SIGUNBLOCK"; the last one counts the failures. */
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
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static volatile double handled_at;
static volatile int handled, futex_word;
static void handler(int number, siginfo_t* info, void* context) { (void)number; (void)info; (void)context; handled_at = now(); handled++; }

static int wake_pipe[2];
static volatile int target_tid, phase;                 /* phase 1: blocked, send now; 2: sent */
static void* sender(void* unused) {
    (void)unused;
    for (;;) {
        while (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != 1) { if (phase < 0) return NULL; usleep(200); }
        syscall(SYS_tgkill, getpid(), target_tid, SIGUSR1);
        __atomic_store_n(&phase, 2, __ATOMIC_RELEASE);
    }
}
/* a helper that ends the sleeper's blocking call after 300 ms, so that a lost signal shows as a late handler */
static void* waker(void* unused) {
    (void)unused; char byte = 1;
    for (;;) {
        while (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != 3) { if (phase < 0) return NULL; usleep(200); }
        usleep(300000);
        if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) == 3) {
            if (write(wake_pipe[1], &byte, 1) != 1) {}
            __atomic_store_n(&futex_word, 1, __ATOMIC_RELEASE); syscall(SYS_futex, &futex_word, FUTEX_WAKE, 1, NULL, NULL, 0);
        }
    }
}

enum { BY_SETMASK_READ, BY_UNBLOCK_READ, BY_SETMASK_POLL, BY_SETMASK_FUTEX, BY_SETMASK_NANOSLEEP, BY_PROCESS_READ, VARIANTS };
static const char* const NAMES[VARIANTS] = {"setmask+read", "unblock+read", "setmask+poll", "setmask+futex", "setmask+nanosleep", "other-process+read"};

static int one(int variant) {
    sigset_t block, old; sigemptyset(&block); sigaddset(&block, SIGUSR1);
    char byte; int before = handled;
    while (read(wake_pipe[0], &byte, 1) == 1) {}       /* non-blocking drain of an earlier wake byte */
    __atomic_store_n(&futex_word, 0, __ATOMIC_RELEASE);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    if (variant == BY_PROCESS_READ) {
        pid_t parent = getpid(); int tid = target_tid; pid_t child = fork();
        if (!child) { syscall(SYS_tgkill, parent, tid, SIGUSR1); _exit(0); }
        waitpid(child, NULL, 0);
    } else {
        __atomic_store_n(&phase, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != 2) usleep(100);
    }
    usleep(2000);                                       /* the signal is pending and blocked now */
    __atomic_store_n(&phase, 3, __ATOMIC_RELEASE);     /* the waker ends the sleep below after 300 ms */
    double unblocked = now();
    if (variant == BY_UNBLOCK_READ) pthread_sigmask(SIG_UNBLOCK, &block, NULL); else pthread_sigmask(SIG_SETMASK, &old, NULL);
    int at_unblock = handled != before;                /* Linux: the handler has run before sigprocmask returned */
    struct pollfd wait = {wake_pipe[0], POLLIN, 0}; struct timespec nap = {0, 300000000};
    int flags;
    switch (variant) {
    case BY_SETMASK_POLL: poll(&wait, 1, 1000); break;
    case BY_SETMASK_FUTEX: syscall(SYS_futex, &futex_word, FUTEX_WAIT, 0, NULL, NULL, 0); break;
    case BY_SETMASK_NANOSLEEP: nanosleep(&nap, NULL); break;
    default:
        flags = 0; (void)flags;
        { struct pollfd p = {wake_pipe[0], POLLIN, 0}; while (poll(&p, 1, 1000) < 0 && errno == EINTR && handled == before) {} }
        break;
    }
    __atomic_store_n(&phase, 0, __ATOMIC_RELEASE);
    double late = handled != before ? (handled_at - unblocked) * 1e3 : -1;
    int ok = handled != before && late < 150;
    if (!ok) printf("SIGUNBLOCK %-20s FAIL handler %s (%.1f ms after the unblock), at unblock: %d\n", NAMES[variant], handled != before ? "late" : "NEVER ran", late, at_unblock);
    return !ok;
}

/* ---- stress: the Wine client pattern on several threads at once ---- */
#define WORKERS 6
static __thread volatile int in_section;              /* this thread has SIGUSR1 blocked right now */
static volatile long violations, stress_handled, stress_rounds, stress_stop;
static int worker_tid[WORKERS], request_pipe[WORKERS][2], answer_pipe[WORKERS][2];
static pthread_mutex_t shared = PTHREAD_MUTEX_INITIALIZER;
static void stress_handler(int number, siginfo_t* info, void* context) {
    (void)number; (void)info; (void)context;
    if (in_section) __atomic_fetch_add(&violations, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&stress_handled, 1, __ATOMIC_RELAXED);
}
static void* echo(void* arg) {                         /* the "server": answers each worker's request */
    struct pollfd fds[WORKERS]; (void)arg;
    for (int i = 0; i < WORKERS; i++) fds[i] = (struct pollfd){request_pipe[i][0], POLLIN, 0};
    while (!stress_stop) {
        if (poll(fds, WORKERS, 100) <= 0) continue;
        for (int i = 0; i < WORKERS; i++) if (fds[i].revents & POLLIN) { char byte; if (read(request_pipe[i][0], &byte, 1) == 1 && write(answer_pipe[i][1], &byte, 1) != 1) {} }
    }
    return NULL;
}
static void* worker(void* arg) {
    int me = (int)(long)arg; sigset_t block, old; sigemptyset(&block); sigaddset(&block, SIGUSR1);
    worker_tid[me] = (int)syscall(SYS_gettid);
    while (!stress_stop) {
        char byte = (char)me;
        pthread_sigmask(SIG_BLOCK, &block, &old); in_section = 1;
        pthread_mutex_lock(&shared);                   /* fd_cache_mutex: a futex wait with the signal blocked */
        if (write(request_pipe[me][1], &byte, 1) == 1) while (read(answer_pipe[me][0], &byte, 1) < 0 && errno == EINTR) {}
        pthread_mutex_unlock(&shared);
        in_section = 0; pthread_sigmask(SIG_SETMASK, &old, NULL);
        __atomic_fetch_add(&stress_rounds, 1, __ATOMIC_RELAXED);
        for (volatile int spin = 0; spin < 2000; spin++) {}
    }
    return NULL;
}
static void* killer(void* unused) {
    (void)unused;
    while (!stress_stop) for (int i = 0; i < WORKERS && !stress_stop; i++) { if (worker_tid[i]) syscall(SYS_tgkill, getpid(), worker_tid[i], SIGUSR1); usleep(150); }
    return NULL;
}
static int stress(int seconds) {
    struct sigaction action; memset(&action, 0, sizeof(action)); action.sa_sigaction = stress_handler; action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGUSR1, &action, NULL);
    pthread_t threads[WORKERS + 2];
    for (int i = 0; i < WORKERS; i++) if (pipe(request_pipe[i]) || pipe(answer_pipe[i])) { perror("pipe"); return 1; }
    pthread_create(&threads[WORKERS], NULL, echo, NULL);
    for (int i = 0; i < WORKERS; i++) pthread_create(&threads[i], NULL, worker, (void*)(long)i);
    pthread_create(&threads[WORKERS + 1], NULL, killer, NULL);
    long last = -1; int stalled = 0;
    for (int second = 0; second < seconds; second++) {
        sleep(1);
        if (stress_rounds == last) stalled++; else stalled = 0;
        last = stress_rounds;
        if (stalled >= 3) break;                           /* nobody moves any more: a lost answer or wake-up */
    }
    printf("SIGUNBLOCK stress           rounds=%ld handlers=%ld handler-while-blocked=%ld stalled=%s\n", stress_rounds, stress_handled, violations, stalled >= 3 ? "YES" : "no");
    stress_stop = 1;
    if (stalled >= 3) { fflush(stdout); return 1; }       /* the threads may never join */
    for (int i = 0; i < WORKERS + 2; i++) pthread_join(threads[i], NULL);
    return violations != 0;
}

int main(int argc, char** argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 20, failures[VARIANTS] = {0}, total = 0;
    struct sigaction action; memset(&action, 0, sizeof(action)); action.sa_sigaction = handler; action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGUSR1, &action, NULL);
    if (pipe2(wake_pipe, 04000 /* O_NONBLOCK */)) { perror("pipe2"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    target_tid = (int)syscall(SYS_gettid);
    pthread_t a, b; pthread_create(&a, NULL, sender, NULL); pthread_create(&b, NULL, waker, NULL);
    for (int round = 0; round < rounds; round++) for (int v = 0; v < VARIANTS; v++) failures[v] += one(v);
    phase = -1;
    for (int v = 0; v < VARIANTS; v++) { printf("SIGUNBLOCK %-20s %d of %d rounds failed\n", NAMES[v], failures[v], rounds); total += failures[v]; }
    pthread_join(a, NULL); pthread_join(b, NULL);
    total += stress(argc > 2 ? atoi(argv[2]) : 12);
    printf("SIGUNBLOCK done failures=%d\n", total);
    return total ? 1 : 0;
}
