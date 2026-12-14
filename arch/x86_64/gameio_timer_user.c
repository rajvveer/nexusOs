/* gameio-timer: how exact the kernel's timed waits are, the way Wine uses them (tests/test_wine_io.py --suite ktime).
 * Built by the test with zig for x86_64-linux-gnu; not part of the system image.
 *
 *   gameio-timer [ROUNDS]
 *
 * For each primitive Wine's ntdll and wineserver sleep with - select(0, tv), poll(NULL, 0, ms), nanosleep,
 * clock_nanosleep(TIMER_ABSTIME), epoll_wait(ms), ppoll(ns), futex(FUTEX_WAIT, timeout), timerfd + read - and each of
 * 0.25, 0.5, 1, 2, 5 and 16.6 ms it prints "KT <primitive> <ms> n=.. early=.. min=.. mean=.. p50=.. p99=.. max=.." (ms,
 * measured with CLOCK_MONOTONIC; early = waits that returned before their time, never allowed). Then the clocks:
 * resolution and observed step of CLOCK_REALTIME, CLOCK_MONOTONIC, their _COARSE variants and CLOCK_MONOTONIC_RAW, and
 * whether CLOCK_REALTIME_COARSE ever runs ahead of or more than 1.1 ms behind CLOCK_REALTIME. Ends with "KT DONE". */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static double now_ms(clockid_t id) { struct timespec t; clock_gettime(id, &t); return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6; }
static int compare(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y; }
static int epoll_fd, timer_fd; static int futex_word;

static void wait_for(int primitive, double ms) {
    struct timespec ts = {(time_t)(ms / 1000), (long)((ms - (double)(long)(ms / 1000) * 1000) * 1e6)};
    switch (primitive) {
    case 0: { struct timeval tv = {ts.tv_sec, ts.tv_nsec / 1000}; select(0, NULL, NULL, NULL, &tv); break; }
    case 1: poll(NULL, 0, (int)(ms + 0.999)); break;
    case 2: nanosleep(&ts, NULL); break;
    case 3: { struct timespec until; clock_gettime(CLOCK_MONOTONIC, &until); until.tv_nsec += ts.tv_nsec; until.tv_sec += ts.tv_sec + until.tv_nsec / 1000000000; until.tv_nsec %= 1000000000;
              clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL); break; }
    case 4: { struct epoll_event e; epoll_wait(epoll_fd, &e, 1, (int)(ms + 0.999)); break; }
    case 5: ppoll(NULL, 0, &ts, NULL); break;
    case 6: syscall(SYS_futex, &futex_word, FUTEX_WAIT_PRIVATE, 0, &ts, NULL, 0); break;
    case 7: { struct itimerspec it = {{0, 0}, ts}; uint64_t fired; timerfd_settime(timer_fd, 0, &it, NULL); if (read(timer_fd, &fired, 8) != 8) perror("timerfd read"); break; }
    }
}
int main(int argc, char** argv) {
    static const char* const names[8] = {"select", "poll", "nanosleep", "clock_nanosleep_abs", "epoll_wait", "ppoll", "futex_wait", "timerfd"};
    static const double lengths[6] = {0.25, 0.5, 1, 2, 5, 16.6};
    int rounds = argc > 1 ? atoi(argv[1]) : 200; static double sample[4096];
    if (rounds < 10 || rounds > 4096) rounds = 200;
    epoll_fd = epoll_create1(0); timer_fd = timerfd_create(CLOCK_MONOTONIC, 0);
    for (int p = 0; p < 8; p++) for (int l = 0; l < 6; l++) {
        double ms = lengths[l], wanted = (p == 1 || p == 4) ? (double)(int)(ms + 0.999) : ms; int n = ms > 4 ? rounds / 4 : rounds, early = 0; double sum = 0;
        for (int i = 0; i < n; i++) { double a = now_ms(CLOCK_MONOTONIC); wait_for(p, ms); sample[i] = now_ms(CLOCK_MONOTONIC) - a; sum += sample[i]; if (sample[i] < wanted - 0.002) early++; }
        qsort(sample, (size_t)n, sizeof(double), compare);
        printf("KT %s %.2f n=%d early=%d min=%.3f mean=%.3f p50=%.3f p99=%.3f max=%.3f\n", names[p], ms, n, early, sample[0], sum / n, sample[n / 2], sample[(int)((n - 1) * 0.99)], sample[n - 1]);
        fflush(stdout);
    }
    static const struct { const char* name; clockid_t id; } clocks[5] = {{"REALTIME", CLOCK_REALTIME}, {"MONOTONIC", CLOCK_MONOTONIC}, {"REALTIME_COARSE", CLOCK_REALTIME_COARSE},
                                                                       {"MONOTONIC_COARSE", CLOCK_MONOTONIC_COARSE}, {"MONOTONIC_RAW", CLOCK_MONOTONIC_RAW}};
    for (int c = 0; c < 5; c++) {
        struct timespec res = {0, 0}; int r = clock_getres(clocks[c].id, &res); double last = now_ms(clocks[c].id), smallest = 1e9, largest = 0, start = now_ms(CLOCK_MONOTONIC); long steps = 0, backwards = 0;
        while (now_ms(CLOCK_MONOTONIC) - start < 200) { double v = now_ms(clocks[c].id); if (v < last) backwards++; else if (v > last) { double d = v - last; if (d < smallest) smallest = d; if (d > largest) largest = d; steps++; } last = v; }
        printf("KT clock %s getres=%d res_ns=%ld steps=%ld smallest_step_ms=%.6f largest_step_ms=%.3f backwards=%ld\n", clocks[c].name, r, res.tv_nsec, steps, smallest, largest, backwards);
    }
    double ahead = 0, behind = 0; long reads = 0; double start = now_ms(CLOCK_MONOTONIC);
    while (now_ms(CLOCK_MONOTONIC) - start < 300) {
        double fine_before = now_ms(CLOCK_REALTIME), coarse = now_ms(CLOCK_REALTIME_COARSE), fine_after = now_ms(CLOCK_REALTIME);
        if (coarse - fine_after > ahead) ahead = coarse - fine_after;
        if (fine_before - coarse > behind) behind = fine_before - coarse;
        reads++;
    }
    printf("KT coarse REALTIME_COARSE ahead_max_ms=%.4f behind_max_ms=%.4f reads=%ld\n", ahead, behind, reads);
    printf("KT DONE\n"); fflush(stdout);
    return 0;
}
