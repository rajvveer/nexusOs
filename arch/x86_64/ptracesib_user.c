/* nexus-ptracesib: what the Wine server does to read another process's memory, timed.
 * The server is not an ancestor of its clients: each client allows it with prctl(PR_SET_PTRACER, server pid); the
 * server then does PTRACE_ATTACH on a thread of the client, waits for its SIGSTOP stop with wait4(tid, WUNTRACED |
 * __WALL) under a 3 s alarm, reads /proc/PID/mem (or PTRACE_PEEKDATA) and detaches. If the wait does not return, the
 * single-threaded server - and with it every Windows process - stands still for 3 seconds per call.
 *
 *   nexus-ptracesib [ROUNDS]
 *   nexus-ptracesib storm [CYCLES]
 * storm: no memory read and no printing between the calls - SIGUSR1 to the thread (Wine's suspend signal; the client
 * handles it with a pipe round trip), attach, wait for the stop, PTRACE_PEEKUSER of the debug registers, detach, and
 * at once the same again on the same thread, CYCLES times over all threads. A kernel that mixes up the second attach
 * with the stop the thread has not left yet makes the wait run into the 3 s watchdog; one that leaves the attach's
 * SIGSTOP queued after a detach stops the whole client for good ("State: T"). Both are counted.
 * A parent starts a "client" (several threads; the main one sleeps in read(), another spins in user mode, another
 * sleeps in a futex) and a "server" sibling that attaches to each of them in turn. Lines start with "PTRACESIB". */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PR_SET_PTRACER
#define PR_SET_PTRACER 0x59616d61
#endif

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static volatile uint64_t secret = 0x1122334455667788ULL;
static volatile int futex_word, spin_stop;
static volatile uint64_t spins, handled;
static int tids[3];
static int self_pipe[2];
/* like Wine's SIGUSR1 handler: a few system calls before it returns */
static void on_usr1(int number) {
    (void)number; char byte = 1; int saved = errno;
    if (write(self_pipe[1], &byte, 1) == 1 && read(self_pipe[0], &byte, 1) == 1) __atomic_add_fetch(&handled, 1, __ATOMIC_RELAXED);
    errno = saved;
}

static void* spinner(void* unused) { (void)unused; tids[1] = (int)syscall(SYS_gettid); while (!spin_stop) __atomic_add_fetch(&spins, 1, __ATOMIC_RELAXED); return NULL; }
static void* sleeper(void* unused) { (void)unused; tids[2] = (int)syscall(SYS_gettid); syscall(SYS_futex, &futex_word, FUTEX_WAIT, 0, NULL, NULL, 0); return NULL; }

static volatile sig_atomic_t alarmed;
static void on_alarm(int number) { (void)number; alarmed = 1; }

/* the server's suspend_for_ptrace + read_process_memory + resume_after_ptrace for one thread */
static int probe(const char* what, pid_t pid, pid_t tid, uint64_t address) {
    double start = now(); int status = 0; uint64_t value = 0; const char* how = "mem";
    if (ptrace(PTRACE_ATTACH, tid, 0, 0) == -1) { printf("PTRACESIB %-8s FAIL attach errno=%d (%s)\n", what, errno, strerror(errno)); return 1; }
    alarmed = 0; alarm(3);
    pid_t got;
    for (;;) {
        got = wait4(tid, &status, WUNTRACED | __WALL, NULL);
        if (got == -1 && errno == EINTR && !alarmed) continue;
        if (got > 0 && WIFSTOPPED(status) && WSTOPSIG(status) != SIGSTOP) { ptrace(PTRACE_CONT, tid, (void*)1, (void*)(long)WSTOPSIG(status)); continue; }
        break;
    }
    alarm(0);
    double waited = now() - start;
    if (got != tid || !WIFSTOPPED(status)) {
        printf("PTRACESIB %-8s FAIL wait4 returned %d errno=%d status=0x%x after %.3f s (watchdog %d)\n", what, (int)got, errno, status, waited, (int)alarmed);
        ptrace(PTRACE_DETACH, tid, (void*)1, 0); return 1;
    }
    char path[64]; snprintf(path, sizeof(path), "/proc/%d/mem", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0 || pread(fd, &value, 8, (off_t)address) != 8) {
        how = "peek"; errno = 0; long word = ptrace(PTRACE_PEEKDATA, tid, (void*)address, 0);
        if (errno) how = "NONE"; else value = (uint64_t)word;
    }
    if (fd >= 0) close(fd);
    int detach = ptrace(PTRACE_DETACH, tid, (void*)1, 0);
    double total = now() - start;
    int ok = value == 0x1122334455667788ULL && !detach;
    printf("PTRACESIB %-8s %s stop after %.1f ms, read by %s = %llx, detach %d, total %.1f ms\n", what, ok ? "ok" : "FAIL", waited * 1e3, how, (unsigned long long)value, detach, total * 1e3);
    return !ok;
}

