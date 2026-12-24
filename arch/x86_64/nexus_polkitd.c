/* nexus-polkitd: a small authorization broker, the NexusOS stand-in for polkitd (org.freedesktop.PolicyKit1).
 * Installed at /usr/libexec/nexus-polkitd and started as root (by nexusd on an ext4 root, by Aurora's root phase on a
 * FAT32 root). It decides whether a subject (a uid) may perform an action, consulting the shared accounts
 * (/etc/passwd, group, shadow via aurora_auth.c) so a privileged GUI operation can be gated on an administrator's
 * password instead of the whole session holding the capability. pkexec, nexus-netd (the network service) and desktop
 * apps ask it; it never runs the privileged work itself - the mechanism does, once AUTHORIZED.
 *
 * Wire protocol on the SOCK_STREAM Unix socket /run/nexus-polkit.sock (one request line per connection):
 *   QUERY <uid>[:<pid>] <action>                -> AUTHORIZED | CHALLENGE | DENIED <reason>
 *   CHECK <uid>[:<pid>] <action> [<password>]   -> AUTHORIZED | DENIED <reason>
 *   ACTIONS                             -> one "<action> <rule>[ active=<rule>]" line per known action, then END
 * This is the CheckAuthorization subset of org.freedesktop.PolicyKit1: QUERY is a check without
 * AllowUserInteraction (CHALLENGE == is_challenge), CHECK carries the authentication an auth agent collected
 * (AllowUserInteraction set). The caller passes the password it obtained from its own agent (the Aurora dialog);
 * the broker has it checked by the nexus-auth helper only (never in process), so the same per-account five-tries
 * lockout and 2 s delay as the lock screen and login apply; a locked-out account gets "DENIED throttled".
 *
 * Rules (freedesktop semantics): yes = always; auth_self = the subject's own password; auth_admin = an administrator's
 * password: the subject's own when it is an administrator (sudo/wheel), root's when the system has no administrator
 * account at all (polkit then offers root), otherwise denied; no = never. The *_keep rules remember a successful
 * authentication for an action for 5 minutes (polkit's temporary authorization), so the mechanism's later QUERY is
 * AUTHORIZED without a second dialog. It is remembered for one process and ends with it: another program of the same user
 * has to ask the user itself. That process is <pid> - a mechanism names its client (SO_PEERCRED), the dialog the program
 * that started it -, else the one that asks; when root asks and names none, nothing is remembered or used. An identity
 * without a password (empty hash, the FAT32 desktop's
 * accounts) authenticates without one, as pam_unix "nullok" (Debian's default) does: QUERY answers AUTHORIZED.
 * An action may carry a different rule for a subject in the active local session (polkit's allow_active, ACTIVE[]):
 * that is the seat's console user (prctl PR_NEXUS_SEAT), e.g. mounting removable media is "yes" there (desk3b).
 *
 * Hostile clients: the subject is bound to the connecting peer (SO_PEERCRED: a non-root client may only ask about its
 * own uid); a request must arrive within 5 s and fit 1 KiB; fields are parsed strictly (decimal uid, action
 * [A-Za-z0-9._-], no control characters); anything else is "DENIED malformed".
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "aurora_auth.h"

#define SOCK "/run/nexus-polkit.sock"
#define KEEP_SECONDS 300
enum { RULE_NO, RULE_YES, RULE_AUTH_SELF, RULE_AUTH_ADMIN, RULE_AUTH_SELF_KEEP, RULE_AUTH_ADMIN_KEEP };
static const char* const RULE_NAMES[] = {"no", "yes", "auth_self", "auth_admin", "auth_self_keep", "auth_admin_keep"};
static const struct { const char* action; int rule; } POLICY[] = {
    {"org.freedesktop.policykit.exec", RULE_AUTH_ADMIN},     /* pkexec: run a program as root */
    {"org.nexus.network.configure", RULE_AUTH_ADMIN_KEEP},   /* interfaces/routes/DNS/firewall/Wi-Fi (nexus-netd, Network panel) */
    {"org.nexus.network.vpn", RULE_AUTH_ADMIN_KEEP},         /* bring a VPN up/down */
    {"org.nexus.settings.datetime", RULE_AUTH_ADMIN_KEEP},   /* set the clock/timezone */
    {"org.nexus.disks.manage", RULE_AUTH_ADMIN},             /* Disk Utility: erase, check, mount internal disks, LUKS */
    {"org.nexus.settings.hostname", RULE_AUTH_ADMIN_KEEP},
    {"org.nexus.accounts.manage", RULE_AUTH_ADMIN},          /* add/delete/promote accounts (Settings > Users, desk2) */
    /* logind's power operations when the caller's own right does not suffice (polkit's auth_admin_keep defaults; nexus-logind
     * asks with interactive=true: Aurora's dialog) */
    {"org.freedesktop.login1.power-off", RULE_AUTH_ADMIN}, {"org.freedesktop.login1.power-off-multiple-sessions", RULE_AUTH_ADMIN},
    {"org.freedesktop.login1.power-off-ignore-inhibit", RULE_AUTH_ADMIN}, {"org.freedesktop.login1.reboot", RULE_AUTH_ADMIN},
    {"org.freedesktop.login1.reboot-multiple-sessions", RULE_AUTH_ADMIN}, {"org.freedesktop.login1.reboot-ignore-inhibit", RULE_AUTH_ADMIN},
    {"org.freedesktop.login1.suspend", RULE_AUTH_ADMIN}, {"org.freedesktop.login1.suspend-multiple-sessions", RULE_AUTH_ADMIN},
    {"org.freedesktop.login1.suspend-ignore-inhibit", RULE_AUTH_ADMIN}, {"org.freedesktop.login1.hibernate", RULE_AUTH_ADMIN},
    {"org.freedesktop.login1.hibernate-multiple-sessions", RULE_AUTH_ADMIN}, {"org.freedesktop.login1.hibernate-ignore-inhibit", RULE_AUTH_ADMIN},
    {"org.nexus.policy.query", RULE_YES},                    /* a harmless probe, for testing a reachable broker */
    /* desk3b: the root disk service nexus-diskd (udisks2's action names and defaults; allow_any/allow_inactive here, the
     * active local session's rule in ACTIVE[] below) */
    {"org.freedesktop.udisks2.filesystem-mount", RULE_AUTH_ADMIN},           /* removable media */
    {"org.freedesktop.udisks2.filesystem-mount-system", RULE_AUTH_ADMIN_KEEP}, /* internal disks */
    {"org.freedesktop.udisks2.filesystem-unmount-others", RULE_AUTH_ADMIN_KEEP},
    {"org.freedesktop.udisks2.eject-media", RULE_AUTH_ADMIN}, {"org.freedesktop.udisks2.eject-media-system", RULE_AUTH_ADMIN_KEEP},
    {"org.freedesktop.udisks2.power-off-drive", RULE_AUTH_ADMIN}, {"org.freedesktop.udisks2.power-off-drive-system", RULE_AUTH_ADMIN_KEEP},
    {"org.freedesktop.udisks2.modify-device", RULE_AUTH_ADMIN}, {"org.freedesktop.udisks2.modify-device-system", RULE_AUTH_ADMIN_KEEP},
    {"org.freedesktop.udisks2.encrypted-unlock", RULE_AUTH_ADMIN}, {"org.freedesktop.udisks2.encrypted-unlock-system", RULE_AUTH_ADMIN_KEEP},
    {"org.freedesktop.udisks2.encrypted-lock-others", RULE_AUTH_ADMIN_KEEP},
    {"org.nexus.disks.health", RULE_AUTH_ADMIN_KEEP},                        /* SMART / NVMe health log */
};
/* The rule for a subject in the active local session (polkit's <allow_active>): the seat's console user (prctl
 * PR_NEXUS_SEAT, set by Aurora at every session switch - logind's active session on this one-seat system). Actions not
 * listed use the same rule for every subject. */
