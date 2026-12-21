/* ext4 extended attributes and POSIX ACLs (ext4.c, vfs.c do_xattr): what Android's installd and vold (user.*,
 * system.posix_acl_default) and Linux's getfattr/setfacl rely on. Included by posixfs_user.c: xattr_user() runs as
 * the unprivileged user, xattr_root() as root, xattr_persist_write/verify across a reboot (the host checks the
 * on-disk form: tests/test_x64_ext4.py verify_writes and ext4lib's Checker). */
#include <sys/xattr.h>
#define ACL_NONE 0xFFFFFFFFu
static size_t acl_make(char* out, const unsigned (*entries)[3], unsigned count) {   /* xattr form: version 2, tag/perm/id */
    uint32_t version = 2; memcpy(out, &version, 4);
    for (unsigned i = 0; i < count; i++) {
        uint16_t tag = (uint16_t)entries[i][0], perm = (uint16_t)entries[i][1]; uint32_t id = entries[i][2];
        memcpy(out + 4 + 8 * i, &tag, 2); memcpy(out + 6 + 8 * i, &perm, 2); memcpy(out + 8 + 8 * i, &id, 4);
    }
    return 4 + 8 * count;
}
static int listed(const char* path, const char* name) {
    char list[4096]; ssize_t n = listxattr(path, list, sizeof(list)); if (n < 0) return -1;
    for (ssize_t at = 0; at < n; at += (ssize_t)strlen(list + at) + 1) if (!strcmp(list + at, name)) return 1;
    return 0;
}
static const unsigned acl_minimal[3][3] = {{1, 6, ACL_NONE}, {4, 4, ACL_NONE}, {0x20, 0, ACL_NONE}};
static void xattr_user(void) {
    const char* f = "/tmp/posix64/xattr"; static char value[4000], got[4000];
    put(f, "x", 0644);
    /* user.*: create/replace flags, size probes, listing */
    CHECK(getxattr(f, "user.a", got, sizeof(got)) == -1 && errno == ENODATA && listxattr(f, NULL, 0) == 0);
    CHECK(setxattr(f, "user.a", "one", 3, XATTR_CREATE) == 0);
    CHECK(setxattr(f, "user.a", "two", 3, XATTR_CREATE) == -1 && errno == EEXIST);
    CHECK(setxattr(f, "user.b", "two", 3, XATTR_REPLACE) == -1 && errno == ENODATA);
    CHECK(setxattr(f, "user.a", "three", 5, XATTR_REPLACE) == 0);
    CHECK(getxattr(f, "user.a", NULL, 0) == 5 && getxattr(f, "user.a", got, 4) == -1 && errno == ERANGE);
    CHECK(getxattr(f, "user.a", got, sizeof(got)) == 5 && !memcmp(got, "three", 5));
    CHECK(setxattr(f, "user.empty", "", 0, 0) == 0 && getxattr(f, "user.empty", got, sizeof(got)) == 0);
    /* installd (migrateAppData) marks an app's default data directory with an empty user.default (value NULL), then
     * moves it between /data/data and /data/user_de/0: the mark must stay with the directory */
    CHECK(mkdir("/tmp/posix64/xd", 0700) == 0 && mkdir("/tmp/posix64/xd2", 0700) == 0 && mkdir("/tmp/posix64/xd/app", 0700) == 0);
    CHECK(setxattr("/tmp/posix64/xd/app", "user.default", NULL, 0, 0) == 0 && getxattr("/tmp/posix64/xd/app", "user.default", NULL, 0) == 0);
    CHECK(rename("/tmp/posix64/xd/app", "/tmp/posix64/xd2/app") == 0 && getxattr("/tmp/posix64/xd2/app", "user.default", NULL, 0) == 0);
    CHECK(rmdir("/tmp/posix64/xd2/app") == 0 && rmdir("/tmp/posix64/xd2") == 0 && rmdir("/tmp/posix64/xd") == 0);
    CHECK(listed(f, "user.a") == 1 && listed(f, "user.empty") == 1);
    CHECK(listxattr(f, NULL, 0) == (ssize_t)(sizeof("user.a") + sizeof("user.empty")) && listxattr(f, got, 3) == -1 && errno == ERANGE);
    /* a 255-byte name, a 3000-byte value (the external block), many attributes, the limits */
    char name[256]; memset(name, 'n', 255); memcpy(name, "user.", 5); name[255] = 0;
    CHECK(setxattr(f, name, "long", 4, 0) == 0 && getxattr(f, name, got, sizeof(got)) == 4 && !memcmp(got, "long", 4));
    for (unsigned i = 0; i < sizeof(value); i++) value[i] = (char)(i * 7 + 3);
    CHECK(setxattr(f, "user.big", value, 3000, 0) == 0 && getxattr(f, "user.big", got, sizeof(got)) == 3000 && !memcmp(got, value, 3000));
    char key[32];
    for (int i = 0; i < 20; i++) { snprintf(key, sizeof(key), "user.k%02d", i); CHECK(setxattr(f, key, key, strlen(key), 0) == 0); }
    for (int i = 0; i < 20; i++) { snprintf(key, sizeof(key), "user.k%02d", i); CHECK(getxattr(f, key, got, sizeof(got)) == (ssize_t)strlen(key) && !memcmp(got, key, strlen(key))); }
    CHECK(setxattr(f, "user.huge", value, 3900, 0) == -1 && errno == ENOSPC);
    CHECK(setxattr(f, "user.huge", value, 70000, 0) == -1 && errno == E2BIG);
    CHECK(getxattr(f, "user.big", got, sizeof(got)) == 3000 && !memcmp(got, value, 3000));   /* a failed set changes nothing */
    /* removal (the block goes when the rest fit inside the inode again) */
    CHECK(removexattr(f, "user.big") == 0 && removexattr(f, "user.big") == -1 && errno == ENODATA && removexattr(f, name) == 0);
    for (int i = 0; i < 20; i++) { snprintf(key, sizeof(key), "user.k%02d", i); CHECK(removexattr(f, key) == 0); }
    CHECK(getxattr(f, "user.a", got, sizeof(got)) == 5 && !memcmp(got, "three", 5) && listed(f, "user.k00") == 0);
    /* namespaces: trusted.* needs CAP_SYS_ADMIN, security.* changes too, unknown prefixes are EOPNOTSUPP */
    CHECK(setxattr(f, "trusted.t", "t", 1, 0) == -1 && errno == EPERM && getxattr(f, "trusted.t", got, sizeof(got)) == -1 && errno == ENODATA);
    CHECK(setxattr(f, "security.s", "s", 1, 0) == -1 && errno == EPERM);
    CHECK(setxattr(f, "bogus.x", "x", 1, 0) == -1 && errno == EOPNOTSUPP);
    /* user.* follows the file's mode, and exists only on regular files and directories */
    CHECK(setxattr("/etc/native64.dat", "user.x", "x", 1, 0) == -1 && errno == EACCES);
    CHECK(symlink("xattr", "/tmp/posix64/xlink") == 0 && lsetxattr("/tmp/posix64/xlink", "user.x", "x", 1, 0) == -1 && errno == EPERM);
    CHECK(setxattr("/tmp/posix64/xlink", "user.via", "v", 1, 0) == 0 && getxattr(f, "user.via", got, sizeof(got)) == 1);
    CHECK(mkfifo("/tmp/posix64/xfifo", 0644) == 0 && setxattr("/tmp/posix64/xfifo", "user.x", "x", 1, 0) == -1 && errno == EPERM);
    CHECK(getxattr("/tmp/posix64/xfifo", "user.x", got, sizeof(got)) == -1 && errno == ENODATA);
    /* POSIX ACLs: an ACL that only restates the mode changes the mode and is not stored */
    char acl[256], back[256]; size_t n = acl_make(acl, acl_minimal, 3);
    CHECK(setxattr(f, "system.posix_acl_access", acl, n, 0) == 0 && (info(f).st_mode & 07777) == 0640);
    CHECK(getxattr(f, "system.posix_acl_access", back, sizeof(back)) == -1 && errno == ENODATA);
    static const unsigned extended[5][3] = {{1, 7, ACL_NONE}, {2, 4, 1234}, {4, 5, ACL_NONE}, {0x10, 1, ACL_NONE}, {0x20, 4, ACL_NONE}};
    n = acl_make(acl, extended, 5);
    CHECK(setxattr(f, "system.posix_acl_access", acl, n, 0) == 0 && (info(f).st_mode & 07777) == 0714);   /* group bits: the mask */
    CHECK(getxattr(f, "system.posix_acl_access", NULL, 0) == (ssize_t)n && getxattr(f, "system.posix_acl_access", back, n - 1) == -1 && errno == ERANGE);
    CHECK(getxattr(f, "system.posix_acl_access", back, sizeof(back)) == (ssize_t)n && !memcmp(acl, back, n) && listed(f, "system.posix_acl_access") == 1);
    static const unsigned chmodded[5][3] = {{1, 7, ACL_NONE}, {2, 4, 1234}, {4, 5, ACL_NONE}, {0x10, 5, ACL_NONE}, {0x20, 0, ACL_NONE}};
    CHECK(chmod(f, 0750) == 0 && getxattr(f, "system.posix_acl_access", back, sizeof(back)) == (ssize_t)n);
    n = acl_make(acl, chmodded, 5); CHECK(!memcmp(acl, back, n));   /* chmod rewrites owner, mask and other */
    /* malformed ACLs, default ACLs on files, other owners */
    uint32_t old_version = 1; memcpy(acl, &old_version, 4);
    CHECK(setxattr(f, "system.posix_acl_access", acl, n, 0) == -1 && errno == EINVAL);
    CHECK(setxattr(f, "system.posix_acl_access", acl, 7, 0) == -1 && errno == EINVAL);
    static const unsigned no_other[2][3] = {{1, 6, ACL_NONE}, {4, 4, ACL_NONE}}, no_mask[4][3] = {{1, 6, ACL_NONE}, {2, 4, 5}, {4, 4, ACL_NONE}, {0x20, 0, ACL_NONE}};
    n = acl_make(acl, no_other, 2); CHECK(setxattr(f, "system.posix_acl_access", acl, n, 0) == -1 && errno == EINVAL);
    n = acl_make(acl, no_mask, 4); CHECK(setxattr(f, "system.posix_acl_access", acl, n, 0) == -1 && errno == EINVAL);
    n = acl_make(acl, acl_minimal, 3);
    CHECK(setxattr(f, "system.posix_acl_default", acl, n, 0) == -1 && errno == EACCES);
    CHECK(setxattr("/etc/native64.dat", "system.posix_acl_access", acl, n, 0) == -1 && errno == EPERM);
    CHECK(setxattr("/tmp/posix64/xlink", "system.posix_acl_access", acl, n, XATTR_CREATE) == 0 && (info(f).st_mode & 07777) == 0640);
    CHECK(getxattr(f, "system.posix_acl_access", back, sizeof(back)) == -1 && errno == ENODATA);   /* minimal again: removed */
    CHECK(mkdir("/tmp/posix64/xdir", 0755) == 0 && setxattr("/tmp/posix64/xdir", "system.posix_acl_default", acl, n, 0) == 0);
    CHECK(getxattr("/tmp/posix64/xdir", "system.posix_acl_default", back, sizeof(back)) == (ssize_t)n && !memcmp(acl, back, n));
    CHECK((info("/tmp/posix64/xdir").st_mode & 07777) == 0755 && listed("/tmp/posix64/xdir", "system.posix_acl_default") == 1);
    CHECK(removexattr("/tmp/posix64/xdir", "system.posix_acl_default") == 0 && removexattr("/tmp/posix64/xdir", "system.posix_acl_default") == 0);
    CHECK(getxattr("/tmp/posix64/xdir", "system.posix_acl_default", back, sizeof(back)) == -1 && errno == ENODATA);
    puts("[64] XATTR USER PASSED: user.* create/replace/size/list/remove, 255-byte names, block values, limits, namespace and type rules, POSIX ACL mode sync, chmod, validation, default ACLs");
}
static void xattr_root(void) {
    const char* f = "/tmp/posix64/xattr"; char got[64], acl[64]; size_t n = acl_make(acl, acl_minimal, 3);
    CHECK(info(f).st_uid == 1000);
    CHECK(setxattr(f, "trusted.t", "root", 4, 0) == 0 && getxattr(f, "trusted.t", got, sizeof(got)) == 4 && !memcmp(got, "root", 4) && listed(f, "trusted.t") == 1);
    CHECK(setxattr(f, "security.s", "sec", 3, 0) == 0 && getxattr(f, "security.s", got, sizeof(got)) == 3);
    CHECK(setxattr(f, "user.root", "r", 1, 0) == 0);   /* DAC override */
    CHECK(chmod(f, 0600) == 0 && setxattr(f, "system.posix_acl_access", acl, n, 0) == 0 && (info(f).st_mode & 07777) == 0640);   /* CAP_FOWNER */
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) {
        CHECK(setgroups(0, NULL) == 0 && setresgid(1000, 1000, 1000) == 0 && setresuid(1000, 1000, 1000) == 0);
        CHECK(listed(f, "trusted.t") == 0 && listed(f, "user.root") == 1 && listed(f, "security.s") == 1);
        CHECK(getxattr(f, "trusted.t", got, sizeof(got)) == -1 && errno == ENODATA && getxattr(f, "security.s", got, sizeof(got)) == 3);
        CHECK(removexattr(f, "security.s") == -1 && errno == EPERM && removexattr(f, "user.root") == 0);
        _exit(0);
    }
    int status; CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(removexattr(f, "trusted.t") == 0 && removexattr(f, "security.s") == 0 && listed(f, "trusted.t") == 0);
    puts("[64] XATTR ROOT PASSED: trusted.* and security.* for CAP_SYS_ADMIN only (trusted.* hidden from others), DAC override, CAP_FOWNER ACLs");
}
static const unsigned persist_acl[5][3] = {{1, 6, ACL_NONE}, {2, 4, 1234}, {4, 4, ACL_NONE}, {0x10, 4, ACL_NONE}, {0x20, 0, ACL_NONE}};
static const unsigned persist_default[3][3] = {{1, 7, ACL_NONE}, {4, 5, ACL_NONE}, {0x20, 0, ACL_NONE}};
static void xattr_persist_write(void) {   /* in-inode and block values, an access ACL, a directory's default ACL */
    char big[1500], acl[64]; for (unsigned i = 0; i < sizeof(big); i++) big[i] = (char)(i * 13 + 1);
    CHECK(setxattr("/home/nexus/posix-persist/data", "user.small", "in-inode", 8, 0) == 0);
    CHECK(setxattr("/home/nexus/posix-persist/data", "user.big", big, sizeof(big), 0) == 0);
    size_t n = acl_make(acl, persist_acl, 5);
    CHECK(setxattr("/home/nexus/posix-persist/data", "system.posix_acl_access", acl, n, 0) == 0);
    n = acl_make(acl, persist_default, 3);
    CHECK(setxattr("/home/nexus/posix-persist", "system.posix_acl_default", acl, n, 0) == 0);
}
static void xattr_persist_verify(void) {
    char big[1500], got[2048], acl[64]; for (unsigned i = 0; i < sizeof(big); i++) big[i] = (char)(i * 13 + 1);
    CHECK(getxattr("/home/nexus/posix-persist/hard", "user.small", got, sizeof(got)) == 8 && !memcmp(got, "in-inode", 8));
    CHECK(getxattr("/home/nexus/posix-persist/data", "user.big", got, sizeof(got)) == (ssize_t)sizeof(big) && !memcmp(got, big, sizeof(big)));
    size_t n = acl_make(acl, persist_acl, 5);
    CHECK(getxattr("/home/nexus/posix-persist/data", "system.posix_acl_access", got, sizeof(got)) == (ssize_t)n && !memcmp(got, acl, n));
    n = acl_make(acl, persist_default, 3);
    CHECK(getxattr("/home/nexus/posix-persist", "system.posix_acl_default", got, sizeof(got)) == (ssize_t)n && !memcmp(got, acl, n));
    puts("[64] XATTR PERSISTED PASSED: in-inode and block attributes, an access ACL and a default ACL survived reboot");
}
