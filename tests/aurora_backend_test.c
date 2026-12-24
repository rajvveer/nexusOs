/* What Files, Notes and the isolated Terminal do below their windows, in the native guest: saving a text file with every
 * failure injected (the old text must survive), file operations, archives and private namespaces.
 * Run by tests/test_aurora_archive.py and, on the installed desktop, by tests/test_aurora_desktop.py. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
static int fail_write, fail_sync, fail_rename, failed_writes, failed_syncs, failed_renames;
static ssize_t test_write(int fd, const void* data, size_t size) { if (fail_write) { failed_writes++; errno = ENOSPC; return -1; } return write(fd, data, size); }
static int test_fsync(int fd) { if (fail_sync) { failed_syncs++; errno = EIO; return -1; } return fsync(fd); }
static int test_rename(const char* from, const char* to) { if (fail_rename) { failed_renames++; errno = EIO; return -1; } return rename(from, to); }
#define write test_write
#define fsync test_fsync
#define rename test_rename
#include "../arch/x86_64/aurora_textfile.h"
#undef write
#undef fsync
#undef rename
#include "../arch/x86_64/aurora_isolate.h"
#include "../arch/x86_64/aurora_file_ops.h"
#include "../arch/x86_64/aurora_file_types.h"
void aurora_child_disconnect(void) {}      /* there is no display connection here */
#include "aurora_files_test.h"
#include "aurora_archive_test.h"

static void namespace_test(void) {
    struct stat net, ipc, now; assert(!stat("/proc/self/ns/net", &net) && !stat("/proc/self/ns/ipc", &ipc));
    pid_t pid = fork(); assert(pid >= 0);
    if (!pid) {
        if (!getuid()) assert(!setgid(1000) && !setuid(1000));
        if (isolate_enter()) { perror("isolate_enter"); _exit(1); }
        assert(!stat("/proc/self/ns/net", &now) && net.st_ino != now.st_ino); assert(!stat("/proc/self/ns/ipc", &now) && ipc.st_ino != now.st_ino);
        assert(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
        struct __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0}; struct __user_cap_data_struct caps[2]; assert(!syscall(SYS_capget, &header, caps));
        for (int i = 0; i < 2; i++) assert(!caps[i].effective && !caps[i].permitted);
        _exit(0);
    }
    int status; assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(!stat("/proc/self/ns/net", &now) && net.st_ino == now.st_ino); assert(!stat("/proc/self/ns/ipc", &now) && ipc.st_ino == now.st_ino);
    puts("[64] AURORA NAMESPACE TEST PASSED");
}
static void expect_file(const char* path, const char* expected) {      /* and no temporary file is left beside it */
    struct text_file f; size_t n; char* text = text_file_load(&f, path, &n); assert(text && f.existed && n == strlen(expected) && !memcmp(text, expected, n)); free(text);
    char folder[PATH_MAX]; strcpy(folder, path); *strrchr(folder, '/') = 0; DIR* dir = opendir(folder); assert(dir); struct dirent* entry; while ((entry = readdir(dir))) assert(!strstr(entry->d_name, ".aurora-")); assert(!closedir(dir));
}
static void saving(const char* folder) {
    char path[PATH_MAX], other[PATH_MAX]; struct text_file f; size_t n; snprintf(path, sizeof(path), "%s/notes.txt", folder); snprintf(other, sizeof(other), "%s/link.txt", folder);
    char* text = text_file_load(&f, path, &n); assert(text && !n && !f.existed); free(text);
    static const char first[] = "original saved note\nsecond line\n"; assert(text_file_save(&f, first, strlen(first)) && f.existed); expect_file(path, first);
    fail_write = 1; assert(!text_file_save(&f, "replacement", 11) && errno == ENOSPC && failed_writes == 1); fail_write = 0; expect_file(path, first);
    fail_sync = 1; assert(!text_file_save(&f, "replacement", 11) && errno == EIO && failed_syncs == 1); fail_sync = 0; expect_file(path, first);
    fail_rename = 1; assert(!text_file_save(&f, "replacement", 11) && errno == EIO && failed_renames == 1); fail_rename = 0; expect_file(path, first);
    assert(text_file_save(&f, "replacement", 11)); expect_file(path, "replacement"); assert(text_file_save(&f, "short", 5)); expect_file(path, "short"); assert(text_file_save(&f, "", 0)); expect_file(path, "");
    int fd = open(path, O_WRONLY | O_TRUNC); assert(fd >= 0 && write(fd, "external", 8) == 8 && !close(fd)); assert(!text_file_save(&f, "must not overwrite", 18) && errno == EBUSY); expect_file(path, "external");
    if (!symlink("notes.txt", other)) {       /* saving through a link keeps the link */
        text = text_file_load(&f, other, &n); assert(text && n == 8); free(text); assert(text_file_save(&f, "through the link", 16)); struct stat st; assert(!lstat(other, &st) && S_ISLNK(st.st_mode)); expect_file(path, "through the link"); assert(!unlink(other));
    }
    fd = open(path, O_WRONLY | O_TRUNC); assert(fd >= 0 && write(fd, "a\0b", 3) == 3 && !close(fd)); assert(!text_file_load(&f, path, &n) && errno == EILSEQ); assert(!unlink(path)); assert(!text_file_load(&f, folder, &n) && errno == EINVAL);
}
int main(void) {
    char folder[] = "/tmp/nexus-aurora-test-XXXXXX"; assert(mkdtemp(folder));
    saving(folder); namespace_test(); file_tests(folder); archive_tests(folder); assert(!rmdir(folder));
    puts("[64] AURORA BACKEND TEST PASSED: save, reload, truncate, ENOSPC, sync, rename, external change, link, binary file"); return 0;
}
