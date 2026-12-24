/* nexus-auth: NexusOS account helper, /usr/libexec/nexus-auth (set-user-ID root on ext4 roots).
 *
 *   nexus-auth status                       -> "posix=0|1 writable=0|1 libcrypt=0|1"
 *   nexus-auth verify USER                  stdin: PASSWORD          exit status: AURORA_AUTH_* (0 = right password). That an
 *                                           account is locked or has no password is told to root and to the account itself;
 *                                           anybody else hears "wrong password", just as late (an empty try at an account
 *                                           without a password is the right one)
 *   nexus-auth passwd USER                  stdin: OLD NEW           the user (old password), or an administrator (own password)
 *   nexus-auth useradd USER FULLNAME ADMIN  stdin: CALLER NEW        an administrator: new account, private group, /home/USER
 *   nexus-auth userdel USER                 stdin: CALLER            an administrator, not the caller's account (home kept)
 *   nexus-auth admin USER 0|1               stdin: CALLER            an administrator: sudo group membership
 * (stdin: one value per line). The caller is the real user ID the program was started with; main() remembers it and then
 * takes root for all three, because the owner of any of them could signal the helper: skip the delay, or stop it while it
 * holds an account's lock. A wrong password costs two seconds; five wrong ones for an account within 15 minutes stop its
 * checks for 60 s (AURORA_AUTH_THROTTLED; tally in /var/lib/nexus-auth, checks of one account serialised), so neither
 * the verify oracle nor parallel helpers allow fast guessing. A try is counted before its password is looked at.
 * /etc/passwd, group and shadow are rewritten whole under /etc/.pwd.lock (write, fsync, rename). Nothing is read from
 * the environment (and the kernel runs set-ID programs in secure mode: AT_SECURE, so ld.so ignores LD_PRELOAD /
 * LD_LIBRARY_PATH), and what else the caller could leave behind is put back first (privileged.h). */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "aurora_auth.h"
#include "privileged.h"

static uid_t caller_uid; static char message[160], input[3][512];
static int read_lines(int count) {   /* stdin lines (bounded), newline removed */
    static char buffer[1600]; size_t used = 0; ssize_t n;
    alarm(60);   /* the caller cannot end a helper that nobody feeds */
    while (used < sizeof(buffer) - 1 && (n = read(0, buffer + used, sizeof(buffer) - 1 - used)) > 0) used += (size_t)n;
    alarm(0); sigset_t all; sigfillset(&all); sigprocmask(SIG_SETMASK, &all, NULL);   /* from here on nothing ends a check, its delay or a change of /etc half-way (terminal keys, alarms) */
    buffer[used] = 0; char* p = buffer;
    for (int i = 0; i < count; i++) {
        char* end = strchr(p, '\n'); if (!end) end = p + strlen(p);
        size_t length = (size_t)(end - p); if (length >= sizeof(input[i])) return -1;
        memcpy(input[i], p, length); input[i][length] = 0; p = *end ? end + 1 : end;
    }
    memset(buffer, 0, sizeof(buffer)); return 0;
}
static void wipe(void) { memset(input, 0, sizeof(input)); }
static int fail(int code) { wipe(); if (code == AURORA_AUTH_WRONG) for (unsigned left = 2; left;) left = sleep(left); return code; }
static bool valid_name(const char* name) {
    if (!name[0] || strlen(name) > 31 || !(islower((unsigned char)name[0]) || name[0] == '_')) return false;
    for (const char* p = name; *p; p++) if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p) || *p == '_' || *p == '-')) return false;
    return true;
}
static bool valid_text(const char* text) { for (const char* p = text; *p; p++) if (*p == ':' || *p == '\n' || *p == ',' || (unsigned char)*p < 32) return false; return strlen(text) <= 64; }
static bool caller(struct aurora_user* u) { return aurora_user_by_uid(caller_uid, u) || (caller_uid == 0 && aurora_user_find("root", u)); }
/* Failed-password tally of one account (like pam_faillock), held locked until the helper exits (after the delay). The
 * try is written down as a wrong one first and taken back when the password was right: whatever ends the helper or makes
 * a later write fail, no guess is free. One record of a fixed size, one write: it is there or it is not. */