static const struct { const char* action; int rule; } ACTIVE[] = {
    {"org.freedesktop.udisks2.filesystem-mount", RULE_YES}, {"org.freedesktop.udisks2.eject-media", RULE_YES},
    {"org.freedesktop.udisks2.power-off-drive", RULE_YES}, {"org.freedesktop.udisks2.encrypted-unlock", RULE_YES},
    {"org.freedesktop.udisks2.modify-device", RULE_AUTH_ADMIN_KEEP}, {"org.nexus.disks.health", RULE_YES},
};
#define PR_NEXUS_SEAT 0x4E585301
static bool active_subject(unsigned uid) {
    long console = prctl(PR_NEXUS_SEAT, 0, 0, 0, 0);
    return console >= 0 && (unsigned long)console == uid;
}
static int active_rule(const char* action) {
    for (unsigned i = 0; i < sizeof(ACTIVE) / sizeof(ACTIVE[0]); i++) if (!strcmp(ACTIVE[i].action, action)) return ACTIVE[i].rule;
    return -1;
}
static int rule_for(const char* action) {
    for (unsigned i = 0; i < sizeof(POLICY) / sizeof(POLICY[0]); i++) if (!strcmp(POLICY[i].action, action)) return POLICY[i].rule;
    return -1;
}
static void wipe(void* s, size_t n) { if (s) { volatile char* p = s; while (n--) *p++ = 0; } }
static time_t monotonic(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec; }

