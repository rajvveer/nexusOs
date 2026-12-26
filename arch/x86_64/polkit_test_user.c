/* Authorization-broker + pkexec end-to-end check (tests/test_x64_polkit.py). Started as /sbin/init (root, via
 * /nexus/init-as-root). It launches /usr/libexec/nexus-polkitd and exercises the broker and pkexec:
 *   - broker QUERY: an auth_admin action challenges; a "yes" action is authorized; an unknown one is denied;
 *   - broker CHECK with the right / wrong password: authorized / denied; a non-admin is denied an admin action;
 *   - an administrator with an empty hash can sign in and set an initial password, but cannot authorize admin work;
 *   - the subject is bound to the connecting peer (SO_PEERCRED);
 *   - 40 silent connections of another user keep nobody waiting, and a request may come in pieces;
 *   - pkexec (through the broker) with the right password runs a program as root, without the caller's further
 *     descriptors; wrong password / non-admin refused;
 *   - a hostile caller (traps() below: SIGCHLD ignored, signals blocked, no file may grow, little address space): a wrong
 *     password stays wrong and is counted, also for an account whose hash nothing here can compute ('yves'), the right one
 *     still works, and the caller cannot kill or stop the helper to skip the two seconds that a wrong one costs;
 *   - lockout on the broker path: 5 wrong passwords for 'lockb' (each delayed 2 s by nexus-auth) and the 6th attempt -
 *     even with the RIGHT password - is "DENIED throttled"; the shared tally /var/lib/nexus-auth/lockb counts 5;
 *   - lockout on pkexec's fallback (broker stopped): the same for 'lockp', with the hostile caller;
 *   - recovery: once the 60 s lockout has expired both accounts authenticate again and their tallies reset to 0.
 * Prints POLKIT PASS lines and finally "POLKIT ALL PASSED"; any failure prints "POLKIT FAIL <n>" and exits 1. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "aurora_auth.h"

#define SOCK "/run/nexus-polkit.sock"
#define FIRST_PW "firstPass5"
#define NEXUS_PW "nexusPass1"
#define ALICE_PW "alicePass2"
#define LOCKB_PW "lockbPass3"   /* uid 1002, admin: locked out through the broker */
#define LOCKP_PW "lockpPass4"   /* uid 1003, admin: locked out through pkexec's fallback */

static int fail(int n) { printf("[64] POLKIT FAIL %d\n", n); fflush(stdout); return 1; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* One broker request; the reply line (no newline) into out. Returns 0 on success. */
static int broker_line(const char* request, char* out, size_t size) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0); if (s < 0) return -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX}; strncpy(a.sun_path, SOCK, sizeof(a.sun_path) - 1);
    if (connect(s, (struct sockaddr*)&a, sizeof(a))) { close(s); return -1; }
    if (write(s, request, strlen(request)) != (ssize_t)strlen(request)) { close(s); return -1; }
    char buf[128]; ssize_t n = read(s, buf, sizeof(buf) - 1); close(s);
    if (n <= 0) return -1; buf[n] = 0;
    buf[strcspn(buf, "\n")] = 0;
    strncpy(out, buf, size - 1); out[size - 1] = 0; return 0;
}
/* The reply's first token only (e.g. "DENIED not-authorized" -> "DENIED"). */
static int broker(const char* request, char* out, size_t size) {
    if (broker_line(request, out, size)) return -1;
    out[strcspn(out, " ")] = 0; return 0;
}