#define TALLY_DIR "/var/lib/nexus-auth"
#define TALLY_RECORD 32
static int tally_fd = -1; static bool tally_counted; static unsigned tally_count; static long tally_last;
static bool tally_write(unsigned count, long last) {
    char text[TALLY_RECORD + 1]; snprintf(text, sizeof(text), "%-10u %-20ld\n", count, last);
    return pwrite(tally_fd, text, TALLY_RECORD, 0) == TALLY_RECORD;
}
static void folder(const char* path, mode_t mode) { if (!mkdir(path, mode)) chmod(path, mode); }   /* (the umask is 077) */
static int tally_begin(const char* user) {
    if (geteuid() != 0) return AURORA_AUTH_OK;   /* not privileged (FAT root): /etc/shadow is readable anyway */
    if (!valid_name(user)) return AURORA_AUTH_INVALID;
    struct aurora_user known; if (!aurora_user_find(user, &known) && strcmp(user, "nexus")) return AURORA_AUTH_UNKNOWN_USER;   /* no files for names nobody has */
    folder("/var", 0755); folder("/var/lib", 0755); folder(TALLY_DIR, 0700);
    char path[96]; snprintf(path, sizeof(path), TALLY_DIR "/%s", user);
    tally_fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600); if (tally_fd < 0) return AURORA_AUTH_UNAVAILABLE;
    struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET}; bool held = false;
    for (int i = 0; i < 100 && !(held = !fcntl(tally_fd, F_SETLK, &l)); i++) usleep(100000);
    if (!held) return AURORA_AUTH_THROTTLED;
    char text[64] = ""; ssize_t n = pread(tally_fd, text, sizeof(text) - 1, 0); text[n > 0 ? n : 0] = 0;
    if (sscanf(text, "%u %ld", &tally_count, &tally_last) != 2) tally_count = 0, tally_last = 0;
    long now = (long)time(NULL); if (now - tally_last > 900 || now < tally_last) tally_count = 0;
    if (tally_count >= 5 && now - tally_last < 60) return AURORA_AUTH_THROTTLED;
    if (!tally_write(tally_count < 1000000 ? tally_count + 1 : tally_count, now)) return AURORA_AUTH_UNAVAILABLE;   /* cannot be counted: not checked */
    tally_counted = true; return AURORA_AUTH_OK;
}
static int tally_end(int result) {
    if (!tally_counted || result == AURORA_AUTH_WRONG) return result;
    bool right = result == AURORA_AUTH_OK;   /* (else no password was compared: the record is as before) */
    return tally_write(right ? 0 : tally_count, tally_last) ? result : AURORA_AUTH_UNAVAILABLE;
}
static int checked_verify(const char* user, const char* password) {
    int r = tally_begin(user); return r != AURORA_AUTH_OK ? r : tally_end(aurora_auth_verify(user, password));
}
static int check_caller_password(const struct aurora_user* u, const char* password) {
    int r = checked_verify(u->name, password);
    return r == AURORA_AUTH_NO_PASSWORD ? AURORA_AUTH_OK : r;   /* an account without a password has nothing to prove */
}
/* verify for somebody who is neither root nor the account: right or wrong, no word about the state of the account. The try
 * is counted and takes as long as one at an account that has a password. */
static int strangers_verify(const char* user, const char* password) {
    int r = tally_begin(user); if (r != AURORA_AUTH_OK) return r;
    r = aurora_auth_verify(user, password);
    if (r == AURORA_AUTH_LOCKED || (r == AURORA_AUTH_NO_PASSWORD && password[0])) { char hash[512]; aurora_make_hash(password, hash, sizeof(hash)); r = AURORA_AUTH_WRONG; }
    return tally_end(r);
}

