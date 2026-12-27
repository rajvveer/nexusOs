/* Pipe blocking campaign: a blocked read or write first waits a moment for the other end with the big lock free
 * (process.c task_wait_briefly), then sleeps. Nothing may be lost, reordered, split or left asleep by that:
 * streams with odd chunk sizes, several writers and readers of atomic records, ping-pong between two processes,
 * a reader that really has to sleep, signals and closes that end a blocked call. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, ...) do { if (!(ok)) { failures++; printf("[pipewait] FAIL " __VA_ARGS__); printf("\n"); } } while (0)
static double seconds(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static uint32_t next(uint32_t* s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }
static uint8_t byte_at(uint64_t position) { return (uint8_t)(position * 131 + (position >> 9) * 7 + 3); }

/* 1. one writer, one reader, random chunk sizes on both sides: the byte stream arrives whole and in order */
static void stream(uint64_t total) {
    int p[2]; if (pipe(p)) { CHECK(0, "pipe"); return; }
    pid_t child = fork();
    if (!child) {
        static uint8_t out[200000]; uint32_t seed = 12345; uint64_t sent = 0;
        close(p[0]);
        while (sent < total) {
            size_t n = 1 + next(&seed) % (next(&seed) % 4 ? 5000 : sizeof out); if (n > total - sent) n = (size_t)(total - sent);
            for (size_t i = 0; i < n; i++) out[i] = byte_at(sent + i);
            for (size_t done = 0; done < n; ) { ssize_t w = write(p[1], out + done, n - done); if (w <= 0) _exit(2); done += (size_t)w; }
            sent += n;
        }
        _exit(0);
    }
    close(p[1]);
    static uint8_t in[150000]; uint32_t seed = 999; uint64_t got = 0; int bad = 0;
    for (;;) {
        ssize_t r = read(p[0], in, 1 + next(&seed) % (next(&seed) % 3 ? 3000 : sizeof in));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        for (ssize_t i = 0; i < r && !bad; i++) if (in[i] != byte_at(got + (uint64_t)i)) bad = 1;
        got += (uint64_t)r;
    }
    int status = -1; waitpid(child, &status, 0); close(p[0]);
    CHECK(got == total && !bad && WIFEXITED(status) && !WEXITSTATUS(status), "stream: %llu of %llu bytes, damaged=%d, writer status %x",
          (unsigned long long)got, (unsigned long long)total, bad, status);
    if (got == total && !bad) printf("[pipewait] PASS stream of %llu MiB in random chunks: whole and in order\n", (unsigned long long)(total >> 20));
}

/* 2. three writers of 512-byte records (atomic: at most PIPE_BUF), three readers: every record once, never split */
#define WRITERS 3
#define RECORDS 40000
struct record { uint32_t writer, sequence; uint8_t fill[504]; };
static int mpmc[2];
static atomic_long seen[WRITERS], sums[WRITERS], torn;
static void* record_writer(void* argument) {
    struct record r; r.writer = (uint32_t)(uintptr_t)argument;
    for (uint32_t i = 0; i < RECORDS; i++) {
        r.sequence = i; memset(r.fill, (int)(r.writer * 16 + i), sizeof r.fill);
        if (write(mpmc[1], &r, sizeof r) != (ssize_t)sizeof r) { atomic_fetch_add(&torn, 1); break; }
    }
    return NULL;
}
static void* record_reader(void* argument) {
    (void)argument; struct record r;
    for (;;) {
        ssize_t n = read(mpmc[0], &r, sizeof r);
        if (n == 0) break;
        if (n != (ssize_t)sizeof r || r.writer >= WRITERS) { atomic_fetch_add(&torn, 1); break; }
        uint8_t want = (uint8_t)(r.writer * 16 + r.sequence);
        for (unsigned i = 0; i < sizeof r.fill; i++) if (r.fill[i] != want) { atomic_fetch_add(&torn, 1); break; }
        atomic_fetch_add(&seen[r.writer], 1); atomic_fetch_add(&sums[r.writer], (long)r.sequence);
    }
    return NULL;
}
static void records(void) {
    if (pipe(mpmc)) { CHECK(0, "pipe"); return; }
    pthread_t w[WRITERS], r[3];
    for (long i = 0; i < 3; i++) pthread_create(&r[i], NULL, record_reader, NULL);
    for (long i = 0; i < WRITERS; i++) pthread_create(&w[i], NULL, record_writer, (void*)i);
    for (int i = 0; i < WRITERS; i++) pthread_join(w[i], NULL);
    close(mpmc[1]);
    for (int i = 0; i < 3; i++) pthread_join(r[i], NULL);
    close(mpmc[0]);
    int ok = !atomic_load(&torn);
    for (int i = 0; i < WRITERS; i++) ok = ok && atomic_load(&seen[i]) == RECORDS && atomic_load(&sums[i]) == (long)RECORDS * (RECORDS - 1) / 2;
    CHECK(ok, "records: torn=%ld seen=%ld/%ld/%ld", atomic_load(&torn), atomic_load(&seen[0]), atomic_load(&seen[1]), atomic_load(&seen[2]));
    if (ok) printf("[pipewait] PASS %d atomic records from %d writers to 3 readers: each once, none split\n", WRITERS * RECORDS, WRITERS);
}

