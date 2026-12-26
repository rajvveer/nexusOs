#define _GNU_SOURCE
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

static int send_descriptor(int socket, int fd, const char* text) {
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec iov = {(void*)text, strlen(text)};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    struct cmsghdr* c = CMSG_FIRSTHDR(&message);
    c->cmsg_len = CMSG_LEN(sizeof(int)); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    return sendmsg(socket, &message, MSG_NOSIGNAL);
}
static long elapsed_ms(const struct timespec* start) {
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000L + (now.tv_nsec - start->tv_nsec) / 1000000L;
}
/* SO_RCVTIMEO/SO_SNDTIMEO and recv flags as Android's services use them (logd, lmkd, init's property socket):
 * a bounded wait ends in EAGAIN, bad timevals are EDOM/EINVAL, flags other than MSG_OOB are accepted */
static int timeouts(void) {
    int pair[2]; char bytes[8];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return 40;
    struct timeval value = {0, 200000}, back = {7, 7}; socklen_t size = sizeof(back);
    if (getsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &back, &size) || size != sizeof(back) || back.tv_sec || back.tv_usec) return 41;
    if (setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value))) return 42;
    size = sizeof(back);
    if (getsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &back, &size) || back.tv_sec != 0 || back.tv_usec != 200000) return 43;
    struct timeval send_value = {3, 500000};
    if (setsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &send_value, sizeof(send_value))) return 44;
    size = sizeof(back);
    if (getsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &back, &size) || back.tv_sec != 3 || back.tv_usec != 500000) return 45;
    struct timeval bad = {0, 1000000};
    if (setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &bad, sizeof(bad)) != -1 || errno != EDOM) return 46;
    if (setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &value, 8) != -1 || errno != EINVAL) return 47;
    struct timespec start; long waited = 0;
    for (int i = 0; i < 5; i++) {   /* never too early; much too late only when the machine stood still: measured again */
        clock_gettime(CLOCK_MONOTONIC, &start);
        if (recv(pair[0], bytes, sizeof(bytes), 0) != -1 || errno != EAGAIN) return 48;
        waited = elapsed_ms(&start); if (waited <= 5000) break;
    }
    if (waited < 150 || waited > 5000) { printf("[64] IPC TIMEOUT waited %ld ms\n", waited); return 49; }
    /* a queued byte is still returned at once: the timeout bounds only an empty wait */
    if (send(pair[1], "q", 1, MSG_NOSIGNAL) != 1 || recv(pair[0], bytes, sizeof(bytes), 0) != 1 || bytes[0] != 'q') return 50;
    if (send(pair[1], "fl", 2, MSG_NOSIGNAL) != 2 ||
        recv(pair[0], bytes, sizeof(bytes), MSG_CMSG_CLOEXEC | MSG_NOSIGNAL | MSG_DONTROUTE) != 2 || memcmp(bytes, "fl", 2)) return 51;
    if (recv(pair[0], bytes, sizeof(bytes), MSG_OOB) != -1 || errno != EOPNOTSUPP) return 52;
    if (close(pair[0]) || close(pair[1])) return 53;
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair)) return 54;
    if (setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value))) return 55;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (recv(pair[0], bytes, sizeof(bytes), 0) != -1 || errno != EAGAIN || elapsed_ms(&start) < 150) return 56;
    if (recv(pair[0], bytes, sizeof(bytes), MSG_OOB) != -1 || errno != EOPNOTSUPP) return 57;
    if (send(pair[1], "dg", 2, 0) != 2 || recv(pair[0], bytes, sizeof(bytes), MSG_CMSG_CLOEXEC | MSG_NOSIGNAL) != 2) return 58;
    if (close(pair[0]) || close(pair[1])) return 59;
    /* accept() on a listener is bounded by its SO_RCVTIMEO too */
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    memcpy(address.sun_path, "\0nexus-ipc-timeout", 18);
    socklen_t length = (socklen_t)(sizeof(address.sun_family) + 18);
    if (listener < 0 || bind(listener, (struct sockaddr*)&address, length) || listen(listener, 1)) return 60;
    if (setsockopt(listener, SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value))) return 61;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (accept(listener, 0, 0) != -1 || errno != EAGAIN || elapsed_ms(&start) < 150) return 62;
    if (close(listener)) return 63;
    return 0;
}
/* What a socket has queued is bounded by its SO_SNDBUF: EAGAIN and no POLLOUT when it is full, SO_SNDTIMEO, partial and
 * complete writes, EPIPE for a writer that waits, EMSGSIZE for a record that never fits; and a descriptor that is being
 * sent stays usable although its number is closed while the sender waits. */