/* ---- /etc files ---- */
static int lock_fd = -1;
static bool lock_accounts(void) {
    lock_fd = open("/etc/.pwd.lock", O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0) return false;
    struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    for (int i = 0; i < 50; i++) { if (!fcntl(lock_fd, F_SETLK, &l)) return true; usleep(100000); }
    return false;
}
static char* slurp(const char* path) {   /* whole file ("" when missing), NULL on error */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT ? strdup("") : NULL;
    struct stat st; if (fstat(fd, &st) || st.st_size > (1 << 22)) { close(fd); return NULL; }
    char* data = calloc(1, (size_t)st.st_size + 2); ssize_t n = data ? read(fd, data, (size_t)st.st_size) : -1; close(fd);
    if (n != st.st_size) { free(data); return NULL; }
    if (n && data[n - 1] != '\n') data[n] = '\n';
    return data;
}
static bool replace(const char* path, const char* text, mode_t mode, gid_t gid) {
    char temp[64]; snprintf(temp, sizeof(temp), "%s+", path);
    if (unlink(temp) && errno != ENOENT) return false;   /* one that was left over keeps its group and its open readers */
    int fd = open(temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600); if (fd < 0) return false;
    size_t length = strlen(text), done = 0; bool ok = true;
    while (ok && done < length) { ssize_t n = write(fd, text + done, length - done); if (n > 0) done += (size_t)n; else ok = n < 0 && errno == EINTR; }
    ok = ok && !fchown(fd, 0, gid) && !fchmod(fd, mode) && !fsync(fd);   /* the group first: until then only root can open it */
    if (close(fd)) ok = false;
    if (!ok || rename(temp, path)) { unlink(temp); return false; }
    return true;
}
/* Whether a line of text (an /etc file) starts with "name:" */
static bool has_line(const char* text, const char* name) {
    size_t n = strlen(name);
    for (const char* line = text; line && *line; line = strchr(line, '\n'), line = line ? line + 1 : NULL) if (!strncmp(line, name, n) && line[n] == ':') return true;
    return false;
}
/* The number of a new account and of its own group: above every number that a login account, a group or the owner of a
 * folder in /home has, and above the highest one ever given (LAST_UID): what a deleted account left behind - its folder,
 * files elsewhere, on drives that are not here now - must not go to the next one. 0: none left. */
#define LAST_UID TALLY_DIR "/.last-uid"   /* (no account has such a name) */
static unsigned above(unsigned next, unsigned used) { return used >= next && used < 60000 ? used + 1 : next; }
static unsigned above_all(unsigned next, const char* text) {   /* the third field of every line of passwd or group */
    for (const char* line = text; line && *line; line = strchr(line, '\n'), line = line ? line + 1 : NULL) {
        const char* p = line; for (int i = 0; i < 2 && p; i++) { p += strcspn(p, ":\n"); p = *p == ':' ? p + 1 : NULL; }
        if (p) next = above(next, (unsigned)strtoul(p, NULL, 10));
    }
    return next;
}
static unsigned next_uid(const char* passwd, const char* groups) {
    unsigned next = above_all(above_all(1001, passwd), groups);
    DIR* d = opendir("/home"); struct dirent* e;
    while (d && (e = readdir(d))) { struct stat st; if (e->d_name[0] != '.' && !fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) next = above(next, st.st_uid); }
    if (d) closedir(d);
    char* last = slurp(LAST_UID); if (!last) return 0;
    next = above(next, (unsigned)strtoul(last, NULL, 10)); free(last);
    return next < 60000 ? next : 0;
}
static bool remember_uid(unsigned uid) {   /* before an account gets the number, and before one that has it goes */
    folder("/var", 0755); folder("/var/lib", 0755); folder(TALLY_DIR, 0700);
    char* last = slurp(LAST_UID); if (!last) return false;
    bool known = strtoul(last, NULL, 10) >= uid; free(last); if (known || uid >= 60000) return true;
    char text[16]; snprintf(text, sizeof(text), "%u\n", uid); return replace(LAST_UID, text, 0600, 0);
}
/* The lines of text whose first field is not name, plus extra (when given). */
static char* without(const char* text, const char* name, const char* extra) {
    size_t size = strlen(text) + (extra ? strlen(extra) : 0) + 2; char* out = malloc(size); if (!out) return NULL; out[0] = 0;
    for (const char* line = text; *line;) {
        const char* end = strchr(line, '\n'); size_t length = end ? (size_t)(end - line) + 1 : strlen(line);
        size_t key = strcspn(line, ":\n");
        if (!(key == strlen(name) && !strncmp(line, name, key))) strncat(out, line, length);
        line += length;
    }
    if (extra) strcat(out, extra);
    return out;
}
/* The numbers up to 59999 are used up: the lowest one, as useradd takes it, that no account, no group and no owner of a
 * folder in /home has; 0: none, or that cannot be told. */
