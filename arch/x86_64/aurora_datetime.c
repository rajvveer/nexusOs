/* Date & Time for desktops without a root service: aurora_datetime.h. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server.h>
#include "aurora_conf.h"
#include "aurora_datetime.h"
#include "aurora_control.h"
#include "aurora_session.h"

void aurora_shell_redraw(bool everything);   /* desktop.c: the menu-bar clock */
static char zone[128], server[128] = "pool.ntp.org", last[200] = "never";
static bool ntp; static pid_t sync_child = -1; static struct wl_event_source* timer;
static char asked[128]; static bool again; static int retry_ms;   /* the server of the running query, a new query is due when it ends, the pause after a failure */

static const char* home(void) { const char* h = getenv("HOME"); if (h && h[0] == '/') return h; struct passwd* p = getpwuid(getuid()); return p && p->pw_dir ? p->pw_dir : "/home/nexus"; }
static void file_of(const char* leaf, char* out, size_t size) { snprintf(out, size, "%s/.aurora/%s", home(), leaf); }
static bool zone_ok(const char* z) {
    if (!*z || strlen(z) >= sizeof(zone) || z[0] == '/' || strstr(z, "..")) return false;
    for (const char* p = z; *p; p++) if (!isalnum((unsigned char)*p) && !strchr("/_+-", *p)) return false;
    char path[PATH_MAX]; snprintf(path, sizeof(path), "/usr/share/zoneinfo/%s", z); struct stat st; return !stat(path, &st) && S_ISREG(st.st_mode);
}
static void apply_zone(void) {
    if (zone[0]) { char tz[160]; snprintf(tz, sizeof(tz), ":%s", zone); setenv("TZ", tz, 1); } else unsetenv("TZ");
    tzset();
}
static bool write_text(const char* leaf, const char* text) {
    char path[PATH_MAX]; file_of(leaf, path, sizeof(path)); return aurora_conf_save(path, text, strlen(text), true);
}
static bool save_conf(void) { char text[300]; snprintf(text, sizeof(text), "# System Settings > Date & Time\nntp=%d\nserver=%s\n", ntp, server); return write_text("datetime.conf", text); }
static void load(void) {
    char path[PATH_MAX], line[256]; file_of("timezone", path, sizeof(path)); FILE* f = aurora_conf_read(path);
    if (f) { if (fgets(line, sizeof(line), f)) { line[strcspn(line, "\r\n")] = 0; if (zone_ok(line)) snprintf(zone, sizeof(zone), "%s", line); } fclose(f); }
    file_of("datetime.conf", path, sizeof(path)); f = aurora_conf_read(path);
    if (f) { while (fgets(line, sizeof(line), f)) { line[strcspn(line, "\r\n")] = 0; if (!strncmp(line, "ntp=", 4)) ntp = line[4] == '1'; else if (!strncmp(line, "server=", 7) && line[7]) snprintf(server, sizeof(server), "%s", line + 7); } fclose(f); }
}

