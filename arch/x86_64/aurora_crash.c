/* Crash notices of the Aurora desktop (stab3, wave 3; the kernel side is crashlog.c).
 *  - At startup: when the kernel archived a crash of the previous boot (LATEST in /var/log/nexus-crash or /nexus/crash,
 *    "file kind reason"), the user gets "NexusOS restarted because of a problem" with the reason and the report's path,
 *    once: the LATEST line last shown is kept in ~/.aurora/crash-seen.
 *  - An application Aurora started that dies from a crash signal: "<name> quit unexpectedly (<signal>)" with the
 *    report the kernel wrote (<dir>/user/<name>-<pid>-<time>.txt) instead of the generic "An application exited".
 * Notices go through aurora_session_notify (banner + Notification Centre history, Do Not Disturb). Console lines:
 * "[64] AURORA CRASH NOTICE ..." (tests/test_aurora_crash.py). */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "aurora_conf.h"
#include "aurora_session.h"

static bool read_line(const char* path, char* out, size_t size);
static const char* archive_dir(void) {   /* the kernel's choice (crashlog.c); the old guess for an older kernel */
    static char dir[96]; struct stat st;
    if (read_line("/proc/sys/kernel/nexus_crash_dir", dir, sizeof(dir)) && dir[0] == '/') return dir;
    return stat("/var/log/nexus-crash", &st) == 0 ? "/var/log/nexus-crash" : "/nexus/crash";
}
static bool read_line(const char* path, char* out, size_t size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY); if (fd < 0) return false;
    ssize_t n = read(fd, out, size - 1); close(fd);
    if (n <= 0) return false;
    out[n] = 0; char* nl = strchr(out, '\n'); if (nl) *nl = 0;
    return out[0] != 0;
}
static void seen_path(char* out, size_t size) { const char* home = getenv("HOME"); snprintf(out, size, "%s/.aurora/crash-seen", home && *home ? home : "/home/nexus"); }
bool aurora_crash_boot_notice(void) {
    char latest[512 + 1], path[600], seen[512] = "", marker[600];
    snprintf(path, sizeof(path), "%s/LATEST", archive_dir());
    if (!read_line(path, latest, sizeof(latest) - 1)) return false;
    seen_path(marker, sizeof(marker));
    FILE* f = aurora_conf_read(marker); if (f) { if (fgets(seen, sizeof(seen), f)) seen[strcspn(seen, "\n")] = 0; fclose(f); }
    if (!strcmp(seen, latest)) return false;
    char file[256] = "", kind[32] = "problem"; const char* reason = "";
    sscanf(latest, "%255s %31s", file, kind);
    const char* p = strchr(latest, ' '); if (p) p = strchr(p + 1, ' '); if (p) reason = p + 1;
    char text[900];
    snprintf(text, sizeof(text), "NexusOS restarted because of a problem (%s: %.200s). The report is in %s/%s.", kind, reason, archive_dir(), file);
    printf("[64] AURORA CRASH NOTICE boot kind=%s file=%s\n", kind, file); fflush(stdout);
    aurora_session_notify("NexusOS", "Problem report", text);
    strcat(latest, "\n"); if (!aurora_conf_save(marker, latest, strlen(latest), true)) {
        perror("aurora: crash-seen"); return false;   /* a read-only home must not force safe mode on every boot */
    }
    return !strcmp(kind, "panic");
}
static const char* signal_text(int n) {
    switch (n) { case SIGSEGV: return "Segmentation fault"; case SIGBUS: return "Bus error"; case SIGILL: return "Illegal instruction";
    case SIGFPE: return "Arithmetic exception"; case SIGABRT: return "Aborted"; case SIGTRAP: return "Trace trap"; case SIGSYS: return "Bad system call";
    default: return "crash"; }
}
/* desktop.c reaper: true when the exit was a crash with a kernel report (the notice is posted here). */
bool aurora_crash_reaped(int pid, int status) {
    if (!WIFSIGNALED(status)) return false;
    int n = WTERMSIG(status);
    if (n != SIGSEGV && n != SIGBUS && n != SIGILL && n != SIGFPE && n != SIGABRT && n != SIGTRAP && n != SIGSYS) return false;
    char dir[300], suffix[32], found[256] = "", name[128] = "";
    snprintf(dir, sizeof(dir), "%s/user", archive_dir()); snprintf(suffix, sizeof(suffix), "-%d-", pid);
    DIR* d = opendir(dir);
    if (d) {
        struct dirent* e;
        while ((e = readdir(d))) {
            char* at = strstr(e->d_name, suffix);
            if (!at || strlen(e->d_name) < 5 || strcmp(e->d_name + strlen(e->d_name) - 4, ".txt")) continue;
            snprintf(found, sizeof(found), "%s", e->d_name);
            size_t len = (size_t)(at - e->d_name); if (len >= sizeof(name)) len = sizeof(name) - 1;
            memcpy(name, e->d_name, len); name[len] = 0;
        }
        closedir(d);
    }
    char text[700];
    if (found[0]) snprintf(text, sizeof(text), "%s quit unexpectedly (%s). A crash report was saved: %s/%s", name, signal_text(n), dir, found);
    else snprintf(text, sizeof(text), "An application quit unexpectedly (%s). The desktop is still running.", signal_text(n));
    printf("[64] AURORA CRASH NOTICE app pid=%d signal=%d report=%s\n", pid, n, found[0] ? found : "-"); fflush(stdout);
    aurora_session_notify("NexusOS", "Problem report", text);
    return true;
}
