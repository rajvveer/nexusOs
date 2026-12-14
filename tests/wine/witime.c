/* NexusOS games round (io): the timing primitives Windows games pace their frames with, measured.
 *
 *   witime.exe [TEST ...]     (default: all)        x86_64-windows-gnu and x86-windows-gnu, zig cc; console program
 *     qpc       QueryPerformanceCounter: frequency, resolution, monotonic, rate against GetTickCount64 over 2 s
 *     sleep     Sleep(1) x400 before and after timeBeginPeriod(1); Sleep(2), Sleep(5), Sleep(16)
 *     waitable  waitable timers: one-shot 1/2/5 ms, a 4 ms periodic timer, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
 *     mmtimer   timeSetEvent(1 ms, periodic): callbacks per second and their intervals
 *     wake      SetEvent in one thread -> WaitForSingleObject returning in another (scheduler wake-up latency)
 *     frame     a 60 fps loop paced the way games do it (Sleep(1) until 1.5 ms before the deadline, then spin) for 4 s,
 *               and one paced by Sleep(remaining) only
 *     busy      the frame loop again while every CPU runs a busy thread (as software 3D rendering does)
 * Numbers are printed as "WI INFO <test>: <what> mean=.. p50=.. p95=.. p99=.. max=.. (ms)". The checks hold two things:
 * no wait ever returns early, and the lateness stays within what QEMU on a Windows host delivers with its own local APIC
 * (timer interrupts ~0.6 ms late on average: the limits are in the checks' text; with the hypervisor's APIC,
 * NEXUS_WHPX_APIC=1, a 1 ms wait takes 1.04 ms). */
#include "wi_common.h"
#include <mmsystem.h>

#define MAX_SAMPLES 4096
static double samples[MAX_SAMPLES];
static struct wi_stats report(const char* test, const char* what, double* values, int count) {
    struct wi_stats s = wi_statistics(values, count);
    wi_info(test, "%s n=%d mean=%.3f min=%.3f p50=%.3f p95=%.3f p99=%.3f max=%.3f ms", what, count, s.mean, s.min, s.p50, s.p95, s.p99, s.max);
    return s;
}

static void test_qpc(void) {
    const char* T = "qpc"; LARGE_INTEGER frequency, a, b; QueryPerformanceFrequency(&frequency);
    wi_check(frequency.QuadPart >= 1000000, T, "QueryPerformanceFrequency = %lld Hz (at least 1 MHz)", (long long)frequency.QuadPart);
    int backwards = 0; long long smallest = 0x7fffffffffffffffLL; QueryPerformanceCounter(&a);
    for (int i = 0; i < 2000000; i++) { QueryPerformanceCounter(&b); long long d = b.QuadPart - a.QuadPart; if (d < 0) backwards++; else if (d > 0 && d < smallest) smallest = d; a = b; }
    wi_check(!backwards, T, "2,000,000 consecutive readings never go backwards (backwards=%d)", backwards);
    wi_check(smallest * 1000000000LL / frequency.QuadPart <= 1000, T, "smallest step %lld ns (at most 1 us)", smallest * 1000000000LL / frequency.QuadPart);
    double start = wi_now(); ULONGLONG tick = GetTickCount64(); DWORD mm = timeGetTime();
    Sleep(2000);
    double elapsed = wi_now() - start; ULONGLONG ticks = GetTickCount64() - tick; DWORD mms = timeGetTime() - mm;
    wi_check(fabs(elapsed * 1000 - (double)ticks) < 40 && fabs(elapsed * 1000 - (double)mms) < 20, T,
             "QPC, GetTickCount64 and timeGetTime agree over Sleep(2000): %.1f / %llu / %lu ms", elapsed * 1000, (unsigned long long)ticks, (unsigned long)mms);
    wi_check(elapsed > 1.999 && elapsed < 2.03, T, "Sleep(2000) takes %.1f ms", elapsed * 1000);
    DWORD last = timeGetTime(), steps = 0, largest = 0; start = wi_now();
    while (wi_now() - start < 0.2) { DWORD now = timeGetTime(); if (now != last) { if (now - last > largest) largest = now - last; steps++; last = now; } }
    wi_check(largest <= 2 && steps >= 150, T, "timeGetTime advances in 1 ms steps (%lu steps in 200 ms, largest %lu ms)", (unsigned long)steps, (unsigned long)largest);
}