/* 3. two processes exchange one byte through two pipes */
static void pingpong(int count) {
    int up[2], down[2]; if (pipe(up) || pipe(down)) { CHECK(0, "pipe"); return; }
    pid_t child = fork();
    if (!child) { char c; close(up[1]); close(down[0]); while (read(up[0], &c, 1) == 1) { c++; if (write(down[1], &c, 1) != 1) break; } _exit(0); }
    close(up[0]); close(down[1]);
    double t0 = seconds(); int done = 0;
    for (; done < count; done++) { char c = (char)done, back = 0; if (write(up[1], &c, 1) != 1 || read(down[0], &back, 1) != 1 || back != (char)(c + 1)) break; }
    double each = (seconds() - t0) / (done ? done : 1) * 1e9;
    close(up[1]); int status = -1; waitpid(child, &status, 0); close(down[0]);
    CHECK(done == count && WIFEXITED(status), "ping-pong stopped at %d of %d", done, count);
    if (done == count) printf("[pipewait] PASS %d ping-pong round trips, %.0f ns each\n", count, each);
}

/* 4. the other end is late: the reader (then the writer of a full pipe) has to sleep, and is woken */
static void sleeps(void) {
    int p[2]; if (pipe(p)) { CHECK(0, "pipe"); return; }
    pid_t child = fork();
    if (!child) { usleep(60000); if (write(p[1], "late", 4) != 4) _exit(2); _exit(0); }
    char in[8]; double t0 = seconds(); ssize_t r = read(p[0], in, sizeof in); double waited = seconds() - t0;
    int status = -1; waitpid(child, &status, 0);
    CHECK(r == 4 && !memcmp(in, "late", 4) && waited > 0.03 && waited < 5, "late writer: read %zd after %.3f s", r, waited);
    static char big[1 << 16]; memset(big, 'x', sizeof big);
    child = fork();
    if (!child) { static char sink[1 << 16]; usleep(60000); size_t got = 0; while (got < 3 * sizeof big) { ssize_t n = read(p[0], sink, sizeof sink); if (n <= 0) _exit(2); got += (size_t)n; } _exit(0); }
    t0 = seconds(); int ok = 1;
    for (int i = 0; i < 3 && ok; i++) for (size_t done = 0; done < sizeof big && ok; ) { ssize_t w = write(p[1], big + done, sizeof big - done); if (w <= 0) ok = 0; else done += (size_t)w; }
    waited = seconds() - t0; status = -1; waitpid(child, &status, 0);
    CHECK(ok && waited > 0.03 && waited < 5 && WIFEXITED(status) && !WEXITSTATUS(status), "late reader: writer done=%d after %.3f s, reader %x", ok, waited, status);
    close(p[0]); close(p[1]);
    if (!failures) printf("[pipewait] PASS a late writer and a late reader: the blocked side sleeps and is woken\n");
}

/* 5. a signal ends a blocked read with EINTR; closing the last write end ends it with 0; a full pipe without readers: EPIPE */
static void on_alarm(int number) { (void)number; }
static void endings(void) {
    int p[2]; if (pipe(p)) { CHECK(0, "pipe"); return; }
    struct sigaction action = {.sa_handler = on_alarm}; sigaction(SIGALRM, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    int before = failures;
    for (int i = 0; i < 20; i++) {
        struct itimerspec when = {{0, 0}, {0, 2000000 + i * 137000}}; timer_t timer;
        struct sigevent event = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGALRM};
        if (timer_create(CLOCK_MONOTONIC, &event, &timer)) { CHECK(0, "timer_create"); break; }
        timer_settime(timer, 0, &when, NULL);
        char c; errno = 0; ssize_t r = read(p[0], &c, 1);
        CHECK(r == -1 && errno == EINTR, "signal during a blocked read: %zd errno %d", r, errno);
        timer_delete(timer);
    }
    pid_t child = fork();
    if (!child) { close(p[0]); usleep(20000); _exit(0); }   /* its exit closes the last other write end */
    close(p[1]);
    char c; ssize_t r = read(p[0], &c, 1);
    CHECK(r == 0, "end of file after the writer went away: %zd errno %d", r, errno);
    waitpid(child, NULL, 0); close(p[0]);
    if (pipe(p)) { CHECK(0, "pipe"); return; }
    child = fork();
    if (!child) { close(p[1]); usleep(20000); _exit(0); }   /* the only reader leaves while the writer is blocked */
    close(p[0]);
    static char big[1 << 16]; ssize_t w = 0; errno = 0;
    for (int i = 0; i < 4; i++) { w = write(p[1], big, sizeof big); if (w < 0) break; }
    CHECK(w == -1 && errno == EPIPE, "write after the reader went away: %zd errno %d", w, errno);
    waitpid(child, NULL, 0); close(p[1]);
    if (failures == before) printf("[pipewait] PASS a blocked call ends with EINTR on a signal, 0 at end of file, EPIPE without readers\n");
}

static void time_up(int number) {   /* the test may be init, which no signal ends that it does not handle */
    (void)number; static const char text[] = "[pipewait] FAIL: the time limit ended the test\n";
    if (write(1, text, sizeof(text) - 1) < 0) {}
    _exit(142);
}
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGALRM, time_up); alarm(300);
    stream(48ull << 20);
    records();
    pingpong(100000);
    sleeps();
    endings();
    if (failures) { printf("[pipewait] CAMPAIGN FAILED (%d)\n", failures); return 1; }
    printf("[pipewait] PIPE WAIT CAMPAIGN PASSED\n");
    return 0;
}