static uint64_t peek_word(pid_t pid, uint64_t address) {
    char path[64]; uint64_t value = 0; snprintf(path, sizeof(path), "/proc/%d/mem", (int)pid);
    int fd = open(path, O_RDONLY); if (fd < 0) return 0;
    if (pread(fd, &value, 8, (off_t)address) != 8) value = 0;
    close(fd); return value;
}
static char client_state(pid_t pid) {
    char path[64], text[512]; snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    int fd = open(path, O_RDONLY); if (fd < 0) return '?';
    ssize_t n = read(fd, text, sizeof(text) - 1); close(fd); if (n <= 0) return '?';
    text[n] = 0; const char* state = strstr(text, "State:\t"); return state ? state[7] : '?';
}
/* One attach / stop / debug registers / detach. 0: done, 1: the wait ran into the watchdog, 2: another failure. */
static int storm_step(pid_t tid) {
    int status = 0; pid_t got;
    if (ptrace(PTRACE_ATTACH, tid, 0, 0) == -1) return 2;
    alarmed = 0; alarm(3);
    for (;;) {
        got = wait4(tid, &status, WUNTRACED | __WALL, NULL);
        if (got == -1 && errno == EINTR && !alarmed) continue;
        if (got > 0 && WIFSTOPPED(status) && WSTOPSIG(status) != SIGSTOP) { ptrace(PTRACE_CONT, tid, (void*)1, (void*)(long)WSTOPSIG(status)); continue; }
        break;
    }
    alarm(0);
    if (got != tid || !WIFSTOPPED(status)) { ptrace(PTRACE_DETACH, tid, (void*)1, 0); return alarmed ? 1 : 2; }
    int bad = 0;
    for (int i = 0; i < 8; i++) {
        if (i == 4 || i == 5) continue;
        errno = 0; long word = ptrace(PTRACE_PEEKUSER, tid, (void*)(long)(848 + 8 * i), 0);
        if (word == -1 && errno) bad = 1;
    }
    if (ptrace(PTRACE_DETACH, tid, (void*)1, 0) == -1) bad = 1;
    return bad ? 2 : 0;
}
static int storm(int cycles, int pid, const int* tid, uint64_t spins_at, uint64_t handled_at) {
    int watchdogs = 0, failures = 0, steps = 0; double start = now();
    for (int cycle = 0; cycle < cycles && watchdogs < 3; cycle++)
        for (int i = 0; i < 3; i++) {
            if (cycle & 1) syscall(SYS_tgkill, pid, tid[i], SIGUSR1);
            for (int twice = 0; twice < 2; twice++) {
                int result = storm_step(tid[i]); steps++;
                if (result == 1) { watchdogs++; printf("PTRACESIB storm: the wait for thread %d ran into the watchdog (cycle %d, attach %d)\n", i, cycle, twice + 1); }
                else if (result) failures++;
            }
        }
    double seconds = now() - start;
    usleep(200000);
    uint64_t before = peek_word(pid, spins_at); usleep(100000); uint64_t after = peek_word(pid, spins_at);
    char state = client_state(pid); uint64_t signals = peek_word(pid, handled_at);
    int ok = !watchdogs && !failures && state != 'T' && after > before;
    printf("PTRACESIB storm %s: %d attach cycles in %.2f s (%.0f us each), watchdogs %d, failures %d, client state %c, spinner %s, handler ran %llu times\n",
           ok ? "ok" : "FAIL", steps, seconds, seconds * 1e6 / (steps ? steps : 1), watchdogs, failures, state, after > before ? "runs" : "STANDS STILL", (unsigned long long)signals);
    return !ok;
}