static struct wi_stats sleep_series(const char* T, const char* what, DWORD ms, int count) {
    for (int i = 0; i < count; i++) { double a = wi_now(); Sleep(ms); samples[i] = (wi_now() - a) * 1000; }
    return report(T, what, samples, count);
}
static void test_sleep(void) {
    const char* T = "sleep";
    struct wi_stats plain = sleep_series(T, "Sleep(1) default resolution", 1, 400);
    MMRESULT r = timeBeginPeriod(1);
    struct wi_stats fine = sleep_series(T, "Sleep(1) after timeBeginPeriod(1)", 1, 400);
    wi_check(r == TIMERR_NOERROR && fine.mean < 2.2 && fine.p95 < 3.2 && fine.p99 < 4.5 && fine.min >= 0.95, T,
             "Sleep(1) with timeBeginPeriod(1): mean %.2f ms (limit 2.2), p95 %.2f (3.2), p99 %.2f (4.5), min %.2f (>= 0.95)", fine.mean, fine.p95, fine.p99, fine.min);
    wi_info(T, "Sleep(1) without timeBeginPeriod: mean %.2f ms p99 %.2f ms (Windows: 15.6 ms; Wine: 1 ms)", plain.mean, plain.p99);
    const DWORD lengths[] = {2, 5, 16};
    for (int i = 0; i < 3; i++) {
        char what[48]; snprintf(what, sizeof(what), "Sleep(%lu)", (unsigned long)lengths[i]);
        struct wi_stats s = sleep_series(T, what, lengths[i], 150);
        wi_check(s.min >= lengths[i] - 0.05 && s.mean < lengths[i] + 1.2 && s.p99 < lengths[i] + 3.0, T, "%s: min %.2f mean %.2f p99 %.2f ms (never early, mean < +1.2, p99 < +3)", what, s.min, s.mean, s.p99);
    }
    double a = wi_now(); for (int i = 0; i < 10000; i++) Sleep(0);
    wi_info(T, "Sleep(0) x10000 takes %.2f ms", (wi_now() - a) * 1000);
    timeEndPeriod(1);
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static void waitable_series(const char* T, HANDLE timer, const char* what, double ms, int count, double mean_limit, double p99_limit) {
    int errors = 0;
    for (int i = 0; i < count; i++) {
        LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(ms * 10000);
        double a = wi_now();
        if (!SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE) || WaitForSingleObject(timer, 1000) != WAIT_OBJECT_0) errors++;
        samples[i] = (wi_now() - a) * 1000;
    }
    struct wi_stats s = report(T, what, samples, count);
    wi_check(!errors && s.min >= ms - 0.05 && s.mean < mean_limit && s.p99 < p99_limit, T, "%s: min %.2f mean %.2f (limit %.1f) p99 %.2f (limit %.1f) ms, errors=%d", what, s.min, s.mean, mean_limit, s.p99, p99_limit, errors);
}
static void test_waitable(void) {
    const char* T = "waitable"; timeBeginPeriod(1);
    HANDLE timer = CreateWaitableTimerW(NULL, TRUE, NULL);
    if (wi_check(timer != NULL, T, "CreateWaitableTimer (error %lu)", GetLastError())) {
        waitable_series(T, timer, "one-shot 1 ms", 1, 300, 2.3, 4.5);
        waitable_series(T, timer, "one-shot 2 ms", 2, 200, 3.4, 5.5);
        waitable_series(T, timer, "one-shot 5 ms", 5, 150, 6.4, 8.5);
        waitable_series(T, timer, "one-shot 0.5 ms", 0.5, 300, 2.2, 4.5);
        CloseHandle(timer);
    }
    timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    if (timer) {
        LARGE_INTEGER due; due.QuadPart = -40000; int errors = 0, count = 300;
        if (!SetWaitableTimer(timer, &due, 4, NULL, NULL, FALSE)) errors++;
        double start = wi_now(), previous = start;
        for (int i = 0; i < count; i++) { if (WaitForSingleObject(timer, 1000) != WAIT_OBJECT_0) errors++; double now = wi_now(); samples[i] = (now - previous) * 1000; previous = now; }
        double total = (wi_now() - start) * 1000; CancelWaitableTimer(timer); CloseHandle(timer);
        struct wi_stats s = report(T, "periodic 4 ms intervals", samples, count);
        wi_check(!errors && fabs(total - 4.0 * count) < 12 && s.p99 < 7.5, T, "a 4 ms periodic timer fires %d times in %.1f ms (expected %.0f +- 12), p99 interval %.2f ms (limit 7.5)", count, total, 4.0 * count, s.p99);
    }
    timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (wi_check(timer != NULL, T, "CreateWaitableTimerEx(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION) (error %lu)", GetLastError())) {
        waitable_series(T, timer, "high-resolution one-shot 0.5 ms", 0.5, 300, 2.2, 4.5);
        waitable_series(T, timer, "high-resolution one-shot 1 ms", 1, 300, 2.3, 4.5);
        CloseHandle(timer);
    }
    timeEndPeriod(1);
}