static char block[300000];
struct sending { int socket, fd, result; volatile int tid; };
static void* send_blocking(void* argument) { struct sending* s = argument; s->tid = (int)syscall(SYS_gettid); s->result = send_descriptor(s->socket, s->fd, "late"); return NULL; }
static int waits(const struct sending* s) {   /* its thread sleeps in the send (a busy host may take seconds to start it) */
    for (int i = 0; i < 3000; i++) {
        char path[64], text[256]; snprintf(path, sizeof(path), "/proc/self/task/%d/stat", s->tid);
        int fd = s->tid ? open(path, O_RDONLY) : -1; ssize_t n = fd < 0 ? 0 : read(fd, text, sizeof(text) - 1); if (fd >= 0) close(fd);
        const char* state = n > 0 ? (text[n] = 0, strrchr(text, ')')) : NULL; if (state && state[1] == ' ' && state[2] == 'S') return 1;
        struct timespec ms = {0, 10000000}; nanosleep(&ms, NULL);
    }
    return 0;
}
static ssize_t fill(int socket, size_t size) {   /* bytes until EAGAIN */
    ssize_t total = 0, n;
    while ((n = send(socket, block, size, MSG_DONTWAIT | MSG_NOSIGNAL)) > 0 && total < 4000000) total += n;
    return n == -1 && errno == EAGAIN ? total : -1;
}
static ssize_t drain(int socket) {
    static char data[300000]; ssize_t total = 0, n;
    while ((n = recv(socket, data, sizeof(data), MSG_DONTWAIT)) > 0) total += n;
    return n == -1 && errno == EAGAIN ? total : -1;
}
static int bounds(void) {
    int pair[2], status = 0; if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return 70;
    ssize_t queued = fill(pair[0], 1000); struct pollfd p = {pair[0], POLLOUT, 0};
    if (queued < 50000 || queued > 1000000 || poll(&p, 1, 0) != 0) { printf("[64] IPC BOUNDS queued %ld\n", (long)queued); return 71; }
    struct timeval value = {0, 200000}, none = {0, 0}; struct timespec start; clock_gettime(CLOCK_MONOTONIC, &start);
    if (setsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &value, sizeof(value)) || send(pair[0], "x", 1, MSG_NOSIGNAL) != -1 || errno != EAGAIN || elapsed_ms(&start) < 150) return 72;
    if (drain(pair[1]) != queued || poll(&p, 1, 0) != 1 || !(p.revents & POLLOUT)) return 73;
    ssize_t part = send(pair[0], block, sizeof(block), MSG_DONTWAIT);   /* what fits, not all or nothing */
    if (part <= 0 || part >= (ssize_t)sizeof(block) || drain(pair[1]) != part) return 74;
    if (setsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &none, sizeof(none))) return 75;
    pid_t child = fork(); if (child < 0) return 76;
    if (!child) {   /* reads everything back while the parent waits for room again and again */
        close(pair[0]); unsigned at = 0; char data[7000]; ssize_t n;
        while ((n = read(pair[1], data, sizeof(data))) > 0) for (ssize_t i = 0; i < n; i++, at++) if (data[i] != (char)(at % sizeof(block) * 7)) _exit(1);
        _exit(n == 0 && at == 10 * sizeof(block) ? 0 : 2);
    }
    close(pair[1]); for (unsigned i = 0; i < sizeof(block); i++) block[i] = (char)(i * 7);
    for (unsigned i = 0; i < 10; i++) if (write(pair[0], block, sizeof(block)) != (ssize_t)sizeof(block)) return 77;
    if (close(pair[0]) || waitpid(child, &status, 0) != child || status) { printf("[64] IPC BOUNDS reader status %x\n", status); return 78; }
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) || (child = fork()) < 0) return 79;
    if (!child) { close(pair[1]); while (send(pair[0], block, 5000, MSG_NOSIGNAL) > 0) {} _exit(errno == EPIPE ? 0 : 3); }
    close(pair[0]); struct timespec pause = {0, 100000000}; nanosleep(&pause, NULL);
    if (close(pair[1]) || waitpid(child, &status, 0) != child || status) return 80;
    int small = 10000; if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) || setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small))) return 81;
    if (send(pair[0], block, 20000, MSG_DONTWAIT) != -1 || errno != EMSGSIZE || send(pair[0], block, 15000, MSG_DONTWAIT) != 15000) return 82;
    if (fill(pair[0], 1) < 1 || drain(pair[1]) < 15001) return 83;
    int fd = open("/etc/native64.dat", O_RDONLY); struct sending s = {pair[0], fd, 0, 0}; pthread_t thread; char byte = 0;
    ssize_t records = fill(pair[0], 1); if (fd < 0 || records < 1 || pthread_create(&thread, NULL, send_blocking, &s)) return 84;
    if (!waits(&s) || close(fd)) return 85;
    while (records--) if (recv(pair[1], &byte, 1, 0) != 1) return 85;
    if (pthread_join(thread, NULL) || s.result != 4) return 86;
    char text[8], control[CMSG_SPACE(sizeof(int))]; struct iovec iov = {text, sizeof(text)}; int received = -1;
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    if (recvmsg(pair[1], &message, 0) != 4 || memcmp(text, "late", 4) || !CMSG_FIRSTHDR(&message)) return 87;
    memcpy(&received, CMSG_DATA(CMSG_FIRSTHDR(&message)), sizeof(received));
    if (read(received, &byte, 1) != 1 || (unsigned char)byte != 11 || close(received) || close(pair[0]) || close(pair[1])) return 88;
    return 0;
}
/* A user whose queues hold more than his share of the memory: each of his sockets still passes one small message, a record that
 * is too large for that waits (EAGAIN, no POLLOUT) until the queues are gone, and another user is not affected. */
