/* NexusOS games round: a thread that is suspended, asked for its registers and resumed many times a second while it
 * runs a message loop - what Chromium's stack sampling profiler does to the main thread of every process of a
 * Chromium-based program (the Steam client's steamwebhelper.exe among them).
 *
 *   wisuspend.exe [SECONDS] [PERIOD_MS]     (default 20 s, a sample every 2 ms)   console program, 64- and 32-bit
 *
 * The main thread pumps messages with MsgWaitForMultipleObjectsEx, creates and closes handles and counts its turns;
 * a second thread posts it a message a thousand times a second; the sampler thread does SuspendThread ->
 * GetThreadContext(CONTEXT_FULL) -> ResumeThread on it. A watchdog thread prints every second how far each of them
 * got, and ends the program with a failure when the main thread makes no turn for 3 s or one of the sampler's calls
 * does not come back within 3 s. Lines: "WI INFO suspend: ...", "WI PASS|FAIL suspend: ...", "WI SUMMARY ...". */
#include <windows.h>
#include <stdio.h>

static volatile LONG turns, samples, posts, phase, failed_calls;   /* phase: 0 between samples, 1 SuspendThread, 2 GetThreadContext, 3 ResumeThread */
static volatile LONGLONG phase_since;
static volatile int stop;
static HANDLE main_thread; static DWORD main_tid; static int period_ms = 2, seconds = 20;
static LONGLONG started;

static LONGLONG now_ms(void) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return c.QuadPart * 1000 / f.QuadPart; }
static void summary(int ok, const char* why) {
    printf("WI INFO suspend: end after %lld ms: turns=%ld samples=%ld posts=%ld failed_calls=%ld sampler_phase=%ld\n", (long long)(now_ms() - started), (long)turns, (long)samples, (long)posts,
           (long)failed_calls, (long)phase);
    printf("WI %s suspend: %s (%ld samples, %ld turns of the main thread in %d s)\n", ok ? "PASS" : "FAIL", why, (long)samples, (long)turns, seconds);
    printf("WI SUMMARY suspend bits=%d pass=%d fail=%d\n", (int)sizeof(void*) * 8, ok ? 1 : 0, ok ? 0 : 1);
}

static DWORD WINAPI sampler(void* unused) {
    (void)unused;
    while (!stop) {
        CONTEXT context; memset(&context, 0, sizeof(context)); context.ContextFlags = CONTEXT_FULL;
        phase_since = now_ms(); phase = 1;
        if (SuspendThread(main_thread) == (DWORD)-1) { InterlockedIncrement(&failed_calls); phase = 0; Sleep(period_ms); continue; }
        phase_since = now_ms(); phase = 2;
        if (!GetThreadContext(main_thread, &context)) InterlockedIncrement(&failed_calls);
        phase_since = now_ms(); phase = 3;
        if (ResumeThread(main_thread) == (DWORD)-1) InterlockedIncrement(&failed_calls);
        phase = 0; InterlockedIncrement(&samples);
        Sleep(period_ms);
    }
    return 0;
}
static DWORD WINAPI poster(void* unused) {
    (void)unused;
    while (!stop) { if (PostThreadMessageW(main_tid, WM_APP + 1, 0, 0)) InterlockedIncrement(&posts); Sleep(1); }
    return 0;
}
static DWORD WINAPI watchdog(void* unused) {
    (void)unused; LONG last_turns = -1; LONGLONG last_progress = now_ms(), last_report = now_ms();
    static const char* const calls[4] = {"", "SuspendThread", "GetThreadContext", "ResumeThread"};
    while (!stop) {
        Sleep(250);
        LONGLONG t = now_ms(); LONG at = phase;
        if (turns != last_turns) { last_turns = turns; last_progress = t; }
        if (t - last_report >= 1000) {
            printf("WI INFO suspend: t=%lld s turns=%ld samples=%ld posts=%ld failed_calls=%ld\n", (long long)((t - started) / 1000), (long)turns, (long)samples, (long)posts, (long)failed_calls);
            last_report = t;
        }
        if (at && t - phase_since > 3000) {
            char why[160]; snprintf(why, sizeof(why), "%s did not return within 3 s (sample %ld)", calls[at], (long)samples + 1);
            summary(0, why); ExitProcess(1);
        }
        if (t - last_progress > 3000) {
            char why[160]; snprintf(why, sizeof(why), "the main thread made no turn for 3 s (stopped at turn %ld, sampler between samples: %s)", (long)turns, at ? "no" : "yes");
            summary(0, why); ExitProcess(1);
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1) seconds = atoi(argv[1]);
    if (argc > 2) period_ms = atoi(argv[2]);
    MSG message; PeekMessageW(&message, NULL, 0, 0, PM_NOREMOVE);                 /* make the message queue */
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &main_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
    main_tid = GetCurrentThreadId();
    setvbuf(stdout, NULL, _IONBF, 0);
    started = now_ms();
    printf("WI INFO suspend: start, %d s, a sample every %d ms, %d-bit\n", seconds, period_ms, (int)sizeof(void*) * 8);
    HANDLE wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE threads[3] = {CreateThread(NULL, 0, sampler, NULL, 0, NULL), CreateThread(NULL, 0, poster, NULL, 0, NULL), CreateThread(NULL, 0, watchdog, NULL, 0, NULL)};
    while (now_ms() - started < (LONGLONG)seconds * 1000) {
        DWORD wait = MsgWaitForMultipleObjectsEx(1, &wake, 5, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait == WAIT_OBJECT_0 + 1) while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
        HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL); if (event) CloseHandle(event);      /* handle churn, as a browser does */
        InterlockedIncrement(&turns);
    }
    stop = 1;
    DWORD joined = WaitForMultipleObjects(3, threads, TRUE, 5000);
    int ok = joined != WAIT_TIMEOUT && samples > seconds * 20 && turns > seconds * 20 && !failed_calls;
    summary(ok, ok ? "the main thread kept running while it was suspended, read and resumed" : joined == WAIT_TIMEOUT ? "the helper threads did not end" : "too few samples or turns, or a call failed");
    return ok ? 0 : 1;
}