static unsigned spare_uid(const char* passwd) {
    static bool used[60000]; char* groups = slurp("/etc/group"); if (!groups) return 0;
    const char* const files[] = {passwd, groups};
    for (int i = 0; i < 2; i++) for (const char* line = files[i]; line && *line; line = strchr(line, '\n'), line = line ? line + 1 : NULL) {
        const char* p = line; for (int field = 0; field < 2 && p; field++) { p += strcspn(p, ":\n"); p = *p == ':' ? p + 1 : NULL; }
        unsigned long id = p ? strtoul(p, NULL, 10) : 0; if (id < sizeof(used) / sizeof(*used)) used[id] = true;
    }
    free(groups); DIR* d = opendir("/home"); if (!d && errno != ENOENT) return 0;
    for (struct dirent* e; d && (e = readdir(d));) { struct stat st; if (e->d_name[0] != '.' && !fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) && st.st_uid < sizeof(used) / sizeof(*used)) used[st.st_uid] = true; }
    if (d) closedir(d);
    for (unsigned uid = 1001; uid < sizeof(used) / sizeof(*used); uid++) if (!used[uid]) return uid;
    return 0;
}
static gid_t shadow_gid(void) { struct stat st; return stat("/etc/shadow", &st) ? 0 : st.st_gid; }
static bool set_shadow(const char* name, const char* hash) {
    char* old = slurp("/etc/shadow"); if (!old) return false;
    char line[700]; snprintf(line, sizeof(line), "%s:%s:%ld:0:99999:7:::\n", name, hash ? hash : "!", (long)(time(NULL) / 86400));
    char* next = hash ? without(old, name, line) : without(old, name, NULL);
    bool ok = next && replace("/etc/shadow", next, 0640, shadow_gid());
    if (next) memset(next, 0, strlen(next));
    memset(old, 0, strlen(old)); free(old); free(next); return ok;
}
/* group: set membership of user in group (creating the group with gid when missing) */
static bool set_member(const char* group, gid_t gid_if_new, const char* user, bool member) {
    char* old = slurp("/etc/group"); if (!old) return false;
    size_t size = strlen(old) + 256; char* out = malloc(size); if (!out) { free(old); return false; } out[0] = 0; bool seen = false;
    for (char* save = NULL, *line = strtok_r(old, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        size_t key = strcspn(line, ":");
        if (key != strlen(group) || strncmp(line, group, key)) { strcat(out, line); strcat(out, "\n"); continue; }
        seen = true;
        char* members = line; for (int i = 0; i < 3 && members; i++) { members = strchr(members, ':'); if (members) members++; }
        size_t prefix = members ? (size_t)(members - line) : strlen(line);
        strncat(out, line, prefix); if (!members) strcat(out, ":");
        bool first = true;
        for (char* s2 = NULL, *m = members ? strtok_r(members, ",", &s2) : NULL; m; m = strtok_r(NULL, ",", &s2)) if (strcmp(m, user)) { if (!first) strcat(out, ","); strcat(out, m); first = false; }
        if (member) { if (!first) strcat(out, ","); strcat(out, user); }
        strcat(out, "\n");
    }
    if (!seen && member) { char add[128]; snprintf(add, sizeof(add), "%s:x:%u:%s\n", group, (unsigned)gid_if_new, user); strcat(out, add); }
    bool ok = replace("/etc/group", out, 0644, 0); free(old); free(out); return ok;
}
static bool remove_from_all_groups(const char* user, const char* own_group) {
    char* old = slurp("/etc/group"); if (!old) return false;
    bool ok = true;
    for (char* save = NULL, *line = strtok_r(old, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        bool named = strstr(line, user) != NULL; line[strcspn(line, ":")] = 0; if (named && strcmp(line, own_group)) ok &= set_member(line, 0, user, false);
    }
    free(old);
    char* text = slurp("/etc/group"); char* next = text ? without(text, own_group, NULL) : NULL;
    ok = ok && next && replace("/etc/group", next, 0644, 0); free(text); free(next); return ok;
}

/* ---- commands ---- */
static int writable(void) { return geteuid() == 0 && !faccessat(AT_FDCWD, "/etc/passwd", W_OK, AT_EACCESS) ? 1 : 0; }   /* effective IDs: access() would ask for the caller */
static int cmd_verify(const char* name) {
    if (read_lines(1)) return fail(AURORA_AUTH_INVALID);
    struct aurora_user u; bool own = caller_uid == 0 || (aurora_user_find(name, &u) && u.uid == caller_uid);
    int r = own ? checked_verify(name, input[0]) : strangers_verify(name, input[0]); return fail(r);
}
static int cmd_passwd(const char* name) {
    struct aurora_user me, target; if (read_lines(2) || !caller(&me) || !aurora_user_find(name, &target) || !input[1][0]) return fail(AURORA_AUTH_INVALID);
    bool self = me.uid == target.uid;
    if (!self && !me.admin) return fail(AURORA_AUTH_DENIED);
    int r = self && target.password == AURORA_PW_NONE ? AURORA_AUTH_OK : check_caller_password(&me, input[0]);
    if (r != AURORA_AUTH_OK) return fail(r);
    if (!writable()) return fail(AURORA_AUTH_READONLY);
    char hash[512]; if (!aurora_make_hash(input[1], hash, sizeof(hash))) return fail(AURORA_AUTH_UNAVAILABLE);
    if (!lock_accounts() || !set_shadow(target.name, hash)) { memset(hash, 0, sizeof(hash)); return fail(AURORA_AUTH_UNAVAILABLE); }
    memset(hash, 0, sizeof(hash)); wipe(); snprintf(message, sizeof(message), "password changed for %s\n", target.name); return AURORA_AUTH_OK;
}
static bool yes_no(const char* value) { return (value[0] == '0' || value[0] == '1') && !value[1]; }
static int cmd_useradd(const char* name, const char* full, const char* admin) {
    struct aurora_user me; if (read_lines(2) || !caller(&me) || !valid_name(name) || !valid_text(full) || !yes_no(admin) || !input[1][0]) return fail(AURORA_AUTH_INVALID);
    if (!me.admin) return fail(AURORA_AUTH_DENIED);
    int r = check_caller_password(&me, input[0]); if (r != AURORA_AUTH_OK) return fail(r);
    if (!writable()) return fail(AURORA_AUTH_READONLY);
    if (!lock_accounts()) return fail(AURORA_AUTH_UNAVAILABLE);
    /* no name that a user, a system account or a group has: the account's own group of that name would be the group (sudo, wheel, docker) */
    char* passwd = slurp("/etc/passwd"); char* groups = slurp("/etc/group"); unsigned uid = passwd && groups ? next_uid(passwd, groups) : 0;
    bool taken = !passwd || !groups || has_line(passwd, name) || has_line(groups, name) || !strcmp(name, "sudo") || !strcmp(name, "wheel"); free(groups);
    if (!taken && !uid) uid = spare_uid(passwd);
    if (taken || !uid) { free(passwd); return fail(AURORA_AUTH_INVALID); }
    /* What an earlier account of this name left is not the new one's: the folder steps aside as /home/NAME.NUMBER. */
    char home[160], aside[180] = ""; struct stat old; snprintf(home, sizeof(home), "/home/%s", name);
    if (!lstat(home, &old) && old.st_uid >= 1000 && old.st_uid != uid) snprintf(aside, sizeof(aside), "%s.%u", home, (unsigned)old.st_uid);
    if (!remember_uid(uid) || (aside[0] && rename(home, aside))) { free(passwd); return fail(AURORA_AUTH_UNAVAILABLE); }
    char hash[512]; if (!aurora_make_hash(input[1], hash, sizeof(hash))) { free(passwd); return fail(AURORA_AUTH_UNAVAILABLE); }
    char line[512]; snprintf(line, sizeof(line), "%s:x:%u:%u:%s:/home/%s:/bin/bash\n", name, uid, uid, full, name);
    char* next = without(passwd, name, line);
    bool ok = next && set_shadow(name, hash) && replace("/etc/passwd", next, 0644, 0) && set_member(name, uid, name, false);   /* (the password first: an account without a line in shadow has none) */
    if (ok) {   /* the private group needs a line even with no members */
        char* group = slurp("/etc/group"); char add[128]; snprintf(add, sizeof(add), "%s:x:%u:\n", name, uid);
        char* g2 = group ? without(group, name, add) : NULL; ok = g2 && replace("/etc/group", g2, 0644, 0); free(group); free(g2);
    }
    if (ok && admin[0] == '1') ok = set_member("sudo", 27, name, true);
    if (ok && (mkdir(home, 0700) && errno != EEXIST)) ok = false;
    if (ok && chown(home, uid, uid) && geteuid() == 0) ok = false;
    free(passwd); free(next); memset(hash, 0, sizeof(hash)); wipe();
    if (!ok) return AURORA_AUTH_UNAVAILABLE;
    snprintf(message, sizeof(message), "created %s uid=%u\n", name, uid); return AURORA_AUTH_OK;
}
static int cmd_userdel(const char* name) {
    struct aurora_user me, target; if (read_lines(1) || !caller(&me) || !aurora_user_find(name, &target)) return fail(AURORA_AUTH_INVALID);
    if (!me.admin || me.uid == target.uid || target.uid == 0) return fail(AURORA_AUTH_DENIED);
    int r = check_caller_password(&me, input[0]); if (r != AURORA_AUTH_OK) return fail(r);
    if (!writable()) return fail(AURORA_AUTH_READONLY);
    if (!lock_accounts()) return fail(AURORA_AUTH_UNAVAILABLE);
    char* passwd = slurp("/etc/passwd"); char* next = passwd ? without(passwd, name, NULL) : NULL;
    bool ok = next && remember_uid(target.uid) && replace("/etc/passwd", next, 0644, 0) && set_shadow(name, NULL) && remove_from_all_groups(name, name);
    free(passwd); free(next); wipe();
    if (!ok) return AURORA_AUTH_UNAVAILABLE;
    snprintf(message, sizeof(message), "deleted %s (home kept)\n", name); return AURORA_AUTH_OK;
}
static int cmd_admin(const char* name, const char* value) {
    struct aurora_user me, target; if (read_lines(1) || !caller(&me) || !yes_no(value) || !aurora_user_find(name, &target)) return fail(AURORA_AUTH_INVALID);
    bool on = value[0] == '1'; if (!me.admin || (me.uid == target.uid && !on)) return fail(AURORA_AUTH_DENIED);   /* no removing one's own rights */
    int r = check_caller_password(&me, input[0]); if (r != AURORA_AUTH_OK) return fail(r);
    if (!writable()) return fail(AURORA_AUTH_READONLY);
    if (on && target.password == AURORA_PW_NONE) return fail(AURORA_AUTH_NO_PASSWORD);   /* every program of such an account would be root without a question */
    if (!lock_accounts() || !set_member("sudo", 27, name, on)) return fail(AURORA_AUTH_UNAVAILABLE);
    wipe(); snprintf(message, sizeof(message), "%s %s an administrator\n", name, on ? "is now" : "is no longer"); return AURORA_AUTH_OK;
}
static int run(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "status")) {
        struct stat st; bool posix = !stat("/etc", &st) && st.st_uid == 0;   /* FAT roots report every file as the session user's */
        printf("posix=%d writable=%d euid=%u\n", posix, writable(), (unsigned)geteuid()); return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "verify")) return cmd_verify(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "passwd")) return cmd_passwd(argv[2]);
    if (argc == 5 && !strcmp(argv[1], "useradd")) return cmd_useradd(argv[2], argv[3], argv[4]);
    if (argc == 3 && !strcmp(argv[1], "userdel")) return cmd_userdel(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "admin")) return cmd_admin(argv[2], argv[3]);
    fprintf(stderr, "usage: nexus-auth status | verify USER | passwd USER | useradd USER FULLNAME 0|1 | userdel USER | admin USER 0|1\n");
    return AURORA_AUTH_INVALID;
}
int main(int argc, char** argv) {
    caller_uid = getuid(); privileged_start(); aurora_auth_in_helper = true;
    if (caller_uid != 0 && geteuid() == 0 && (setgroups(0, NULL) || setresgid(0, 0, 0) || setresuid(0, 0, 0))) return AURORA_AUTH_UNAVAILABLE;
    int code = run(argc, argv);
    if (tally_fd >= 0) close(tally_fd);
    if (lock_fd >= 0) close(lock_fd);
    if (message[0]) {   /* with no lock held: the caller decides when (and whether) its pipe takes the line; five seconds are enough */
        sigset_t rest; sigfillset(&rest); sigdelset(&rest, SIGALRM); sigprocmask(SIG_SETMASK, &rest, NULL); alarm(5);
        if (write(1, message, strlen(message)) < 0) {}   /* (the exit status is the answer) */
    }
    return code;
}