/* temporary authorizations (auth_*_keep), each for one process: its number and start time, for the number alone may be
 * another process's later (polkit's unix-process subject). pid 0: no process, nothing is remembered for it or used. */
struct subject { unsigned uid, pid; unsigned long long start; };
static struct { struct subject who; char action[128]; time_t until; } kept[32];
static bool same_process(const struct subject* a, const struct subject* b) { return a->uid == b->uid && a->pid == b->pid && a->start == b->start; }
static bool kept_valid(const struct subject* who, const char* action) {
    time_t now = monotonic();
    for (unsigned i = 0; who->pid && i < sizeof(kept) / sizeof(kept[0]); i++)
        if (kept[i].until > now && same_process(&kept[i].who, who) && !strcmp(kept[i].action, action)) return true;
    return false;
}
static void keep(const struct subject* who, const char* action) {
    unsigned slot = 0; time_t now = monotonic(); if (!who->pid) return;
    for (unsigned i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
        if (same_process(&kept[i].who, who) && !strcmp(kept[i].action, action)) { slot = i; break; }
        if (kept[i].until < kept[slot].until) slot = i;   /* the oldest (or an expired) entry */
    }
    kept[slot].who = *who; snprintf(kept[slot].action, sizeof(kept[slot].action), "%s", action); kept[slot].until = now + KEEP_SECONDS;
}
static bool proc_text(unsigned pid, const char* name, char* text, size_t size) {
    char path[48]; snprintf(path, sizeof(path), "/proc/%u/%s", pid, name);
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return false;
    ssize_t n = read(fd, text, size - 1); close(fd); text[n > 0 ? n : 0] = 0; return n > 0;
}
/* The start time of who->pid; one that is gone or runs as somebody else is no process of this subject. */
static void find_process(struct subject* who) {
    char text[4096]; unsigned real = ~0U; const char* p = text;
    if (who->pid && proc_text(who->pid, "status", text, sizeof(text)))
        for (; (p = strstr(p, "\nUid:")); p++) if (sscanf(p + 5, "%u", &real) != 1) real = ~0U;   /* the last one: the name above it is the process's own choice */
    p = real == who->uid && proc_text(who->pid, "stat", text, sizeof(text)) ? strrchr(text, ')') : NULL;   /* "PID (NAME) S PPID ...": the start time is field 22 */
    for (int field = 2; p && field < 22; field++) p = strchr(p + 1, ' ');
    if (!p || sscanf(p, "%llu", &who->start) != 1) who->pid = 0;
}
static bool administrators_exist(void) {   /* an account other than root in sudo/wheel */
    struct aurora_user list[64]; int n = aurora_users(list, 64, false);
    for (int i = 0; i < n; i++) if (list[i].uid && list[i].admin) return true;
    return false;
}

/* Decide (subject, action, password?). Returns 1 authorized, 0 challenge (needs auth, none given), -1 denied, -2 locked out.
 * password NULL: QUERY. The password is checked only by the nexus-auth helper (aurora_auth_verify_helper), never in this
 * process: the broker gets the same per-account five-tries lockout and 2 s wrong-password delay as the lock screen. */
