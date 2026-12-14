/* NexusOS games round (io): helpers shared by the Windows test programs tests/wine/wi*.c (zig cc, x86_64-windows-gnu and
 * x86-windows-gnu). Every program prints "WI ..." lines to stdout (and appends them to the file named by WI_LOG, for
 * programs started without a console); tests/test_wine_io.py reads them from the guest's serial log.
 *   WI PASS <test>: <what> [detail]     WI FAIL <test>: <what> [detail]     WI INFO <test>: ...
 *   WI SUMMARY <program> bits=N pass=P fail=F */
#ifndef WI_COMMON_H
#define WI_COMMON_H
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WI_BITS ((int)(sizeof(void*) * 8))
#define WI_PI 3.14159265358979323846
#define WI_UNUSED __attribute__((unused))
static int wi_passed, wi_failed;
static CRITICAL_SECTION wi_lock; static int wi_lock_ready;

static void wi_line(const char* kind, const char* test, const char* format, va_list list) {
    char text[1536];
    if (!wi_lock_ready) { InitializeCriticalSection(&wi_lock); wi_lock_ready = 1; }
    vsnprintf(text, sizeof(text), format, list);
    EnterCriticalSection(&wi_lock);
    printf("WI %s %s: %s\n", kind, test, text); fflush(stdout);
    const char* log = getenv("WI_LOG");
    if (log && log[0]) { FILE* f = fopen(log, "a"); if (f) { fprintf(f, "WI %s %s: %s\n", kind, test, text); fclose(f); } }
    LeaveCriticalSection(&wi_lock);
}
WI_UNUSED __attribute__((format(printf, 2, 3))) static void wi_info(const char* test, const char* format, ...) {
    va_list list; va_start(list, format); wi_line("INFO", test, format, list); va_end(list);
}
WI_UNUSED __attribute__((format(printf, 3, 4))) static int wi_check(int ok, const char* test, const char* format, ...) {
    va_list list; va_start(list, format); wi_line(ok ? "PASS" : "FAIL", test, format, list); va_end(list);
    if (ok) wi_passed++; else wi_failed++;
    return ok;
}
WI_UNUSED static int wi_summary(const char* program) {
    printf("WI SUMMARY %s bits=%d pass=%d fail=%d\n", program, WI_BITS, wi_passed, wi_failed); fflush(stdout);
    const char* log = getenv("WI_LOG");
    if (log && log[0]) { FILE* f = fopen(log, "a"); if (f) { fprintf(f, "WI SUMMARY %s bits=%d pass=%d fail=%d\n", program, WI_BITS, wi_passed, wi_failed); fclose(f); } }
    return wi_failed ? 1 : 0;
}
/* Seconds from QueryPerformanceCounter. */
WI_UNUSED static double wi_now(void) {
    static LARGE_INTEGER frequency; LARGE_INTEGER counter;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    return (double)counter.QuadPart / (double)frequency.QuadPart;
}
static int wi_compare_double(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y; }
/* mean/min/median/p95/p99/max of n samples (sorted in place). */
struct wi_stats { double mean, min, p50, p95, p99, max; };
WI_UNUSED static struct wi_stats wi_statistics(double* v, int n) {
    struct wi_stats s = {0, 0, 0, 0, 0, 0}; double sum = 0;
    if (n <= 0) return s;
    qsort(v, (size_t)n, sizeof(double), wi_compare_double);
    for (int i = 0; i < n; i++) sum += v[i];
    s.mean = sum / n; s.min = v[0]; s.p50 = v[n / 2]; s.p95 = v[(int)((n - 1) * 0.95)]; s.p99 = v[(int)((n - 1) * 0.99)]; s.max = v[n - 1];
    return s;
}
#endif
