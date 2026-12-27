/* Shared by the programs that check passwords or act for another user (nexus-auth, nexus-session, pkexec) and by those
 * that start them.
 *
 * A set-user-ID program inherits more from its caller than arguments and environment: closed standard descriptors,
 * ignored and blocked signals, running timers, resource limits and the umask. Each of them can make a call fail that
 * normally never does: with SIGCHLD ignored waitpid() has no status to give, with a tiny address space no library
 * loads, with a file size limit of 0 nothing is written. privileged_start() puts all of them back; it has to be the
 * first thing main() does. The callers' half of the same rule is child_status(): no status is never success. */
#ifndef NEXUS_PRIVILEGED_H
#define NEXUS_PRIVILEGED_H
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

/* Waits for the child pid: its exit status, or -1 when a signal ended it or waitpid() cannot tell (ECHILD). */
static inline int child_status(pid_t pid) {
    int status; pid_t got; if (pid <= 0) return -1;
    while ((got = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
    return got == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
/* The other end of the Unix socket fd belongs to root: of a connection, the program that listens; of a socketpair, the
 * program that made it. Asked before a password is sent and before an answer is believed. */
static inline bool root_peer(int fd) {
    struct ucred peer = {0, (uid_t)-1, (gid_t)-1}; socklen_t size = sizeof(peer);   /* (a system call filter can say "done" and do nothing) */
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) && size == sizeof(peer) && peer.uid == 0;
}
static inline void privileged_start(void) {
    static const struct { int what; struct rlimit limit; } limits[] = {
        {RLIMIT_FSIZE, {RLIM_INFINITY, RLIM_INFINITY}}, {RLIMIT_AS, {RLIM_INFINITY, RLIM_INFINITY}}, {RLIMIT_DATA, {RLIM_INFINITY, RLIM_INFINITY}},
        {RLIMIT_RSS, {RLIM_INFINITY, RLIM_INFINITY}}, {RLIMIT_CPU, {RLIM_INFINITY, RLIM_INFINITY}}, {RLIMIT_STACK, {8 << 20, RLIM_INFINITY}},
        {RLIMIT_NOFILE, {1024, 1048576}}, {RLIMIT_CORE, {0, RLIM_INFINITY}}};
    for (unsigned i = 0; i < sizeof(limits) / sizeof(*limits); i++) if (setrlimit(limits[i].what, &limits[i].limit) && geteuid() == 0) _exit(126);   /* (without privileges the caller's limits stay) */
    int fd; while ((fd = open("/dev/null", O_RDWR)) >= 0 && fd < 3) {}   /* 0-2 exist: no file opened later becomes the output */
    if (fd < 0) _exit(126);
    close(fd);
    for (int n = 1; n < NSIG; n++) signal(n, SIG_DFL);   /* (refused for SIGKILL and SIGSTOP) */
    sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL);
    struct itimerval off = {{0, 0}, {0, 0}}; setitimer(ITIMER_REAL, &off, NULL); setitimer(ITIMER_VIRTUAL, &off, NULL); setitimer(ITIMER_PROF, &off, NULL);
    prctl(PR_SET_PDEATHSIG, 0);
    umask(077);
}
#endif
