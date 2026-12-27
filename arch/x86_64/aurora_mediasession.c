/* Session media services: see aurora_mediasession.h. */
#define _GNU_SOURCE
#include "aurora_mediasession.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server.h>

#define DBUS_DAEMON "/usr/bin/dbus-daemon"
#define PIPEWIRE "/usr/bin/pipewire"
#define WIREPLUMBER "/usr/bin/wireplumber"
#define RESTARTS 3

enum { BUS, PW, WP, SERVICES };
static const char* const names[SERVICES] = {"dbus-daemon", "pipewire", "wireplumber"};
static pid_t pids[SERVICES] = {-1, -1, -1};
static unsigned restarts[SERVICES];
static bool own_bus, stopping, wanted[SERVICES];
static struct wl_event_source* timer;
static char runtime[96], bus_path[128], pw_path[128];
static unsigned waited;   /* timer ticks spent waiting for a socket */

static bool is_socket(const char* path) { struct stat st; return !stat(path, &st) && S_ISSOCK(st.st_mode); }
static void spawn(int which) {
    if (stopping || pids[which] > 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGCHLD, SIG_DFL); signal(SIGPIPE, SIG_DFL); setsid();
        if (which == BUS) {
            char address[160]; snprintf(address, sizeof(address), "--address=unix:path=%s", bus_path);
            execl(DBUS_DAEMON, "dbus-daemon", "--session", address, "--nofork", "--nopidfile", "--nosyslog", (char*)NULL);
        } else if (which == PW) execl(PIPEWIRE, "pipewire", (char*)NULL);
        else execl(WIREPLUMBER, "wireplumber", (char*)NULL);
        _exit(127);
    }
    if (pid < 0) { perror("aurora media session"); return; }
    pids[which] = pid;
    printf("[64] AURORA MEDIA SESSION %s pid=%ld\n", names[which], (long)pid); fflush(stdout);
}
/* Start what is wanted in order: the bus, then PipeWire once the bus socket exists, then WirePlumber once PipeWire's. */
static int step(void* data) {
    (void)data; if (stopping) return 0;
    bool again = false;
    if (wanted[BUS] && pids[BUS] <= 0 && own_bus) spawn(BUS);
    bool bus_ready = is_socket(bus_path);
    if (wanted[PW] && pids[PW] <= 0) { if (bus_ready || waited >= 50) spawn(PW); else again = true; }   /* 5 s at most for the bus */
    if (wanted[WP] && pids[WP] <= 0) { if (pids[PW] > 0 && is_socket(pw_path) && bus_ready) spawn(WP); else if (waited < 100) again = true; }
    if (again) { waited++; wl_event_source_timer_update(timer, 100); }
    else if (waited) { printf("[64] AURORA MEDIA SESSION ready bus=%d pipewire=%d\n", bus_ready, is_socket(pw_path)); fflush(stdout); waited = 0; }
    return 0;
}
void aurora_mediasession_start(struct wl_event_loop* loop) {
    const char* dir = getenv("XDG_RUNTIME_DIR");
    if (!loop || !dir || dir[0] != '/' || strlen(dir) >= sizeof(runtime) - 16) return;
    snprintf(runtime, sizeof(runtime), "%s", dir); snprintf(bus_path, sizeof(bus_path), "%s/bus", runtime); snprintf(pw_path, sizeof(pw_path), "%s/pipewire-0", runtime);
    wanted[PW] = !access(PIPEWIRE, X_OK); wanted[WP] = wanted[PW] && !access(WIREPLUMBER, X_OK);
    const char* address = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (!address && !access(DBUS_DAEMON, X_OK)) {   /* no service manager runs the session bus: Aurora does (FAT32 roots) */
        own_bus = wanted[BUS] = true;
        char value[160]; snprintf(value, sizeof(value), "unix:path=%s", bus_path);
        if (is_socket(bus_path)) unlink(bus_path);   /* a stale socket of an earlier boot (the runtime folder is not tmpfs everywhere) */
        setenv("DBUS_SESSION_BUS_ADDRESS", value, 1);   /* every program Aurora starts from now on */
    }
    if (!wanted[BUS] && !wanted[PW]) return;
    timer = wl_event_loop_add_timer(loop, step, NULL);
    if (!timer) return;
    step(NULL);
}
bool aurora_mediasession_reaped(pid_t pid, int status) {
    int which = -1; for (int i = 0; i < SERVICES; i++) if (pids[i] == pid && pid > 0) which = i;
    if (which < 0) return false;
    pids[which] = -1;
    printf("[64] AURORA MEDIA SESSION %s exited status=%d\n", names[which], status); fflush(stdout);
    if (!stopping && restarts[which] < RESTARTS && timer) {
        restarts[which]++;
        if (which == PW && pids[WP] > 0) kill(pids[WP], SIGTERM);   /* WirePlumber follows a new PipeWire */
        wl_event_source_timer_update(timer, 1000 * (int)restarts[which]);
    }
    return true;
}
void aurora_mediasession_stop(void) {
    stopping = true;
    for (int i = SERVICES - 1; i >= 0; i--) if (pids[i] > 0) kill(pids[i], SIGTERM);
}