/* What a hostile caller can leave behind for a set-user-ID program; space: its address space limit, 0 for a friendly one */
static rlim_t space;
static void traps(void) {
    if (!space) return;
    struct rlimit files = {8, 8}, grow = {0, 0}, memory = {space, space}; sigset_t all; sigfillset(&all);
    signal(SIGCHLD, SIG_IGN); signal(SIGXFSZ, SIG_IGN); signal(SIGALRM, SIG_IGN); sigprocmask(SIG_SETMASK, &all, NULL);
    setrlimit(RLIMIT_NOFILE, &files); setrlimit(RLIMIT_FSIZE, &grow); setrlimit(RLIMIT_AS, &memory);
}
/* nexus-auth COMMAND USER as uid: its exit status, 128 + N for signal N. Input lacks the final newline. */
static int auth_command(unsigned uid, const char* command, const char* user, const char* input) {
    int in[2]; if (pipe(in)) return -1;
    pid_t pid = fork(); if (pid < 0) return -1;
    if (pid == 0) {
        dup2(in[0], 0); close(in[0]); close(in[1]); if (setgroups(0, NULL) || setgid(uid) || setuid(uid)) _exit(126);
        traps(); execl(AURORA_HELPER, "nexus-auth", command, user, (char*)NULL); _exit(126);
    }
    close(in[0]); (void)!write(in[1], input, strlen(input)); (void)!write(in[1], "\n", 1); close(in[1]);
    int status; if (waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
static int run_auth(unsigned uid, const char* user, const char* password) { return auth_command(uid, "verify", user, password); }
/* As the caller: the helper cannot be killed or stopped while it waits out a wrong password. */
static int skip_delay(void) {
    if (setgroups(0, NULL) || setgid(1000) || setuid(1000)) return 1;
    int in[2]; if (pipe(in)) return 2;
    pid_t pid = fork(); if (!pid) { dup2(in[0], 0); close(in[1]); execl("/usr/libexec/nexus-auth", "nexus-auth", "verify", "nexus", (char*)NULL); _exit(126); }
    double start = now(); char path[64], text[512] = ""; snprintf(path, sizeof(path), "/proc/%d/status", (int)pid); (void)!write(in[1], "wrongpw\n", 8); close(in[1]);
    for (int i = 0; i < 500 && !strstr(text, "\nUid:\t0\t0\t0\t"); i++) { usleep(10000); FILE* f = fopen(path, "r"); size_t n = f ? fread(text, 1, sizeof(text) - 1, f) : 0; text[n] = 0; if (f) fclose(f); }   /* (it has started) */
    int killed = kill(pid, SIGKILL) ? errno : 0, stopped = kill(pid, SIGSTOP) ? errno : 0, status; if (waitpid(pid, &status, 0) != pid) return 3;
    printf("[64] POLKIT helper: SIGKILL %s, SIGSTOP %s, status %x after %.1f s\n", strerror(killed), strerror(stopped), (unsigned)status, now() - start); fflush(stdout);
    return killed == EPERM && stopped == EPERM && WIFEXITED(status) && WEXITSTATUS(status) == 1 && now() - start >= 1.9 ? 0 : 4;
}

static const char* probe = "/bin/pkexec-probe";
/* Run pkexec as uid/gid with `password` on a pipe (PKEXEC_PASSFD), executing the probe which writes its
 * euid to stdout. Returns the probe's euid, or -1 if pkexec refused; pkexec's message goes to msg (if given). */
static int run_pkexec(unsigned uid, unsigned gid, const char* password, char* msg, size_t msgsize) {
    int pw[2], rp[2]; if (pipe(pw) || pipe(rp)) return -1;
    pid_t pid = fork(); if (pid < 0) return -1;
    if (pid == 0) {
        dup2(rp[1], 1); dup2(rp[1], 2); dup2(rp[1], 20); close(rp[0]); close(rp[1]);   /* 20: the program must not get it */
        char fd[8]; snprintf(fd, sizeof(fd), "%d", pw[0]); setenv("PKEXEC_PASSFD", fd, 1); close(pw[1]);
        if (gid) { setgroups(0, NULL); setgid(gid); } if (uid) setuid(uid);
        traps();
        char* argv[] = {"pkexec", (char*)probe, NULL};
        execv("/usr/bin/pkexec", argv); _exit(126);
    }
    close(pw[0]); close(rp[1]);
    (void)!write(pw[1], password, strlen(password)); (void)!write(pw[1], "\n", 1); close(pw[1]);
    char buf[256]; ssize_t n, used = 0;
    while (used < (ssize_t)sizeof(buf) - 1 && (n = read(rp[0], buf + used, sizeof(buf) - 1 - used)) > 0) used += n;
    close(rp[0]); buf[used] = 0;
    if (msg) { strncpy(msg, buf, msgsize - 1); msg[msgsize - 1] = 0; }
    int status; waitpid(pid, &status, 0);
    if (!used || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return -1;
    return atoi(buf);
}

/* nexus-auth's failure tally for user: the count, or -1 if there is none. */
static int tally(const char* user) {
    char path[96]; snprintf(path, sizeof(path), "/var/lib/nexus-auth/%s", user);
    FILE* f = fopen(path, "r"); if (!f) return -1;
    unsigned count = 0; int ok = fscanf(f, "%u", &count); fclose(f);
    return ok == 1 ? (int)count : -1;
}

static pid_t start_broker(void) {
    int rf[2]; if (pipe(rf)) return -1;
    unlink(SOCK);
    pid_t daemon = fork();
    if (daemon == 0) {
        close(rf[0]); char fd[8]; snprintf(fd, sizeof(fd), "%d", rf[1]); setenv("POLKITD_READYFD", fd, 1);
        char* a[] = {"nexus-polkitd", NULL}; execv("/usr/libexec/nexus-polkitd", a); _exit(127);
    }
    close(rf[1]); char r; ssize_t got = read(rf[0], &r, 1); close(rf[0]);
    return got == 1 ? daemon : -1;
}
/* As uid 1001: 40 connections that never send a whole line, then a sign on fd. */
static void crowd(int fd) {
    struct sockaddr_un a = {.sun_family = AF_UNIX}; strncpy(a.sun_path, SOCK, sizeof(a.sun_path) - 1);
    if (setgroups(0, NULL) || setgid(1001) || setuid(1001)) _exit(1);
    for (int i = 0; i < 40; i++) { int s = socket(AF_UNIX, SOCK_STREAM, 0); if (s < 0 || connect(s, (struct sockaddr*)&a, sizeof(a))) _exit(2); if (i & 1) (void)!send(s, "QUERY 1001 ", 11, MSG_NOSIGNAL); }
    (void)!write(fd, "R", 1); for (;;) pause();
}
static void stop_broker(pid_t daemon) { kill(daemon, 15); waitpid(daemon, NULL, 0); unlink(SOCK); }

int main(int argc, char** argv) {
    (void)argc;
    /* Installed as /sbin/init (the test) AND /bin/pkexec-probe (what pkexec runs): the probe just prints its euid so
     * the parent sees it really became root. Distinguish by the program name pkexec invoked us with. */
    char folder[256];
    if (argv[0] && strstr(argv[0], "probe")) { if (fcntl(20, F_GETFD) >= 0) puts("20 is still open"); else if (!getcwd(folder, sizeof(folder)) || strstr(folder, "bin")) puts("21: in the caller's folder"); else printf("%u\n", (unsigned)geteuid()); return 0; }
    if (argv[0] && strstr(argv[0], "chkpwd")) return 7;   /* as /usr/sbin/unix_chkpwd: "wrong password" */
    if (getuid() != 0) return fail(99);   /* the test half must be launched as root (init-as-root) */

    pid_t daemon = start_broker(); if (daemon < 0) return fail(2);
    printf("[64] POLKIT PASS broker started\n"); fflush(stdout);

    char out[128];
    if (broker("QUERY 1000 org.nexus.network.configure\n", out, sizeof(out)) || strcmp(out, "CHALLENGE")) return fail(3);
    printf("[64] POLKIT PASS QUERY auth_admin -> %s\n", out); fflush(stdout);
    if (broker("QUERY 1000 org.nexus.policy.query\n", out, sizeof(out)) || strcmp(out, "AUTHORIZED")) return fail(4);
    if (broker("QUERY 1000 org.nexus.bogus.action\n", out, sizeof(out)) || strcmp(out, "DENIED")) return fail(5);
    if (broker("CHECK 1000 org.nexus.network.configure " NEXUS_PW "\n", out, sizeof(out)) || strcmp(out, "AUTHORIZED")) return fail(6);
    printf("[64] POLKIT PASS CHECK admin+password -> AUTHORIZED\n"); fflush(stdout);
    if (broker("CHECK 1000 org.nexus.network.configure wrongpw\n", out, sizeof(out)) || strcmp(out, "DENIED")) return fail(7);
    printf("[64] POLKIT PASS CHECK admin+wrong-password -> DENIED\n"); fflush(stdout);
    /* alice (uid 1001) is not an administrator: an admin action is denied even with her correct password. */
    if (broker("CHECK 1001 org.nexus.network.configure " ALICE_PW "\n", out, sizeof(out)) || strcmp(out, "DENIED")) return fail(8);
    printf("[64] POLKIT PASS CHECK non-admin -> DENIED\n"); fflush(stdout);
    /* A passwordless login does not grant administrative rights, even if a CHECK carries arbitrary text. */
    if (run_auth(1005, "empty", "") != AURORA_AUTH_NO_PASSWORD) return fail(60);
    if (broker_line("QUERY 1005 org.nexus.network.configure\n", out, sizeof(out)) || strcmp(out, "DENIED password-required")) return fail(61);
    if (broker_line("CHECK 1005 org.freedesktop.policykit.exec \n", out, sizeof(out)) || strcmp(out, "DENIED password-required")) return fail(62);
    if (broker_line("CHECK 1005 org.nexus.accounts.manage arbitrary\n", out, sizeof(out)) || strcmp(out, "DENIED password-required")) return fail(63);
    if (broker("QUERY 1005 org.nexus.policy.query\n", out, sizeof(out)) || strcmp(out, "AUTHORIZED")) return fail(64);
    if (run_pkexec(1005, 1005, "", out, sizeof(out)) != -1 || !strstr(out, "authentication failed")) return fail(65);
    if (auth_command(1005, "passwd", "alice", "\n" FIRST_PW) != AURORA_AUTH_NO_PASSWORD) return fail(66);
    if (run_auth(1001, "alice", ALICE_PW) != AURORA_AUTH_OK) return fail(67);
    printf("[64] POLKIT PASS passwordless sign-in preserved, admin work denied by broker, pkexec and account helper\n"); fflush(stdout);
    /* Subject binding (SO_PEERCRED): a non-root client may only ask about its own uid. */
    pid_t asker = fork();
    if (asker == 0) {
        setgroups(0, NULL); setgid(1001); setuid(1001);
        char o[64];
        if (broker("QUERY 1000 org.nexus.policy.query\n", o, sizeof(o)) || strcmp(o, "DENIED")) _exit(1);   /* about someone else */
        if (broker("QUERY 1001 org.nexus.policy.query\n", o, sizeof(o)) || strcmp(o, "AUTHORIZED")) _exit(2); /* about itself */
        _exit(0);
    }
    int st; waitpid(asker, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("[64] POLKIT subject-binding child status %d\n", st); return fail(9); }
    printf("[64] POLKIT PASS subject bound to the peer uid (SO_PEERCRED)\n"); fflush(stdout);

    int sign[2]; char ready; if (pipe(sign)) return fail(46);
    pid_t silent = fork(); if (!silent) crowd(sign[1]);
    close(sign[1]); if (silent < 0 || read(sign[0], &ready, 1) != 1) return fail(46);
    double asked = now(); if (broker("QUERY 1000 org.nexus.policy.query\n", out, sizeof(out)) || strcmp(out, "AUTHORIZED")) return fail(47);
    double answered = now() - asked; if (answered > 4) { printf("[64] POLKIT answered after %.1f s\n", answered); return fail(48); }   /* (each silent one had cost 5 s) */
    struct sockaddr_un a = {.sun_family = AF_UNIX}; strncpy(a.sun_path, SOCK, sizeof(a.sun_path) - 1); int pieces = socket(AF_UNIX, SOCK_STREAM, 0); ssize_t got = -1;
    if (pieces >= 0 && !connect(pieces, (struct sockaddr*)&a, sizeof(a)) && write(pieces, "QUERY 1000 org.nexus", 20) == 20 && !usleep(200000) && write(pieces, ".policy.query\n", 14) == 14) got = read(pieces, out, sizeof(out) - 1);
    close(pieces); if (got != 11 || strncmp(out, "AUTHORIZED\n", 11)) return fail(49);
    kill(silent, SIGKILL); waitpid(silent, NULL, 0); close(sign[0]);
    printf("[64] POLKIT PASS 40 silent connections of another user: answered after %.2f s; a request in two pieces is one request\n", answered); fflush(stdout);

    if (run_pkexec(1000, 1000, NEXUS_PW, NULL, 0) != 0) return fail(10);   /* nexus is admin: via the broker */
    printf("[64] POLKIT PASS pkexec(admin, right password) ran as root (euid=0)\n"); fflush(stdout);
    probe = "./pkexec-probe"; if (chdir("/bin") || run_pkexec(1000, 1000, NEXUS_PW, out, sizeof(out)) != 0) { printf("[64] POLKIT ./PROGRAM: %s\n", out); return fail(55); }
    probe = "/bin/pkexec-probe"; if (chdir("/")) return fail(56);
    printf("[64] POLKIT PASS pkexec ./PROGRAM is the caller's file and runs in root's folder\n"); fflush(stdout);
    if (run_pkexec(1000, 1000, "wrongpw", NULL, 0) == 0) return fail(11);
    printf("[64] POLKIT PASS pkexec(admin, wrong password) refused\n"); fflush(stdout);
    if (run_pkexec(1001, 1001, ALICE_PW, NULL, 0) == 0) return fail(12);
    printf("[64] POLKIT PASS pkexec(non-admin) refused\n"); fflush(stdout);

    /* The hostile caller. yves: every answer but "right" is good, whatever still fits into the address space. */
    static const unsigned mib[] = {2, 3, 4, 5, 6, 8, 12, 64};
    for (unsigned i = 0; i < sizeof(mib) / sizeof(*mib); i++) {
        space = (rlim_t)mib[i] << 20; int code = run_auth(1004, "yves", "anything"); printf("[64] POLKIT yves with %u MiB: %d\n", mib[i], code); fflush(stdout);
        if (code == 0 || (mib[i] == 64 && code != 5 && code != 1 && code != 9)) return fail(50);   /* (with room to run: it cannot check, or it is wrong) */
    }
    if (run_auth(1000, "nexus", NEXUS_PW) != 0 || tally("nexus") != 0) return fail(51);
    if (run_auth(1000, "nexus", "wrongpw") != 1 || tally("nexus") != 1) { printf("[64] POLKIT tally %d\n", tally("nexus")); return fail(52); }
    if (run_pkexec(1000, 1000, "wrongpw", NULL, 0) == 0) return fail(53);
    if (run_pkexec(1000, 1000, NEXUS_PW, NULL, 0) != 0) return fail(54);
    space = 0;
    printf("[64] POLKIT PASS hostile caller (SIGCHLD ignored, signals blocked, FSIZE 0, small address space): wrong passwords refused and counted, the right one works\n"); fflush(stdout);
    fflush(stdout); pid_t impatient = fork(); if (!impatient) _exit(skip_delay());
    int skipped; if (waitpid(impatient, &skipped, 0) != impatient || !WIFEXITED(skipped) || WEXITSTATUS(skipped)) return fail(55);
    if (run_auth(1000, "nexus", NEXUS_PW) != 0) return fail(56);
    printf("[64] POLKIT PASS the caller can neither kill nor stop the helper during its delay\n"); fflush(stdout);

    /* Lockout on the broker path (lockb): five wrong passwords, each delayed by the helper, then the right one. */
    double t0 = now();
    for (int i = 0; i < 5; i++)
        if (broker_line("CHECK 1002 org.nexus.network.configure wrongpw\n", out, sizeof(out)) || strcmp(out, "DENIED not-authorized")) return fail(20 + i);
    double took = now() - t0;
    if (took < 9.0) { printf("[64] POLKIT broker 5 wrong took %.1f s\n", took); return fail(26); }   /* 5 x 2 s helper delay */
    if (tally("lockb") != 5) { printf("[64] POLKIT lockb tally %d\n", tally("lockb")); return fail(27); }
    if (broker_line("CHECK 1002 org.nexus.network.configure " LOCKB_PW "\n", out, sizeof(out)) || strcmp(out, "DENIED throttled")) {
        printf("[64] POLKIT broker 6th reply '%s'\n", out); return fail(28);
    }
    if (tally("lockb") != 5) return fail(29);   /* the locked-out attempt is not even checked */
    printf("[64] POLKIT PASS broker lockout: 5 wrong (%.1f s, tally 5), 6th (right password) -> DENIED throttled\n", took); fflush(stdout);

    /* pkexec's fallback: stop the broker, so pkexec checks through the helper itself. */
    stop_broker(daemon);
    char msg[256];
    if (run_pkexec(1005, 1005, "", msg, sizeof(msg)) != -1 || !strstr(msg, "authentication failed")) return fail(68);
    if (auth_command(1005, "passwd", "empty", "\n") != AURORA_AUTH_INVALID) return fail(69);
    if (auth_command(1005, "passwd", "empty", "\n" FIRST_PW) != AURORA_AUTH_OK) return fail(70);
    if (auth_command(1005, "passwd", "empty", "\notherPass6") != AURORA_AUTH_WRONG) return fail(71);
    if (run_pkexec(1005, 1005, FIRST_PW, msg, sizeof(msg)) != 0) return fail(72);
    printf("[64] POLKIT PASS pkexec fallback denied until the account sets its own first password\n"); fflush(stdout);
    if (run_pkexec(1000, 1000, NEXUS_PW, msg, sizeof(msg)) != 0) { printf("[64] POLKIT fallback: %s\n", msg); return fail(30); }
    printf("[64] POLKIT PASS pkexec fallback (no broker) ran as root with the right password\n"); fflush(stdout);
    t0 = now(); space = 64 << 20;
    if (run_pkexec(1004, 1004, "anything", NULL, 0) == 0) return fail(45);
    for (int i = 0; i < 5; i++) if (run_pkexec(1003, 1003, "wrongpw", NULL, 0) == 0) return fail(31 + i);
    space = 0; took = now() - t0;
    if (took < 9.0) { printf("[64] POLKIT pkexec 5 wrong took %.1f s\n", took); return fail(36); }
    if (tally("lockp") != 5) { printf("[64] POLKIT lockp tally %d\n", tally("lockp")); return fail(37); }
    double locked_at = now();
    if (run_pkexec(1003, 1003, LOCKP_PW, msg, sizeof(msg)) == 0 || !strstr(msg, "too many failed attempts")) {
        printf("[64] POLKIT pkexec 6th: %s\n", msg); return fail(38);
    }
    if (tally("lockp") != 5) return fail(39);
    printf("[64] POLKIT PASS pkexec fallback lockout: 5 wrong (%.1f s, tally 5), 6th (right password) refused: too many failed attempts\n", took); fflush(stdout);

    /* Recovery: nexus-auth stops an account's checks for 60 s after the 5th failure; wait it out. */
    double wait = 62.0 - (now() - locked_at); if (wait > 0) sleep((unsigned)wait + 1);
    if (run_pkexec(1003, 1003, LOCKP_PW, msg, sizeof(msg)) != 0) { printf("[64] POLKIT lockp recovery: %s\n", msg); return fail(40); }
    if (tally("lockp") != 0) return fail(41);   /* a right password resets the count */
    daemon = start_broker(); if (daemon < 0) return fail(42);
    if (broker("QUERY 1005 org.nexus.network.configure\n", out, sizeof(out)) || strcmp(out, "CHALLENGE")) return fail(73);
    if (broker("CHECK 1005 org.nexus.network.configure " FIRST_PW "\n", out, sizeof(out)) || strcmp(out, "AUTHORIZED")) return fail(74);
    printf("[64] POLKIT PASS new password required and accepted by broker\n"); fflush(stdout);
    if (broker_line("CHECK 1002 org.nexus.network.configure " LOCKB_PW "\n", out, sizeof(out)) || strcmp(out, "AUTHORIZED")) {
        printf("[64] POLKIT lockb recovery reply '%s'\n", out); return fail(43);
    }
    if (tally("lockb") != 0) return fail(44);
    printf("[64] POLKIT PASS lockout expired after 60 s: lockb (broker) and lockp (pkexec) authenticate again, tallies reset\n"); fflush(stdout);

    stop_broker(daemon);
    printf("[64] POLKIT ALL PASSED\n"); fflush(stdout);
    return 0;
}