static volatile LONG mm_count; static double mm_times[2048];
static void CALLBACK mm_callback(UINT id, UINT message, DWORD_PTR user, DWORD_PTR a, DWORD_PTR b) {
    (void)id; (void)message; (void)user; (void)a; (void)b;
    LONG n = InterlockedIncrement(&mm_count); if (n <= 2048) mm_times[n - 1] = wi_now();
}
static void test_mmtimer(void) {
    const char* T = "mmtimer"; TIMECAPS caps; memset(&caps, 0, sizeof(caps)); timeGetDevCaps(&caps, sizeof(caps));
    wi_info(T, "timeGetDevCaps period min=%u max=%u ms", caps.wPeriodMin, caps.wPeriodMax);
    timeBeginPeriod(1); mm_count = 0;
    MMRESULT id = timeSetEvent(1, 0, mm_callback, 0, TIME_PERIODIC | TIME_CALLBACK_FUNCTION);
    if (wi_check(id != 0, T, "timeSetEvent(1 ms, TIME_PERIODIC)")) {
        Sleep(1500); timeKillEvent(id); LONG n = mm_count; if (n > 2048) n = 2048;
        for (LONG i = 1; i < n; i++) samples[i - 1] = (mm_times[i] - mm_times[i - 1]) * 1000;
        struct wi_stats s = report(T, "1 ms multimedia timer intervals", samples, n > 1 ? n - 1 : 0);
        wi_check(n >= 1400 && n <= 1560 && s.p99 < 3.0, T, "a 1 ms periodic multimedia timer calls back %ld times in 1.5 s (1400..1560), p99 interval %.2f ms (limit 3)", (long)mm_count, s.p99);
    }
    timeEndPeriod(1);
}

static HANDLE wake_go, wake_done; static volatile double wake_sent; static double wake_latency[2048]; static volatile LONG wake_index, wake_quit;
static DWORD WINAPI wake_thread(void* argument) {
    (void)argument;
    for (;;) {
        WaitForSingleObject(wake_go, INFINITE); double now = wi_now();
        if (wake_quit) return 0;
        wake_latency[wake_index++] = (now - wake_sent) * 1000; SetEvent(wake_done);
    }
}
static void test_wake(void) {
    const char* T = "wake"; wake_go = CreateEventW(NULL, FALSE, FALSE, NULL); wake_done = CreateEventW(NULL, FALSE, FALSE, NULL); wake_index = 0; wake_quit = 0;
    HANDLE thread = CreateThread(NULL, 0, wake_thread, NULL, 0, NULL); int count = 1000, errors = 0;
    for (int i = 0; i < count; i++) {
        Sleep(i % 4 == 0 ? 1 : 0);            /* the waiter is asleep in the kernel when the event is set */
        wake_sent = wi_now(); SetEvent(wake_go);
        if (WaitForSingleObject(wake_done, 2000) != WAIT_OBJECT_0) { errors++; break; }
    }
    wake_quit = 1; SetEvent(wake_go); WaitForSingleObject(thread, 2000); CloseHandle(thread);
    struct wi_stats s = report(T, "SetEvent -> waiting thread runs", wake_latency, wake_index);
    wi_check(!errors && s.p50 < 0.5 && s.p99 < 2.0, T, "event wake-up latency p50 %.3f ms (limit 0.5), p99 %.3f ms (limit 2.0), max %.3f ms", s.p50, s.p99, s.max);
    CloseHandle(wake_go); CloseHandle(wake_done);
}

