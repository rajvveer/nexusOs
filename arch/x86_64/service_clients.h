/* The clients of a small root service (nexus-polkitd, nexus-netd) on its Unix socket. Their requests are read side by
 * side, so one that connects and stays silent keeps nobody waiting: it only has a place until its 5 s are over, and a
 * user other than root gets PLACES_EACH of them (one more costs that user's oldest). What a whole request is says the
 * service in request_end(). Define REQUEST_SIZE, the longest request and its final 0, before the #include. */
#ifndef NEXUS_SERVICE_CLIENTS_H
#define NEXUS_SERVICE_CLIENTS_H
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PLACES 32
#define PLACES_EACH 8
#define REQUEST_SECONDS 5
struct client { int fd; struct ucred peer; time_t until; size_t used; char text[REQUEST_SIZE]; };   /* fd -1: a free place */
static struct client clients[PLACES];
/* Bytes [from, used) of k->text are new; last: nothing follows. 1: the request is whole, 0: more has to come, -errno: it is none. */
static int request_end(struct client* k, size_t from, bool last);

static time_t clients_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec; }
static void clients_start(void) { for (int i = 0; i < PLACES; i++) clients[i].fd = -1; }
static void client_leave(struct client* k) { close(k->fd); k->fd = -1; explicit_bzero(k->text, sizeof(k->text)); }   /* (it can hold a password) */
static void client_admit(int c) {
    struct ucred peer; socklen_t size = sizeof(peer); struct client* at = NULL, *own = NULL, *oldest = NULL; int mine = 0;
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &peer, &size)) { close(c); return; }
    for (struct client* k = clients; k < clients + PLACES; k++) {
        if (k->fd < 0) { if (!at) at = k; continue; }
        if (k->peer.uid == peer.uid) { mine++; if (!own || k->until < own->until) own = k; }
        if (k->peer.uid && (!oldest || k->until < oldest->until)) oldest = k;
    }
    if (peer.uid && mine >= PLACES_EACH) at = own; else if (!at) at = oldest;
    if (!at) { close(c); return; }   /* (every place is root's) */
    if (at->fd >= 0) client_leave(at);
    at->fd = c; at->peer = peer; at->until = clients_now() + REQUEST_SECONDS; at->used = 0;
}
static int client_take(struct client* k) {   /* all it has sent since; the answer of request_end() */
    for (;;) {
        ssize_t n = recv(k->fd, k->text + k->used, sizeof(k->text) - 1 - k->used, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return errno == EAGAIN ? 0 : -errno;
        size_t from = k->used; k->used += (size_t)n; k->text[k->used] = 0;
        int state = request_end(k, from, !n); if (state) return state;
        if (!n) return -ECONNRESET;
        if (k->used + 1 >= sizeof(k->text)) return -E2BIG;
    }
}
/* One round: waits for a new client on s, for a request, or for the end of the pipe life (-1: none), but at most most ms
 * (-1: no limit). serve(k, 1) gets a whole request, serve(k, -errno) one that is none (-ETIMEDOUT: not in time).
 * false: life has ended. */
static bool clients_round(int s, int life, int most, void (*serve)(struct client* k, int state)) {
    struct pollfd p[PLACES + 2] = {{s, POLLIN, 0}, {life, POLLIN, 0}}; time_t now = clients_now(); int wait = most;   /* (poll skips a descriptor of -1) */
    for (int i = 0; i < PLACES; i++) {
        p[i + 2] = (struct pollfd){clients[i].fd, POLLIN, 0}; if (clients[i].fd < 0) continue;
        int left = clients[i].until > now ? (int)(clients[i].until - now) * 1000 : 0; if (wait < 0 || left < wait) wait = left;
    }
    if (poll(p, PLACES + 2, wait) < 0) { if (errno != EINTR) usleep(100000); return true; }
    if (p[1].revents) { char b; ssize_t n = read(life, &b, 1); if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) return false; }
    for (int i = 0; i < PLACES; i++) {
        struct client* k = &clients[i]; if (k->fd < 0) continue;
        bool late = clients_now() >= k->until;   /* (when another request took long, this one may be there since) */
        int state = late || p[i + 2].revents ? client_take(k) : 0; if (!state && !late) continue;
        serve(k, state ? state : -ETIMEDOUT); client_leave(k);
    }
    if (p[0].revents) { int c = accept4(s, NULL, NULL, SOCK_CLOEXEC); if (c >= 0) client_admit(c); else if (errno != EINTR && errno != ECONNABORTED) usleep(100000); }
    return true;
}
#endif
