/* Blocking nexus-diskd client (nexus_diskd.h): Files, Disk Utility, udisksctl. It never sees the user's password. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "nexus_diskd.h"

static void wipe(void* p, size_t n) { volatile char* c = p; while (n--) *c++ = 0; }
static int opened = -1;
int diskd_open(void) {
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", DISKD_SOCKET);
    if (connect(s, (struct sockaddr*)&a, sizeof(a))) { int e = errno; close(s); errno = e; return -1; }
    return s;
}
void diskd_use(int fd) { opened = fd; }
bool diskd_exchange(const char* request, char* reply, size_t size) {
    reply[0] = 0; int s = opened; opened = -1;
    if (s < 0 && (s = diskd_open()) < 0) { snprintf(reply, size, "ERROR the disk service (nexus-diskd) is not running: %s", strerror(errno)); return false; }
    size_t n = strlen(request), done = 0;
    while (done < n) { ssize_t w = send(s, request + done, n - done, MSG_NOSIGNAL); if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; } done += (size_t)w; }
    shutdown(s, SHUT_WR);
    size_t used = 0; bool ok = true;   /* a service that is full answers BUSY without reading the request */
    /* format/check/luks can take minutes on a slow stick: no overall limit, but a dead peer ends with EOF */
    while (ok && used + 1 < size) {
        struct pollfd p = {s, POLLIN, 0}; int r = poll(&p, 1, 600000);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        ssize_t got = read(s, reply + used, size - 1 - used);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        used += (size_t)got;
    }
    close(s); reply[used] = 0;
    while (used && (reply[used - 1] == '\n' || reply[used - 1] == '\r')) reply[--used] = 0;
    if (!used) { snprintf(reply, size, "ERROR no answer from the disk service"); return false; }
    return true;
}
bool diskd_available(void) { char reply[64]; return diskd_exchange("PING\n", reply, sizeof(reply)) && !strncmp(reply, "OK", 2); }

bool diskd_request(const char* request, const char* key, char* reply, size_t size, bool interactive, const char* app) {
    char text[DISKD_REQUEST_MAX];
    int n = snprintf(text, sizeof(text), "%s\n%s%s%s%s%s%s", request, interactive ? "INTERACTIVE " : "", interactive ? app && app[0] ? app : "Disks" : "", interactive ? "\n" : "",
                     key ? "KEY " : "", key ? key : "", key ? "\n" : "");
    if (n < 0 || (size_t)n >= sizeof(text) || strchr(request, '\n') || (app && strchr(app, '\n')) || (key && strchr(key, '\n'))) { snprintf(reply, size, "INVALID request too large or malformed"); wipe(text, sizeof(text)); return true; }
    bool ok = diskd_exchange(text, reply, size);   /* the service shows the password dialog itself and answers when the user has */
    if (ok && interactive && !strncmp(reply, "AUTH-REQUIRED ", 14)) snprintf(reply, size, "DENIED no-authentication-agent");
    wipe(text, sizeof(text));
    return ok;
}