/* 60 fps for `seconds`: frame intervals and how late each frame starts after its deadline. */
static void frame_loop(const char* T, const char* what, double seconds, int spin, double p99_limit, double max_limit) {
    const double frame = 1.0 / 60; int count = (int)(seconds * 60); if (count > MAX_SAMPLES / 2) count = MAX_SAMPLES / 2;
    double* interval = samples; double* late = samples + MAX_SAMPLES / 2; double start = wi_now(), next = start + frame, previous = start; int missed = 0;
    for (int i = 0; i < count; i++) {
        volatile double work = 0; for (int k = 0; k < 20000; k++) work += k * 0.5;      /* a little "game" work */
        for (;;) {
            double left = next - wi_now();
            if (left <= 0) break;
            if (spin) { if (left > 0.0015) Sleep(1); }                                   /* else spin on the clock */
            else Sleep((DWORD)(left * 1000 + 0.5) ? (DWORD)(left * 1000 + 0.5) : 1);
        }
        double now = wi_now(); interval[i] = (now - previous) * 1000; late[i] = (now - next) * 1000; previous = now;
        if (now - next > frame) { missed++; next = now + frame; } else next += frame;
    }
    double total = wi_now() - start; char text[96];
    snprintf(text, sizeof(text), "%s frame start lateness", what); struct wi_stats l = report(T, text, late, count);
    snprintf(text, sizeof(text), "%s frame interval", what); struct wi_stats s = report(T, text, interval, count);
    wi_check(!missed && l.p99 < p99_limit && l.max < max_limit && fabs(total - count * frame) < 0.02, T,
             "%s: %d frames in %.3f s, lateness p99 %.3f ms (limit %.1f) max %.3f ms (limit %.1f), interval %.2f..%.2f ms, missed=%d",
             what, count, total, l.p99, p99_limit, l.max, max_limit, s.min, s.max, missed);
}
static void test_frame(void) {
    timeBeginPeriod(1);
    frame_loop("frame", "sleep+spin 60 fps", 4, 1, 1.6, 3.5);
    frame_loop("frame", "sleep-only 60 fps", 4, 0, 3.8, 7.0);
    timeEndPeriod(1);
}
static volatile LONG busy_stop;
static DWORD WINAPI busy_thread(void* argument) { volatile double x = 1; (void)argument; while (!busy_stop) for (int i = 0; i < 100000; i++) x = x * 1.0000001 + 0.5; return 0; }
static void test_busy(void) {
    SYSTEM_INFO info; GetSystemInfo(&info); int threads = (int)info.dwNumberOfProcessors; if (threads > 16) threads = 16;
    HANDLE handle[16]; busy_stop = 0;
    for (int i = 0; i < threads; i++) { handle[i] = CreateThread(NULL, 0, busy_thread, NULL, 0, NULL); SetThreadPriority(handle[i], THREAD_PRIORITY_BELOW_NORMAL); }
    wi_info("busy", "%d busy threads on %d processors", threads, threads);
    timeBeginPeriod(1); Sleep(200);
    frame_loop("busy", "sleep+spin 60 fps under load", 4, 1, 3.5, 10.0);
    sleep_series("busy", "Sleep(1) under load", 1, 300);
    timeEndPeriod(1); busy_stop = 1; WaitForMultipleObjects((DWORD)threads, handle, TRUE, 5000);
}

int main(int argc, char** argv) {
    static const struct { const char* name; void (*run)(void); } tests[] = {
        {"qpc", test_qpc}, {"sleep", test_sleep}, {"waitable", test_waitable}, {"mmtimer", test_mmtimer}, {"wake", test_wake}, {"frame", test_frame}, {"busy", test_busy}};
    SYSTEM_INFO info; GetSystemInfo(&info); wi_info("time", "start bits=%d processors=%lu", WI_BITS, (unsigned long)info.dwNumberOfProcessors);
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        int wanted = argc < 2;
        for (int a = 1; a < argc; a++) if (!strcmp(argv[a], tests[i].name) || !strcmp(argv[a], "all")) wanted = 1;
        if (wanted) tests[i].run();
    }
    return wi_summary("witime");
}