int main(int argc, char** argv) {
    int storming = argc > 1 && !strcmp(argv[1], "storm");
    int rounds = storming ? (argc > 2 ? atoi(argv[2]) : 500) : argc > 1 ? atoi(argv[1]) : 3, to_client[2], to_server[2], from_client[2];
    if (pipe(to_client) || pipe(to_server) || pipe(from_client)) { perror("pipe"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    pid_t server = fork();
    if (!server) {                                    /* the "Wine server": told the client's ids, then probes */
        struct { int pid, tid[3]; uint64_t address, spins, handled; } ids;
        struct sigaction action; memset(&action, 0, sizeof(action)); action.sa_handler = on_alarm; sigaction(SIGALRM, &action, NULL);   /* no SA_RESTART: wait4 must end */
        close(to_server[1]);
        if (read(to_server[0], &ids, sizeof(ids)) != (ssize_t)sizeof(ids)) _exit(2);
        if (storming) _exit(storm(rounds, ids.pid, ids.tid, ids.spins, ids.handled));
        int failures = 0; const char* names[3] = {"in-read", "spinning", "in-futex"};
        for (int round = 0; round < rounds; round++) for (int i = 0; i < 3; i++) failures += probe(names[i], ids.pid, ids.tid[i], ids.address);
        printf("PTRACESIB done failures=%d\n", failures);
        _exit(failures ? 1 : 0);
    }
    pid_t client = fork();
    if (!client) {                                    /* the "Windows process" */
        pthread_t a, b; char byte;
        struct { int pid, tid[3]; uint64_t address, spins, handled; } ids;
        struct sigaction usr1; memset(&usr1, 0, sizeof(usr1)); usr1.sa_handler = on_usr1; usr1.sa_flags = SA_RESTART; sigaction(SIGUSR1, &usr1, NULL);
        if (pipe(self_pipe)) _exit(2);
        close(to_client[1]);
        if (prctl(PR_SET_PTRACER, (unsigned long)server, 0, 0, 0)) printf("PTRACESIB prctl(PR_SET_PTRACER) failed: %s\n", strerror(errno));
        tids[0] = (int)syscall(SYS_gettid);
        pthread_create(&a, NULL, spinner, NULL); pthread_create(&b, NULL, sleeper, NULL);
        while (!tids[1] || !tids[2]) usleep(1000);
        ids.pid = getpid(); memcpy(ids.tid, tids, sizeof(tids)); ids.address = (uint64_t)(uintptr_t)&secret;
        ids.spins = (uint64_t)(uintptr_t)&spins; ids.handled = (uint64_t)(uintptr_t)&handled;
        if (write(to_server[1], &ids, sizeof(ids)) != (ssize_t)sizeof(ids)) _exit(2);
        while (read(to_client[0], &byte, 1) < 0 && errno == EINTR) {}     /* sleeps here until the parent closes the pipe */
        spin_stop = 1; _exit(0);
    }
    close(to_server[0]); close(to_server[1]); close(to_client[0]); close(from_client[0]); close(from_client[1]);
    int status = 0; waitpid(server, &status, 0);
    close(to_client[1]); kill(client, SIGKILL); waitpid(client, NULL, 0);
    printf("PTRACESIB server exit %d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