/* ---------------------------------------------------------------- SNTP (in a child) */
static double ntp_seconds(const unsigned char* p) {
    uint32_t s = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3], f = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
    return (double)s - 2208988800.0 + f / 4294967296.0;
}
static void put_ntp(unsigned char* p, double t) {
    double s = t + 2208988800.0; uint32_t si = (uint32_t)s, fr = (uint32_t)((s - si) * 4294967296.0);
    p[0] = (unsigned char)(si >> 24); p[1] = (unsigned char)(si >> 16); p[2] = (unsigned char)(si >> 8); p[3] = (unsigned char)si;
    p[4] = (unsigned char)(fr >> 24); p[5] = (unsigned char)(fr >> 16); p[6] = (unsigned char)(fr >> 8); p[7] = (unsigned char)fr;
}
static double now_real(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int sntp(const char* where, char* report, size_t size) {
    char host[128], port[16] = "123"; snprintf(host, sizeof(host), "%s", where);
    char* colon = strrchr(host, ':'); if (colon && !strchr(colon + 1, ']')) { snprintf(port, sizeof(port), "%s", colon + 1); *colon = 0; }
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM}, *ai = NULL;
    if (getaddrinfo(host, port, &hints, &ai) || !ai) { snprintf(report, size, "failed: %s not found", host); return 2; }
    int s = socket(ai->ai_family, SOCK_DGRAM | SOCK_CLOEXEC, 0); if (s < 0) { freeaddrinfo(ai); snprintf(report, size, "failed: socket"); return 2; }
    unsigned char req[48] = {0x23}, rep[48]; double t1 = now_real(); put_ntp(req + 40, t1);
    if (sendto(s, req, sizeof(req), 0, ai->ai_addr, ai->ai_addrlen) != sizeof(req)) { freeaddrinfo(ai); close(s); snprintf(report, size, "failed: send"); return 2; }
    freeaddrinfo(ai);
    struct pollfd p = {s, POLLIN, 0}; ssize_t n = -1;
    if (poll(&p, 1, 4000) > 0) n = recv(s, rep, sizeof(rep), 0);
    double t4 = now_real(); close(s);
    if (n != 48) { snprintf(report, size, "failed: no answer from %s", where); return 3; }
    int mode = rep[0] & 7, version = (rep[0] >> 3) & 7, stratum = rep[1];
    if (mode != 4 || version < 3 || stratum < 1 || stratum > 15 || memcmp(rep + 24, req + 40, 8)) { snprintf(report, size, "failed: bad answer (mode %d stratum %d)", mode, stratum); return 3; }
    double t2 = ntp_seconds(rep + 32), t3 = ntp_seconds(rep + 40), offset = ((t2 - t1) + (t3 - t4)) / 2, delay = (t4 - t1) - (t3 - t2);
    if (offset > 50e-3 || offset < -50e-3) {
        double target = now_real() + offset; struct timespec ts = {(time_t)target, (long)((target - (time_t)target) * 1e9)};
        if (clock_settime(CLOCK_REALTIME, &ts)) { snprintf(report, size, "failed: cannot set the clock (%s)", strerror(errno)); return 4; }
    }
    snprintf(report, size, "synced server=%s offset=%.3f delay=%.3f stratum=%d", where, offset, delay, stratum);
    return 0;
}
static void start_sync(void) {
    if (sync_child > 0) { if (strcmp(asked, server)) { again = true; kill(sync_child, SIGKILL); } return; }   /* another server now: do not wait for the old one */
    snprintf(asked, sizeof(asked), "%s", server); again = false;
    char status[PATH_MAX]; snprintf(status, sizeof(status), "/run/user/%u/aurora-ntp-status", (unsigned)getuid());
    pid_t pid = fork(); if (pid < 0) return;
    if (!pid) {
        char report[200]; int code = sntp(server, report, sizeof(report));
        printf("[64] AURORA DATETIME NTP %s\n", report); fflush(stdout);
        char text[300]; int n = snprintf(text, sizeof(text), "%s at %ld\n", report, (long)time(NULL)); if (!aurora_conf_save(status, text, (size_t)n, false)) perror("aurora: clock status");
        _exit(code);
    }
    sync_child = pid; printf("[64] AURORA DATETIME NTP query server=%s pid=%ld\n", server, (long)pid); fflush(stdout);
}
bool aurora_datetime_reaped(pid_t pid, int status) {
    if (pid != sync_child) return false;
    sync_child = -1; char path[PATH_MAX]; snprintf(path, sizeof(path), "/run/user/%u/aurora-ntp-status", (unsigned)getuid());
    FILE* f = aurora_conf_read(path); if (f) { if (fgets(last, sizeof(last), f)) last[strcspn(last, "\n")] = 0; fclose(f); }
    bool good = WIFEXITED(status) && !WEXITSTATUS(status);
    if (again && ntp) start_sync();
    else if (ntp && !good) { retry_ms = retry_ms ? retry_ms * 2 : 30000; if (retry_ms > 3600000) retry_ms = 3600000; if (timer) wl_event_source_timer_update(timer, retry_ms); }   /* no network yet, for example */
    if (good) retry_ms = 0;
    again = false; aurora_shell_redraw(false); return true;
}
static int tick(void* data) { (void)data; if (ntp) start_sync(); wl_event_source_timer_update(timer, 3600 * 1000); return 0; }