static int decide(const struct subject* who, const char* action, const char* password, const char** why) {
    int rule = rule_for(action); unsigned uid = who->uid;
    *why = "not-authorized";
    if (rule < 0) { *why = "unknown-action"; return -1; }   /* implicit "no" */
    if (uid != 0 && active_rule(action) >= 0 && active_subject(uid)) rule = active_rule(action);   /* <allow_active> (desk3b) */
    if (rule == RULE_NO) return -1;
    if (rule == RULE_YES || uid == 0) return 1;   /* polkit: the root subject is always authorized */
    bool admin_rule = rule == RULE_AUTH_ADMIN || rule == RULE_AUTH_ADMIN_KEEP, keep_rule = rule >= RULE_AUTH_SELF_KEEP;
    struct aurora_user subject, identity;
    if (!aurora_user_by_uid(uid, &subject)) { *why = "unknown-user"; return -1; }
    identity = subject;
    if (admin_rule && !subject.admin) {
        if (administrators_exist() || !aurora_user_by_uid(0, &identity)) { *why = "not-an-administrator"; return -1; }   /* polkit offers root only without administrators */
    }
    if (keep_rule && (!password || !password[0]) && kept_valid(who, action)) return 1;   /* a CHECK with a password is always verified */
    if (identity.password == AURORA_PW_LOCKED) { *why = "account-locked"; return -1; }
    if (identity.password == AURORA_PW_NONE) return 1;                  /* pam_unix nullok */
    if (!password || !password[0]) return 0;                            /* QUERY, or CHECK without a password: challenge */
    int r = aurora_auth_verify_helper(identity.name, password);        /* the helper sleeps 2 s on a wrong password */
    if (r == AURORA_AUTH_OK) { if (keep_rule) keep(who, action); return 1; }
    if (r == AURORA_AUTH_THROTTLED) { *why = "throttled"; return -2; }
    if (r == AURORA_AUTH_UNAVAILABLE) *why = "no-helper";
    return -1;
}

static bool parse_uid(const char* s, unsigned* out) {
    if (!*s || strlen(s) > 10) return false;
    unsigned long v = 0; for (const char* p = s; *p; p++) { if (!isdigit((unsigned char)*p)) return false; v = v * 10 + (unsigned)(*p - '0'); }
    if (v > 0x7FFFFFFFUL) return false;
    *out = (unsigned)v; return true;
}
static bool parse_subject(char* s, struct subject* who) {   /* <uid>[:<pid>] */
    char* pid = strchr(s, ':'); if (pid) *pid++ = 0;
    memset(who, 0, sizeof(*who)); return parse_uid(s, &who->uid) && (!pid || (parse_uid(pid, &who->pid) && who->pid));
}
static bool action_ok(const char* s) {
    size_t n = strlen(s); if (!n || n > 127) return false;
    for (const char* p = s; *p; p++) if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '-' || *p == '_')) return false;
    return true;
}
/* One request line within 5 s; false on a timeout, a too-long line or embedded control characters / NUL. */
static bool read_line(int c, char* line, size_t size) {
    size_t used = 0; time_t until = monotonic() + 5;
    while (used + 1 < size) {
        int left = (int)(until - monotonic()); if (left <= 0) return false;
        struct pollfd p = {c, POLLIN, 0}; if (poll(&p, 1, left * 1000) <= 0) return false;
        ssize_t n = read(c, line + used, size - 1 - used); if (n <= 0) return false;
        for (ssize_t i = 0; i < n; i++) {
            char ch = line[used + i];
            if (ch == '\n') { line[used + i] = 0; return true; }
            if ((unsigned char)ch < 0x20 && ch != '\t') return false;
        }
        used += (size_t)n;
    }
    return false;   /* no newline within the limit */
}
static void serve(int c) {
    char line[1024];
    const char* reply = "DENIED malformed\n";
    char out[160];
    if (read_line(c, line, sizeof(line))) {
        if (!strcmp(line, "ACTIONS")) {
            for (unsigned i = 0; i < sizeof(POLICY) / sizeof(POLICY[0]); i++) {
                char l[200]; int a = active_rule(POLICY[i].action);
                int m = snprintf(l, sizeof(l), a >= 0 ? "%s %s active=%s\n" : "%s %s\n", POLICY[i].action, RULE_NAMES[POLICY[i].rule], a >= 0 ? RULE_NAMES[a] : "");
                if (m > 0) (void)!write(c, l, (size_t)m);
            }
            (void)!write(c, "END\n", 4); wipe(line, sizeof(line)); return;
        }
        /* VERB UID ACTION [PASSWORD (the rest of the line, may contain spaces)] */
        char* verb = line; char* uid_text = strchr(verb, ' ');
        char* action = uid_text ? strchr(uid_text + 1, ' ') : NULL;
        if (uid_text && action) {
            *uid_text++ = 0; *action++ = 0;
            char* password = strchr(action, ' '); if (password) *password++ = 0;
            struct subject who; bool query = !strcmp(verb, "QUERY"), check = !strcmp(verb, "CHECK");
            if ((query || check) && parse_subject(uid_text, &who) && action_ok(action) && (!password || strlen(password) <= 255) && !(query && password)) {
                /* The subject is the connecting process (SO_PEERCRED), never just the uid it claims: a client may only ask
                 * about itself; root may ask on behalf of another uid (as polkit lets a privileged mechanism do). */
                struct ucred peer; socklen_t len = sizeof(peer);
                if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &peer, &len) || (peer.uid != 0 && peer.uid != who.uid)) reply = "DENIED subject-mismatch\n";
                else {
                    if (!who.pid && peer.uid) who.pid = (unsigned)peer.pid;
                    find_process(&who);
                    const char* why; int d = decide(&who, action, query ? NULL : password ? password : "", &why);
                    if (d == 1) reply = "AUTHORIZED\n"; else if (d == 0) reply = "CHALLENGE\n";
                    else { snprintf(out, sizeof(out), "DENIED %s\n", why); reply = out; }
                    printf("[64] POLKIT %s uid=%u action=%s peer=%u -> %s", verb, who.uid, action, (unsigned)peer.uid, reply); fflush(stdout);
                }
            }
        }
    }
    (void)!write(c, reply, strlen(reply));
    wipe(line, sizeof(line));
}

