/* nexus-gfx-tool: guest helper of the Windows-games graphics tests (tests/wine_gfx.py builds and stages it).
 *
 *   nexus-gfx-tool shot FILE             the composed picture of the primary display into FILE (Aurora's control socket
 *                                        "screenshot": "NXFRAME 1 <w> <h> <stride> <x> <y>\n" + XRGB8888 rows)
 *   nexus-gfx-tool serve PORT [ADDRESS]  poll the host test server (default 10.0.2.2) with GET /shot: an answer
 *                                        "200 NAME" takes a screenshot and POSTs it to /upload/NAME; ends when the
 *                                        server answers 410 or is gone for 60 s
 *
 * Why: with -device virtio-vga-gl -display sdl,gl=on (the launcher's --gpu mode) QEMU's scanout is an OpenGL texture and
 * the QMP screendump has no surface to read, so the test asks the compositor for the picture it presented. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* poll() bounds every wait on a socket (NexusOS has no SO_RCVTIMEO on inet or unix sockets): a connection that stops
 * answering costs one screenshot, not every one after it (the host keeps answering GET /shot until the upload came). */
#define HTTP_MS 10000
#define SHOT_MS 20000
static bool ready(int fd, short events, int ms) {
    struct pollfd p = {.fd = fd, .events = events};
    for (;;) {
        int n = poll(&p, 1, ms);
        if (n < 0 && errno == EINTR) continue;
        return n > 0 && !(p.revents & POLLNVAL);
    }
}

static int shot(const char* file) {
    const char* runtime = getenv("XDG_RUNTIME_DIR"); if (!runtime || runtime[0] != '/') runtime = "/run/user/1000";
    struct sockaddr_un address = {.sun_family = AF_UNIX}; snprintf(address.sun_path, sizeof(address.sun_path), "%s/aurora-control", runtime);
    int target = memfd_create("nexus-gfx-tool", MFD_CLOEXEC); if (target < 0) { perror("memfd_create"); return 1; }
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0 || connect(s, (struct sockaddr*)&address, sizeof(address))) { perror("aurora-control"); close(target); if (s >= 0) close(s); return 1; }
    char request[] = "screenshot\n"; char control[CMSG_SPACE(sizeof(int))]; memset(control, 0, sizeof(control));
    struct iovec iov = {request, sizeof(request) - 1};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    struct cmsghdr* header = CMSG_FIRSTHDR(&message); header->cmsg_level = SOL_SOCKET; header->cmsg_type = SCM_RIGHTS; header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &target, sizeof(int));
    if (sendmsg(s, &message, MSG_NOSIGNAL) != (ssize_t)(sizeof(request) - 1)) { perror("sendmsg"); close(target); close(s); return 1; }
    char reply[512]; size_t used = 0; bool ok = false, done = false;
    while (!done && used < sizeof(reply) - 1) {
        if (!ready(s, POLLIN, SHOT_MS)) break;
        ssize_t n = read(s, reply + used, sizeof(reply) - 1 - used); if (n < 0 && errno == EINTR) continue; if (n <= 0) break;
        used += (size_t)n; reply[used] = 0;
        for (char* line = reply; line && *line; ) {
            char* end = strchr(line, '\n'); if (!end) break;
            if (!strncmp(line, "OK", 2)) { ok = true; done = true; } else if (!strncmp(line, "ERROR", 5)) done = true;
            line = end + 1;
        }
    }
    close(s);
    if (!ok) { close(target); fprintf(stderr, "nexus-gfx-tool: screenshot failed: %s", used ? reply : "no reply\n"); return 1; }
    int out = open(file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); static char part[65536]; off_t at = 0; ssize_t n = 0;
    while (out >= 0 && (n = pread(target, part, sizeof(part), at)) > 0 && write(out, part, (size_t)n) == n) at += n;
    ok = out >= 0 && !n && at; if (out >= 0 && close(out)) ok = false;
    if (!ok) perror(file);
    close(target); return ok ? 0 : 1;
}
/* HTTP/1.0 to the host test server. Returns the status code (<0: no connection); the body (text) into reply; upload: a file to POST. */
static int http(const char* address, int port, const char* method, const char* target, const char* upload, char* reply, size_t size) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (inet_pton(AF_INET, address, &a.sin_addr) != 1) return -1;
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) return -1;
    if (connect(s, (struct sockaddr*)&a, sizeof(a))) { close(s); return -1; }
    FILE* in = upload ? fopen(upload, "rb") : NULL; long length = 0;
    if (upload) { if (!in) { close(s); return -2; } fseek(in, 0, SEEK_END); length = ftell(in); fseek(in, 0, SEEK_SET); }
    char head[512]; int n = snprintf(head, sizeof(head), "%s %s HTTP/1.0\r\nHost: %s\r\nContent-Length: %ld\r\n\r\n", method, target, address, length);
    bool ok = ready(s, POLLOUT, HTTP_MS) && write(s, head, (size_t)n) == n; static char buffer[1 << 16];
    while (ok && in) { size_t got = fread(buffer, 1, sizeof(buffer), in); if (!got) break; for (size_t sent = 0; ok && sent < got; ) { ssize_t w = ready(s, POLLOUT, HTTP_MS) ? write(s, buffer + sent, got - sent) : -1; if (w <= 0) ok = false; else sent += (size_t)w; } }
    if (in) fclose(in);
    size_t used = 0; while (ok && used < sizeof(buffer) - 1) { if (!ready(s, POLLIN, HTTP_MS)) { ok = false; break; } ssize_t got = read(s, buffer + used, sizeof(buffer) - 1 - used); if (got <= 0) break; used += (size_t)got; }
    close(s); if (!ok) return -1;   /* a timeout or a failed write: no answer (serve asks again) */
    buffer[used] = 0; int code = -1; sscanf(buffer, "HTTP/%*s %d", &code);
    char* body = strstr(buffer, "\r\n\r\n");
    if (reply && size) { snprintf(reply, size, "%s", body ? body + 4 : ""); char* end = strpbrk(reply, "\r\n"); if (end) *end = 0; }
    return code;
}
static int serve(int port, const char* address) {
    const char* file = "/tmp/nexus-gfx-shot.raw"; time_t last_seen = time(NULL);
    for (;;) {
        char name[128]; int code = http(address, port, "GET", "/shot", NULL, name, sizeof(name));
        if (code == 410) return 0;
        if (code < 0) { if (time(NULL) - last_seen > 60) return 0; usleep(200000); continue; }
        last_seen = time(NULL);
        if (code == 200 && name[0] && !strchr(name, '/') && strlen(name) < 100) {
            char target[160]; snprintf(target, sizeof(target), "/upload/%s", name);
            if (shot(file)) { int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (fd >= 0) { if (write(fd, "FAILED\n", 7) != 7) {} close(fd); } }   /* the host sees the failure */
            http(address, port, "POST", target, file, NULL, 0); unlink(file);
            continue;
        }
        usleep(100000);
    }
}
int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "shot")) return shot(argv[2]);
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "serve")) return serve(atoi(argv[2]), argc == 4 ? argv[3] : "10.0.2.2");
    fprintf(stderr, "usage: %s shot FILE | serve PORT [ADDRESS]\n", argv[0]); return 2;
}