/* ---------------------------------------------------------------- control commands */
static bool report(const char* args, const char* body, struct aurora_control_reply* reply, char* error, size_t error_size) {
    (void)args; (void)body; (void)error; (void)error_size;
    aurora_control_print(reply, "time=%ld zone=%s ntp=%d server=%s syncing=%d last=%s\n", (long)time(NULL), zone[0] ? zone : "UTC", ntp, server, sync_child > 0, last);
    return true;
}
static bool set(const char* args, const char* body, struct aurora_control_reply* reply, char* error, size_t error_size) {
    (void)body;
    /* the clock and its settings are the whole computer's, and are kept in the first account's folder */
    if (aurora_session_foreign() && strcmp(args, "sync")) { snprintf(error, error_size, "Only the first account of this computer can change the date and time"); return false; }
    if (!strncmp(args, "zone=", 5)) {
        if (!zone_ok(args + 5)) { snprintf(error, error_size, "unknown time zone"); return false; }
        snprintf(zone, sizeof(zone), "%s", args + 5); char text[160]; snprintf(text, sizeof(text), "%s\n", zone);
        if (!write_text("timezone", text)) { snprintf(error, error_size, "cannot save the time zone"); return false; }
        apply_zone(); aurora_shell_redraw(false);
        printf("[64] AURORA DATETIME ZONE %s\n", zone); fflush(stdout); return true;
    }
    if (!strncmp(args, "time=", 5)) {
        char* end; long long t = strtoll(args + 5, &end, 10); if (*end || t < 946684800LL || t > 4102444800LL) { snprintf(error, error_size, "time out of range"); return false; }
        if (ntp) { snprintf(error, error_size, "turn off automatic time first"); return false; }
        struct timespec ts = {(time_t)t, 0}; if (clock_settime(CLOCK_REALTIME, &ts)) { snprintf(error, error_size, "cannot set the clock: %s", strerror(errno)); return false; }
        printf("[64] AURORA DATETIME SET time=%lld\n", t); fflush(stdout); aurora_shell_redraw(false); return true;
    }
    if (!strncmp(args, "ntp=", 4)) {
        const char* s = strstr(args, "server=");
        if (s) { s += 7; size_t n = strcspn(s, " "); if (!n || n >= sizeof(server)) { snprintf(error, error_size, "bad server"); return false; }
            for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i]) && !strchr(".-:[]", s[i])) { snprintf(error, error_size, "bad server"); return false; }
            memcpy(server, s, n); server[n] = 0; }
        ntp = args[4] == '1'; if (!save_conf()) aurora_control_print(reply, "not-saved\n");
        printf("[64] AURORA DATETIME NTP %s server=%s\n", ntp ? "on" : "off", server); fflush(stdout);
        retry_ms = 0; if (ntp) start_sync(); else if (sync_child > 0) { again = false; kill(sync_child, SIGKILL); }
        return true;
    }
    if (!strcmp(args, "sync")) { start_sync(); return true; }
    snprintf(error, error_size, "usage: set-datetime zone=Z | time=EPOCH | ntp=0|1 [server=S] | sync"); return false;
}
void aurora_datetime_init(struct wl_event_loop* loop) {
    load(); apply_zone();
    aurora_control_register("datetime", false, report); aurora_control_register("set-datetime", false, set);
    timer = wl_event_loop_add_timer(loop, tick, NULL); if (timer) wl_event_source_timer_update(timer, ntp ? 10000 : 3600 * 1000);
    printf("[64] AURORA DATETIME zone=%s ntp=%d server=%s\n", zone[0] ? zone : "UTC", ntp, server); fflush(stdout);
}
