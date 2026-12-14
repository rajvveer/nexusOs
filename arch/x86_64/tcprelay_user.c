/* nexus-tcprelay: a test helper that lets a test on the host talk to a service of a guest program that only listens
 * on the loopback address (the DevTools port of a Chromium-based program).
 *
 *   nexus-tcprelay LISTEN_PORT TARGET_PORT                 listen on every address, pass each connection on to
 *                                                          127.0.0.1:TARGET_PORT (needs inbound connections allowed)
 *   nexus-tcprelay --out HOST_PORT TARGET_PORT [WORKERS]   the other way round, through any firewall: WORKERS (4)
 *                                                          connections are kept open to 10.0.2.2:HOST_PORT (the host
 *                                                          as QEMU's user network shows it); when the host sends the
 *                                                          first bytes on one, it is joined to 127.0.0.1:TARGET_PORT
 *                                                          until either side closes, then it is opened again
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int all(int fd, const char* data, ssize_t length) {
    while (length > 0) {
        ssize_t sent = write(fd, data, (size_t)length);
        if (sent < 0) { if (errno == EINTR) continue; return -1; }
        data += sent; length -= sent;
    }
    return 0;
}

static int dial(uint32_t address, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr = {htonl(address)}};
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr*)&to, sizeof(to))) { int error = errno; close(fd); errno = error; return -1; }
    return fd;
}

/* both directions until one side ends */
static void join(int a, int b) {
    struct pollfd fds[2] = {{a, POLLIN, 0}, {b, POLLIN, 0}};
    static char buffer[65536];
    for (;;) {
        if (poll(fds, 2, -1) < 0) { if (errno == EINTR) continue; return; }
        for (int i = 0; i < 2; i++) {
            if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            ssize_t got = read(fds[i].fd, buffer, sizeof(buffer));
            if (got <= 0) return;
            if (all(fds[1 - i].fd, buffer, got)) return;
        }
    }
}

static void nap(long ms) { struct timespec t = {ms / 1000, (ms % 1000) * 1000000L}; nanosleep(&t, NULL); }

static int outward(int host_port, int target_port, int workers) {
    printf("RELAY out: %d connections to 10.0.2.2:%d for 127.0.0.1:%d\n", workers, host_port, target_port); fflush(stdout);
    for (int w = 0; w < workers; w++) {
        pid_t child = fork();
        if (child) continue;
        for (;;) {
            int host = dial(0x0A000202u, host_port);                 /* 10.0.2.2 */
            if (host < 0) { nap(1000); continue; }
            struct pollfd wait = {host, POLLIN, 0};
            while (poll(&wait, 1, -1) < 0 && errno == EINTR) {}      /* idle until the host has something to say */
            if (wait.revents & POLLIN) {
                int target = dial(INADDR_LOOPBACK, target_port);
                if (target >= 0) { join(host, target); close(target); }
                else { const char* no = "HTTP/1.1 503 nothing listens on the target port\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; if (all(host, no, (ssize_t)strlen(no))) {} }
            }
            close(host);
        }
    }
    for (;;) pause();
}

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN); signal(SIGCHLD, SIG_IGN);
    if (argc >= 4 && !strcmp(argv[1], "--out")) return outward(atoi(argv[2]), atoi(argv[3]), argc >= 5 ? atoi(argv[4]) : 4);
    if (argc != 3) { fprintf(stderr, "usage: nexus-tcprelay LISTEN_PORT TARGET_PORT | --out HOST_PORT TARGET_PORT [WORKERS]\n"); return 64; }
    int listen_port = atoi(argv[1]), target_port = atoi(argv[2]), one = 1;
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) { perror("socket"); return 1; }
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons((uint16_t)listen_port), .sin_addr = {htonl(INADDR_ANY)}};
    if (bind(server, (struct sockaddr*)&at, sizeof(at)) || listen(server, 16)) { perror("bind/listen"); return 1; }
    printf("RELAY listening on %d -> 127.0.0.1:%d\n", listen_port, target_port); fflush(stdout);
    for (;;) {
        int client = accept(server, NULL, NULL);
        if (client < 0) { if (errno == EINTR) continue; perror("accept"); return 1; }
        pid_t child = fork();
        if (!child) {
            close(server);
            int target = dial(INADDR_LOOPBACK, target_port);
            if (target < 0) { printf("RELAY connect to 127.0.0.1:%d failed: %s\n", target_port, strerror(errno)); fflush(stdout); _exit(1); }
            join(client, target); _exit(0);
        }
        close(client);
    }
}