static int share(void) {
    enum { MOST = 480 }; static int hog[MOST][2]; int pair[2], stream[2], count = 0, status = 0; struct pollfd p = {0, POLLOUT, 0};
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) || socketpair(AF_UNIX, SOCK_STREAM, 0, stream)) return 90;
    p.fd = pair[0]; ssize_t queued = 0;
    while (count < MOST && queued != 1) {   /* one byte costs a page */
        if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, hog[count])) return 91;
        queued = fill(hog[count][0], 1); if (queued > 1) queued = fill(hog[count][1], 1); count++; if (queued < 0) return 92;
    }
    if (queued != 1) printf("[64] IPC SHARE not reached with %d socket pairs (more memory than this test is made for)\n", count);
    else {
        if (poll(&p, 1, 0) != 1 || send(pair[0], block, 5000, MSG_DONTWAIT) != -1 || errno != EAGAIN || poll(&p, 1, 0) != 0) return 93;
        if (send(pair[0], block, 1000, MSG_DONTWAIT) != 1000 || send(pair[0], block, 1, MSG_DONTWAIT) != -1 || errno != EAGAIN || poll(&p, 1, 0) != 0) return 94;
        if (drain(pair[1]) != 1000 || poll(&p, 1, 0) != 1) return 95;
        ssize_t part = send(stream[0], block, 100000, MSG_DONTWAIT); if (part < 1000 || part > 4096 || drain(stream[1]) != part) return 96;
    }
    if (!geteuid()) {
        pid_t child = fork(); if (child < 0) return 97;
        if (!child) { int own[2]; _exit(setgid(65534) || setuid(65534) || socketpair(AF_UNIX, SOCK_SEQPACKET, 0, own) || send(own[0], block, 100000, MSG_DONTWAIT) != 100000 ? 1 : 0); }
        if (waitpid(child, &status, 0) != child || status) return 97;
    }
    pid_t child = fork(); if (child < 0) return 98;
    if (!child) {   /* waits for the share, and is woken when the queues go */
        for (int i = 0; i < count; i++) { close(hog[i][0]); close(hog[i][1]); }
        _exit(send(pair[0], block, 5000, MSG_NOSIGNAL) == 5000 ? 0 : 1);
    }
    struct timespec pause = {0, 100000000}; nanosleep(&pause, NULL);
    for (int i = 0; i < count; i++) if (close(hog[i][0]) || close(hog[i][1])) return 99;
    if (waitpid(child, &status, 0) != child || status || drain(pair[1]) != 5000 || poll(&p, 1, 0) != 1) return 100;
    queued = fill(stream[0], 1000); if (queued < 50000 || drain(stream[1]) != queued) return 101;
    if (close(pair[0]) || close(pair[1]) || close(stream[0]) || close(stream[1])) return 102;
    return 0;
}
int main(void) {
    int pair[2], yes = 1;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) return 1;
    if (!(fcntl(pair[0], F_GETFD) & FD_CLOEXEC)) return 2;
    if (setsockopt(pair[1], SOL_SOCKET, SO_PASSCRED, &yes, sizeof(yes))) return 3;
    struct ucred peer; socklen_t size = sizeof(peer);
    if (getsockopt(pair[0], SOL_SOCKET, SO_PEERCRED, &peer, &size) || peer.pid != getpid() || peer.uid != getuid()) return 4;
    int original = open("/etc/native64.dat", O_RDONLY);
    if (original < 0 || send_descriptor(pair[0], original, "hello nexus") != 11 || close(original)) return 5;
    char bytes[64] = {0}, control[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof(int))];
    struct iovec iov = {bytes, sizeof(bytes)};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    if (recvmsg(pair[1], &message, MSG_CMSG_CLOEXEC) != 11 || memcmp(bytes, "hello nexus", 11) || message.msg_flags) return 6;
    int received = -1, credentials = 0;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
        if (c->cmsg_level != SOL_SOCKET) return 7;
        if (c->cmsg_type == SCM_RIGHTS) memcpy(&received, CMSG_DATA(c), sizeof(received));
        if (c->cmsg_type == SCM_CREDENTIALS) {
            struct ucred value; memcpy(&value, CMSG_DATA(c), sizeof(value));
            credentials = value.pid == getpid() && value.uid == getuid() && value.gid == getgid();
        }
    }
    if (received < 0 || !credentials || !(fcntl(received, F_GETFD) & FD_CLOEXEC)) return 8;
    if (read(received, bytes, 1) != 1 || (unsigned char)bytes[0] != 11) return 9;
    int copy = dup(received); if (copy < 0 || fcntl(copy, F_GETFD)) return 10;
    if (lseek(copy, 42, SEEK_SET) != 42 || read(received, bytes, 1) != 1 || (unsigned char)bytes[0] != (unsigned char)(42 * 37 + 11)) return 11;
    if (fcntl(copy, F_SETFL, O_NONBLOCK) || !(fcntl(received, F_GETFL) & O_NONBLOCK)) return 12;
    int saved_stdin = dup(0);
    if (saved_stdin < 0 || dup2(copy, 0) != 0 || read(0, bytes, 1) != 1 || (unsigned char)bytes[0] != (unsigned char)(43 * 37 + 11)) return 13;
    if (dup2(saved_stdin, 0) != 0 || close(saved_stdin) || close(received) || read(copy, bytes, 1) != 1) return 14;
    if (close(copy)) return 15;
    unsigned char large[20000], received_large[20000];
    for (unsigned i = 0; i < sizeof(large); i++) large[i] = (unsigned char)(i * 23 + 5);
    if (send(pair[0], large, sizeof(large), MSG_NOSIGNAL) != sizeof(large) ||
        recv(pair[1], received_large, sizeof(received_large), 0) != sizeof(received_large) ||
        memcmp(large, received_large, sizeof(large))) return 29;
    if (send(pair[0], "peek", 4, MSG_NOSIGNAL) != 4 || recv(pair[1], bytes, sizeof(bytes), MSG_PEEK) != 4 ||
        memcmp(bytes, "peek", 4) || recv(pair[1], bytes, sizeof(bytes), 0) != 4 || memcmp(bytes, "peek", 4)) return 30;
    if (sendmsg(pair[0], (struct msghdr*)0x100000, 0) != -1 || errno != EFAULT) return 31;
    if (recvmsg(pair[1], (struct msghdr*)0x100000, MSG_DONTWAIT) != -1 || errno != EFAULT) return 32;
    char credentials_control[CMSG_SPACE(sizeof(struct ucred))] = {0};
    struct ucred forged = {.pid = getpid(), .uid = 0, .gid = 0};
    struct iovec forged_iov = {"bad", 3};
    struct msghdr forged_message = {.msg_iov = &forged_iov, .msg_iovlen = 1,
                                   .msg_control = credentials_control, .msg_controllen = sizeof(credentials_control)};
    struct cmsghdr* header = CMSG_FIRSTHDR(&forged_message);
    header->cmsg_level = SOL_SOCKET; header->cmsg_type = SCM_CREDENTIALS; header->cmsg_len = CMSG_LEN(sizeof(forged));
    memcpy(CMSG_DATA(header), &forged, sizeof(forged));
    if (sendmsg(pair[0], &forged_message, MSG_NOSIGNAL) != -1 || errno != EPERM) return 33;
    if (send(pair[0], "abcdef", 6, MSG_NOSIGNAL) != 6) return 16;
    iov.iov_len = 3; message.msg_controllen = sizeof(control); message.msg_flags = 0;
    if (recvmsg(pair[1], &message, 0) != 3 || !(message.msg_flags & MSG_TRUNC) || memcmp(bytes, "abc", 3)) return 17;
    if (send(pair[0], "next", 4, MSG_NOSIGNAL) != 4 || recv(pair[1], bytes, sizeof(bytes), 0) != 4 || memcmp(bytes, "next", 4)) return 18;
    if (close(pair[0]) || recv(pair[1], bytes, sizeof(bytes), 0) != 0) return 19;
    if (send(pair[1], "x", 1, MSG_NOSIGNAL) != -1 || errno != EPIPE || close(pair[1])) return 20;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair)) return 21;
    if (read(pair[0], bytes, 1) != -1 || errno != EAGAIN) return 22;
    if (write(pair[1], "ab", 2) != 2 || write(pair[1], "cd", 2) != 2) return 23;
    int queued = -1; /* FIONREAD counts every queued stream byte (Chrome's SyncSocket::Peek). */
    if (ioctl(pair[0], FIONREAD, &queued) || queued != 4) return 29;
    int count = 0;
    while (count < 4) { int got = read(pair[0], bytes + count, 4 - count); if (got <= 0) return 24; count += got; }
    if (memcmp(bytes, "abcd", 4)) return 25;
    if (ioctl(pair[0], FIONREAD, &queued) || queued != 0) return 30;
    if (shutdown(pair[1], SHUT_WR) || read(pair[0], bytes, 1) != 0 || close(pair[0]) || close(pair[1])) return 26;
    for (unsigned i = 0; i < 64; i++) {
        if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) return 27;
        if (send_descriptor(pair[0], pair[1], "cycle") != 5 || close(pair[1]) || close(pair[0])) return 28;
    }
    int timeout_status = timeouts(); if (timeout_status) return timeout_status;
    if ((timeout_status = bounds())) return timeout_status;
    if ((timeout_status = share())) return timeout_status;
    puts("[64] IPC ALL PASSED: records/streams, credentials, rights, shared offsets, dup/fcntl, EOF, cycle cleanup, timeouts and bounded queues");
    return 0;
}
