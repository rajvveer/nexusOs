/* Blocking nexus-diskd client with the polkit agent step (nexus_diskd.h): Files, Disk Utility, udisksctl (desk3b). */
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
bool diskd_exchange(const char* request, char* reply, size_t size) {
    reply[0] = 0;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) { snprintf(reply, size, "ERROR socket: %s", strerror(errno)); return false; }
    struct sockaddr_un a = {.sun_family = AF_UNIX}; snprintf(a.sun_path, sizeof(a.sun_path), "%s", DISKD_SOCKET);
    if (connect(s, (struct sockaddr*)&a, sizeof(a))) { snprintf(reply, size, "ERROR the disk service (nexus-diskd) is not running: %s", strerror(errno)); close(s); return false; }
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

/* aurora-app authenticate ACTION --passfd 3: the Aurora dialog (nexus-polkitd checks the password); the password
 * comes back on the pipe. 0 authorized (password set), 1 cancelled, else failed. */
static int agent(const char* action, const char* app, char* password, size_t size) {
    password[0] = 0;
    if (access("/bin/aurora-app", X_OK)) return 2;
    int p[2]; if (pipe2(p, O_CLOEXEC)) return 2;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return 2; }
    if (!pid) {
        if (p[1] == 3 ? fcntl(3, F_SETFD, 0) < 0 : dup2(p[1], 3) < 0) _exit(2);   /* dup2 clears close-on-exec on fd 3 */
        execl("/bin/aurora-app", "aurora-app", "authenticate", action, "--app", app && app[0] ? app : "Disks", "--passfd", "3", (char*)NULL);
        _exit(2);
    }
    close(p[1]);
    size_t used = 0; ssize_t n;
    while (used + 1 < size && (n = read(p[0], password + used, size - 1 - used)) != 0) { if (n < 0) { if (errno == EINTR) continue; break; } used += (size_t)n; }
    close(p[0]); password[used] = 0; password[strcspn(password, "\n")] = 0;
    int status = 0; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status)) return 2;
    return WEXITSTATUS(status);
}
bool diskd_request(const char* request, const char* key, char* reply, size_t size, bool interactive, const char* app) {
    char text[DISKD_REQUEST_MAX];
    int n = snprintf(text, sizeof(text), "%s\n%s%s%s", request, key ? "KEY " : "", key ? key : "", key ? "\n" : "");
    if (n < 0 || (size_t)n >= sizeof(text) || strchr(request, '\n') || (key && strchr(key, '\n'))) { snprintf(reply, size, "INVALID request too large or malformed"); wipe(text, sizeof(text)); return true; }
    bool ok = diskd_exchange(text, reply, size);
    for (int round = 0; ok && interactive && round < 3 && !strncmp(reply, "AUTH-REQUIRED ", 14); round++) {   /* e.g. to erase, then to unmount another user's volume */
        char action[128]; snprintf(action, sizeof(action), "%s", reply + 14); action[strcspn(action, " \n")] = 0;
        char password[256]; int a = agent(action, app, password, sizeof(password));
        if (a) snprintf(reply, size, "DENIED %s", a == 1 ? "cancelled" : a == 3 ? "not-authorized" : a == 4 ? "throttled" : "no-authentication-agent");
        else {
            n = snprintf(text, sizeof(text), "%s\nAUTH %s\n%s%s%s", request, password, key ? "KEY " : "", key ? key : "", key ? "\n" : "");
            if (n > 0 && (size_t)n < sizeof(text) && !strchr(password, '\n')) ok = diskd_exchange(text, reply, size);
            else snprintf(reply, size, "INVALID request too large");
        }
        wipe(password, sizeof(password));
    }
    wipe(text, sizeof(text));
    return ok;
}