int main(int argc, char** argv) {
    bool once = argc > 1 && !strcmp(argv[1], "--once");   /* test mode: serve a few requests then exit */
    signal(SIGPIPE, SIG_IGN);
    mkdir("/run", 0755);   /* the socket lives in /run (created if the root lacks it) */
    unlink(SOCK);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (s < 0) { perror("socket"); return 1; }
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strncpy(addr.sun_path, SOCK, sizeof(addr.sun_path) - 1);
    if (bind(s, (struct sockaddr*)&addr, sizeof(addr))) { perror("bind"); return 1; }
    chmod(SOCK, 0666);                                     /* any session process may ask; the broker authenticates */
    if (listen(s, 16)) { perror("listen"); return 1; }
    const char* readyfd = getenv("POLKITD_READYFD");   /* tell a launcher the socket is up (test synchronisation) */
    if (readyfd) { int fd = atoi(readyfd); if (fd >= 0) { (void)!write(fd, "R", 1); close(fd); } }
    /* Started by Aurora's root phase (FAT32 root): pid 1 (the desktop user) cannot signal a root process, so Shut Down
     * closes the pipe whose read end this is (aurora_netstatus.c) and end-of-file stops the broker. */
    const char* life = getenv("NEXUS_LIFELINE_FD"); int lifeline = -1;
    if (life && *life) { char* end; long n = strtol(life, &end, 10); if (!*end && n > 2 && n < 1024 && !fcntl((int)n, F_SETFD, FD_CLOEXEC)) lifeline = (int)n; }
    unsetenv("NEXUS_LIFELINE_FD");
    for (int served = 0; !once || served < 64; served++) {
        if (lifeline >= 0) {
            struct pollfd p[2] = {{s, POLLIN, 0}, {lifeline, POLLIN, 0}};
            if (poll(p, 2, -1) < 0) continue;
            char b; ssize_t n = p[1].revents ? read(lifeline, &b, 1) : 1;
            if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) { puts("[64] POLKIT STOP (the session is shutting down)"); fflush(stdout); break; }
            if (!(p[0].revents & POLLIN)) { served--; continue; }
        }
        int c = accept4(s, NULL, NULL, SOCK_CLOEXEC); if (c < 0) { if (errno == EINTR || errno == ECONNABORTED || errno == EMFILE) continue; break; }
        serve(c); close(c);
    }
    return 0;
}
