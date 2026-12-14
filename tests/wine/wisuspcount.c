/* NexusOS games round: which threads of other Windows processes are suspended right now?
 *
 *   wisuspcount.exe NAME [NAME ...]        NAME: part of an executable's name (steamwebhelper, steam.exe)
 *
 * For every thread of every matching process: SuspendThread() returns how often the thread was suspended before the
 * call - 0 for a thread that runs. The thread is resumed at once. A thread that somebody suspended and never resumed
 * (a stack sampler that got stuck between its SuspendThread and its ResumeThread, a crash reporter, a debugger)
 * shows a count of 1 or more.  Lines: "WI INFO suspcount: pid tid count [main] exe". */
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char** argv) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS | TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) { printf("WI FAIL suspcount: no snapshot, error %lu\n", GetLastError()); return 1; }
    PROCESSENTRY32 process; process.dwSize = sizeof(process);
    int total = 0, suspended = 0;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (Process32First(snapshot, &process)) do {
        int match = 0;
        for (int i = 1; i < argc; i++) if (strstr(process.szExeFile, argv[i])) match = 1;
        if (!match || process.th32ProcessID == GetCurrentProcessId()) continue;
        THREADENTRY32 thread; thread.dwSize = sizeof(thread); DWORD first = 0;
        if (Thread32First(snapshot, &thread)) do {
            if (thread.th32OwnerProcessID != process.th32ProcessID) continue;
            if (!first || thread.th32ThreadID < first) first = thread.th32ThreadID;
        } while (Thread32Next(snapshot, &thread));
        thread.dwSize = sizeof(thread);
        if (Thread32First(snapshot, &thread)) do {
            if (thread.th32OwnerProcessID != process.th32ProcessID) continue;
            HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME, FALSE, thread.th32ThreadID);
            if (!handle) { printf("WI INFO suspcount: %04lx %04lx open failed %lu %s\n", process.th32ProcessID, thread.th32ThreadID, GetLastError(), process.szExeFile); continue; }
            DWORD before = SuspendThread(handle);
            if (before != (DWORD)-1) ResumeThread(handle);
            total++; if (before != (DWORD)-1 && before) suspended++;
            if (before || thread.th32ThreadID == first)
                printf("WI INFO suspcount: %04lx %04lx count=%ld%s %s\n", process.th32ProcessID, thread.th32ThreadID, (long)before, thread.th32ThreadID == first ? " main" : "", process.szExeFile);
            CloseHandle(handle);
        } while (Thread32Next(snapshot, &thread));
    } while (Process32Next(snapshot, &process));
    printf("WI INFO suspcount: %d threads looked at, %d were suspended before\n", total, suspended);
    return 0;
}
