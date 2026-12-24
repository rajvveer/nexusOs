/* Stability campaign program (stab3, wave 3): tests/test_x64_stab.py boots it as /sbin/init (or runs /bin/stab64 MODE).
 * The mode comes from argv[1] or /nexus/stab-mode (several, comma separated). Kernel triggers are the stab.probe
 * syscalls 0x6B10..0x6B19 (crashlog.c stab_probe; ENOSYS without the boot option). Output: "STAB PASS name" /
 * "STAB FAIL name: why" lines on the console, "STAB DONE" at the end.
 *   user        user crash report for a SIGSEGV (no core: RLIMIT_CORE 0) and an ELF core file + WCOREDUMP for SIGABRT;
 *               a core file is a new file, whatever had its name (a hard link, a symbolic link, a file of root), it has
 *               holes for pages nobody touched, and RLIMIT_CORE cuts it short
 *   oops        a kernel oops in a child (kguard kills it) -> oops-*.txt written by watchdogd
 *   softlockup  8 s in the kernel without a scheduler pass (boot option watchdog_thresh=3) -> softlockup-*.txt
 *   hung        25 s in uninterruptible sleep (hung_task_timeout_secs=5) -> hungtask-*.txt
 *   panic       a kernel panic (the next boot runs check-panic)
 *   check-panic the archived panic report and LATEST
 *   cycle       panic at the first boot, check-panic, crash-files and user at the next. crash-files (ext4): the directories,
 *               pstore.bin, LATEST and the reports are root's although the first boot left a directory of uid 1000 and a
 *               link in LATEST's place (what it names is not written), a report is its user's but root's for a program that
 *               is not dumpable, and a line break in a program's name does not get into the report
 *   bugreport   /bin/nexus-bugreport writes its archive
 *   lockdep slab uaf leak atomic doublefree   debug-kernel probes (the test reads the console reports)
 *   pstore-changed  rewrites pstore.bin's header, then panics: the panic path must refuse to write (moved/deleted file)
 *   segv        dies from SIGSEGV after 3 s (an Aurora application crash: tests/test_aurora_crash.py)
 * The archive directory is /var/log/nexus-crash when it exists, else /nexus/crash. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void pass(const char* name) { printf("STAB PASS %s\n", name); fflush(stdout); }
static void fail(const char* name, const char* why) { printf("STAB FAIL %s: %s\n", name, why); fflush(stdout); failures++; }
static long probe(long call, long a1, long a2) { return syscall(call, a1, a2); }
static const char* archive_dir(void) { struct stat st; return stat("/var/log/nexus-crash", &st) == 0 ? "/var/log/nexus-crash" : "/nexus/crash"; }
static char* slurp(const char* path, size_t* size) {
    int fd = open(path, O_RDONLY); if (fd < 0) return NULL;
    size_t cap = 1 << 16, n = 0; char* data = malloc(cap + 1);
    for (;;) {
        if (n == cap) { cap *= 2; data = realloc(data, cap + 1); }
        ssize_t r = read(fd, data + n, cap - n); if (r <= 0) break; n += (size_t)r;
    }
    close(fd); data[n] = 0; if (size) *size = n; return data;
}
/* Newest file in dir whose name starts with prefix (and contains needle when given); its path in out. */
static int find_file(const char* dir, const char* prefix, const char* needle, char* out, size_t cap) {
    DIR* d = opendir(dir); if (!d) return 0;
    struct dirent* e; int found = 0;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, prefix, strlen(prefix))) continue;
        char path[512]; snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (needle) { char* text = slurp(path, NULL); int hit = text && strstr(text, needle); free(text); if (!hit) continue; }
        snprintf(out, cap, "%s", path); found = 1;
    }
    closedir(d); return found;
}
static int wait_file(const char* dir, const char* prefix, const char* needle, int seconds, char* out, size_t cap) {
    for (int i = 0; i < seconds * 2; i++) { if (find_file(dir, prefix, needle, out, cap)) return 1; usleep(500000); }
    return 0;
}
static int child_status(pid_t pid) { int status = 0; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {} return status; }

static volatile uint64_t core_marker;
/* The dying child: files in /tmp have to be its own (a FAT root gives them all to one user), or there is no core file. */
static void core_child(rlim_t limit) {
    struct rlimit l = {limit, RLIM_INFINITY}; struct stat st;
    if (setrlimit(RLIMIT_CORE, &l) || chdir("/tmp") || stat("/tmp", &st)) _exit(3);
    if (st.st_uid && (setresgid(st.st_gid, st.st_gid, st.st_gid) || setresuid(st.st_uid, st.st_uid, st.st_uid) || prctl(PR_SET_DUMPABLE, 1))) _exit(4);
}
static int core_result(pid_t pid, const char* name, int* dumped, struct stat* st) {   /* reap; what core.<pid> is now */
    char core[64]; snprintf(core, sizeof(core), "/tmp/core.%d", pid); int status = child_status(pid);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) { char why[64]; snprintf(why, sizeof(why), "wait status %x", status); fail(name, why); return 0; }
    *dumped = WCOREDUMP(status) != 0; if (lstat(core, st)) memset(st, 0, sizeof(*st));
    return 1;
}
static void core_files(void) {
    static const char text[] = "keep these bytes\n"; struct stat st, victim; struct statfs fs; char core[64], back[64]; int dumped = 0;
    int ext4 = !statfs("/tmp", &fs) && fs.f_type == 0xEF53;
    for (int kind = 0; kind < 2; kind++) {   /* 0: another name of a file of ours (FAT: that file itself); 1: a symbolic link to it */
        const char* name = kind ? "core-symlink" : "core-existing";
        unlink("/tmp/keep"); int fd = open("/tmp/keep", O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0 || write(fd, text, sizeof(text)) != (ssize_t)sizeof(text) || (!stat("/tmp", &st) && st.st_uid != geteuid() && fchown(fd, st.st_uid, st.st_gid))) { fail(name, strerror(errno)); close(fd); continue; }
        pid_t pid = fork();
        if (!pid) {
            core_child(RLIM_INFINITY); snprintf(core, sizeof(core), "core.%d", (int)getpid());
            if (kind ? symlink("/tmp/keep", core) : link("/tmp/keep", core) && rename("/tmp/keep", core)) _exit(5);
            abort();
        }
        if (core_result(pid, name, &dumped, &st)) {
            memset(back, 0, sizeof(back));
            if (fstat(fd, &victim) || victim.st_size != (off_t)sizeof(text) || pread(fd, back, sizeof(back), 0) != (ssize_t)sizeof(text) || memcmp(back, text, sizeof(text)))
                fail(name, "the file that had the name was written");
            else if (!dumped || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size < 4096 || st.st_ino == victim.st_ino) fail(name, "no new core file");
            else pass(name);
        }
        snprintf(core, sizeof(core), "/tmp/core.%d", pid); unlink(core); unlink("/tmp/keep"); close(fd);
    }
    if (ext4) {   /* somebody else's file in a sticky directory has the name: it stays, and there is no core file */
        int p[2]; pid_t pid = pipe(p) ? -1 : fork();
        if (!pid) {
            struct rlimit all = {RLIM_INFINITY, RLIM_INFINITY}; char c;
            if (setrlimit(RLIMIT_CORE, &all) || chdir("/tmp") || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000) || prctl(PR_SET_DUMPABLE, 1) || read(p[0], &c, 1) != 1) _exit(3);
            abort();
        }
        snprintf(core, sizeof(core), "/tmp/core.%d", pid);
        int fd = open(core, O_RDWR | O_CREAT | O_EXCL, 0666); if (fd < 0 || fchmod(fd, 0666) || write(fd, text, sizeof(text)) < 0 || write(p[1], "x", 1) != 1) fail("core-foreign", strerror(errno));
        if (core_result(pid, "core-foreign", &dumped, &st)) {
            if (dumped || st.st_uid || st.st_size != (off_t)sizeof(text)) fail("core-foreign", "written into a file of another user"); else pass("core-foreign");
        }
        unlink(core); close(fd); close(p[0]); close(p[1]);
        /* 64 GiB of address space with two pages in it: quickly done, and next to nothing on the disk */
        struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a); pid = fork();
        if (!pid) {
            core_child(RLIM_INFINITY); size_t size = 64ULL << 30;
            char* m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (m == MAP_FAILED) _exit(5);
            m[4096] = 1; m[size / 2] = 1; abort();
        }
        if (core_result(pid, "core-sparse", &dumped, &st)) {
            clock_gettime(CLOCK_MONOTONIC, &b);
            printf("STAB core-sparse: %lld bytes, %lld on disk, %lld ms\n", (long long)st.st_size, (long long)st.st_blocks * 512, (long long)(b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000);
            if (!dumped || st.st_size < (64LL << 30) || st.st_blocks > (32 << 20) / 512) fail("core-sparse", "not sparse"); else pass("core-sparse");
        }
        snprintf(core, sizeof(core), "/tmp/core.%d", pid); unlink(core);
    }
    pid_t pid = fork();
    if (!pid) { core_child(65536); abort(); }
    if (core_result(pid, "core-limit", &dumped, &st)) {
        if (!dumped || !st.st_size || st.st_blocks * 512 > 65536 + 16384) fail("core-limit", "RLIMIT_CORE was not kept"); else pass("core-limit");
    }
    snprintf(core, sizeof(core), "/tmp/core.%d", pid); unlink(core);
}
static void mode_user(void) {
    char dir[256], path[512]; snprintf(dir, sizeof(dir), "%s/user", archive_dir());
    pid_t pid = fork();
    if (!pid) { struct rlimit no = {0, 0}; setrlimit(RLIMIT_CORE, &no); *(volatile int*)8 = 1; _exit(0); }
    int status = child_status(pid);
    char exe[256] = "", prefix[300]; ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1); exe[n > 0 ? n : 0] = 0;
    const char* leaf = strrchr(exe, '/') ? strrchr(exe, '/') + 1 : exe;   /* the report is named after the executable */
    snprintf(prefix, sizeof(prefix), "%s-%d-", leaf, pid);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV || WCOREDUMP(status)) fail("user-segv", "wrong wait status");
    else if (!wait_file(dir, prefix, "SIGSEGV", 5, path, sizeof(path))) fail("user-segv", "no crash report");
    else {
        char* text = slurp(path, NULL);
        if (!text || !strstr(text, "address=0x0000000000000008") || !strstr(text, "memory map:") || !strstr(text, exe) || !strstr(text, "rip: "))
            fail("user-segv", "report incomplete");
        else pass("user-segv");
        free(text);
    }
    mkdir("/tmp", 0777);
    pid = fork();
    if (!pid) {
        core_child(RLIM_INFINITY);
        core_marker = 0x5354414243524153ULL;   /* "SARCBATS" */
        abort();
    }
    status = child_status(pid);
    char core[64]; snprintf(core, sizeof(core), "/tmp/core.%d", pid);
    size_t size = 0; unsigned char* elf = (unsigned char*)slurp(core, &size);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) fail("user-core", "wrong signal");
    else if (!WCOREDUMP(status)) fail("user-core", "no WCOREDUMP in the wait status");
    else if (!elf || size < 64 || memcmp(elf, "\x7f" "ELF", 4) || elf[16] != 4 || elf[18] != 62) fail("user-core", "no ELF core file");
    else {
        uint64_t phoff; uint16_t phnum; memcpy(&phoff, elf + 32, 8); memcpy(&phnum, elf + 56, 2);
        int notes = 0, loads = 0, prstatus_pid = 0, marker = 0;
        for (unsigned i = 0; i < phnum && phoff + (i + 1) * 56 <= size; i++) {
            const unsigned char* ph = elf + phoff + i * 56; uint32_t type; uint64_t offset, filesz; memcpy(&type, ph, 4); memcpy(&offset, ph + 8, 8); memcpy(&filesz, ph + 32, 8);
            if (offset + filesz > size) continue;
            if (type == 4) {
                notes++;
                for (uint64_t at = offset; at + 12 <= offset + filesz;) {
                    uint32_t namesz, descsz, ntype; memcpy(&namesz, elf + at, 4); memcpy(&descsz, elf + at + 4, 4); memcpy(&ntype, elf + at + 8, 4);
                    uint64_t desc = at + 12 + ((namesz + 3) & ~3U);
                    if (ntype == 1 && descsz >= 48) { int32_t p; memcpy(&p, elf + desc + 32, 4); prstatus_pid = p; }
                    at = desc + ((descsz + 3) & ~3U);
                }
            }
            if (type == 1) { loads++; uint64_t m = 0x5354414243524153ULL; if (memmem(elf + offset, filesz, &m, 8)) marker = 1; }
        }
        if (!notes || loads < 2) fail("user-core", "missing PT_NOTE/PT_LOAD");
        else if (prstatus_pid != pid) fail("user-core", "NT_PRSTATUS pid mismatch");
        else if (!marker) fail("user-core", "the child's memory is not in the core");
        else pass("user-core");
    }
    free(elf); unlink(core); core_files();
}
static void mode_oops(void) {
    pid_t pid = fork();
    if (!pid) { probe(0x6B13, 0, 0); _exit(0); }
    int status = child_status(pid); char path[512];
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) fail("oops", "the oopsing task was not killed");
    else if (!wait_file(archive_dir(), "oops-", "kguard", 30, path, sizeof(path))) fail("oops", "no oops report file");
    else {
        char* text = slurp(path, NULL);
        if (!text || !strstr(text, "registers:") || !strstr(text, "Call trace") || !strstr(text, "KERNEL_FAULT")) fail("oops", "report incomplete");
        else pass("oops");
        free(text);
    }
    char* taint = slurp("/proc/sys/kernel/tainted", NULL);   /* Linux: an oops taints the kernel with D (128) */
    if (!taint || !(atol(taint) & 128)) fail("oops-taint", "/proc/sys/kernel/tainted lacks D (128)"); else pass("oops-taint");
    free(taint);
}
static void mode_sysrq(void) {   /* /proc/sysrq-trigger: t (tasks) and s (sync); the test reads the console */
    int fd = open("/proc/sysrq-trigger", O_WRONLY);
    if (fd < 0) { fail("sysrq", "cannot open /proc/sysrq-trigger"); return; }
    if (write(fd, "t", 1) != 1 || write(fd, "s", 1) != 1) fail("sysrq", "write failed");
    else if (write(fd, "?", 1) != -1 || errno != EINVAL) fail("sysrq", "unknown key accepted");
    else pass("sysrq");
    close(fd);
}
static void mode_softlockup(void) {
    pid_t pid = fork();
    if (!pid) { _exit(probe(0x6B10, 8, 0) == 0 ? 0 : 1); }
    int status = child_status(pid); char path[512];
    if (!WIFEXITED(status) || WEXITSTATUS(status)) fail("softlockup", "probe failed");
    else if (!wait_file(archive_dir(), "softlockup-", "soft lockup", 30, path, sizeof(path))) fail("softlockup", "no softlockup report file");
    else pass("softlockup");
}
static void mode_hung(void) {
    pid_t pid = fork();
    if (!pid) { _exit(probe(0x6B11, 25, 0) == 0 ? 0 : 1); }
    int status = child_status(pid); char path[512];
    if (!WIFEXITED(status) || WEXITSTATUS(status)) fail("hung", "probe failed");
    else if (!wait_file(archive_dir(), "hungtask-", "blocked for more than", 30, path, sizeof(path))) fail("hung", "no hungtask report file");
    else pass("hung");
}
static void mode_check_panic(void) {
    char latest[256], path[512]; snprintf(latest, sizeof(latest), "%s/LATEST", archive_dir());
    char* line = slurp(latest, NULL);
    if (!line || strncmp(line, "crash-", 6) || !strstr(line, " panic ") || !strstr(line, "stab.probe: test panic")) { fail("panic-archive", "LATEST missing or wrong"); free(line); return; }
    char* space = strchr(line, ' '); *space = 0;
    snprintf(path, sizeof(path), "%s/%s", archive_dir(), line); free(line);
    char* text = slurp(path, NULL);
    if (!text || !strstr(text, "kind: panic") || !strstr(text, "Call trace") || !strstr(text, "kernel log (newest records)") ||
        !strstr(text, "[64] FAIL: stab.probe: test panic")) fail("panic-archive", "archived report incomplete");
    else pass("panic-archive");
    free(text);
}
#define PLANTED "/nexus/planted"
static int on_ext4(const char* path) { struct statfs fs; return !statfs(path, &fs) && fs.f_type == 0xEF53; }
static void plant_names(void) {   /* before the panic: a directory of the desktop user's, and a link where LATEST will be */
    char latest[300]; snprintf(latest, sizeof(latest), "%s/LATEST", archive_dir()); unlink(latest);
    int fd = open(PLANTED, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0 || write(fd, "keep\n", 5) != 5 || symlink(PLANTED, latest) || chown(archive_dir(), 1000, 1000) || chmod(archive_dir(), 0777) || chown("/nexus/crash", 1000, 1000))
        fail("plant", strerror(errno));
    if (fd >= 0) close(fd);
    sync();
}
static int root_owned(const char* path, mode_t mode) {   /* mode with its type */
    struct stat st; int ok = !lstat(path, &st) && !st.st_uid && !st.st_gid && st.st_mode == mode && (!S_ISREG(mode) || st.st_nlink == 1);
    if (!ok) { printf("STAB %s: uid %u gid %u mode %o\n", path, st.st_uid, st.st_gid, st.st_mode); fflush(stdout); }
    return ok;
}
static void mode_crash_files(void) {
    char dir[256], path[512], report[512], prefix[64]; const char* top = archive_dir(); int ok = 1; struct stat st;
    snprintf(dir, sizeof(dir), "%s/user", top); snprintf(path, sizeof(path), "%s/LATEST", top);
    if (!find_file(top, "crash-", NULL, report, sizeof(report))) { fail("crash-files", "no report"); return; }
    ok &= root_owned(top, S_IFDIR | 0755) & root_owned(dir, S_IFDIR | 0755) & root_owned("/nexus/crash", S_IFDIR | 0755) & root_owned(path, S_IFREG | 0644) &
          root_owned("/nexus/crash/pstore.bin", S_IFREG | 0600) & root_owned(report, S_IFREG | 0600);
    char* kept = slurp(PLANTED, NULL); if (!kept || strcmp(kept, "keep\n")) { ok = 0; printf("STAB %s was written\n", PLANTED); }
    free(kept);
    if (ok) pass("crash-files"); else fail("crash-files", "not root's own files");
    for (int dumpable = 0; dumpable < 2; dumpable++) {
        pid_t pid = fork();
        if (!pid) { if (setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000) || prctl(PR_SET_DUMPABLE, dumpable)) _exit(3); *(volatile int*)8 = 1; _exit(0); }
        child_status(pid); snprintf(prefix, sizeof(prefix), "init-%d-", pid);
        if (!wait_file(dir, prefix, NULL, 5, path, sizeof(path)) || lstat(path, &st) || st.st_uid != (dumpable ? 1000U : 0U) || (st.st_mode & 07777) != 0600) { fail("report-owner", dumpable ? "not its user's" : "not root's"); return; }
    }
    pass("report-owner");
    const char* odd = "/tmp/new\nline: x"; mkdir("/tmp", 0777); unlink(odd);
    if (link("/sbin/init", odd)) { fail("report-name", strerror(errno)); return; }
    pid_t pid = fork(); if (!pid) { execl(odd, "x", "segv", (char*)NULL); _exit(127); }
    child_status(pid); unlink(odd); snprintf(prefix, sizeof(prefix), "new_line__x-%d-", pid);
    char* text = wait_file(dir, prefix, "SIGSEGV", 5, path, sizeof(path)) ? slurp(path, NULL) : NULL;
    if (!text || !strstr(text, "\nexecutable: /tmp/new_line: x\n") || strstr(text, "\nline: x")) fail("report-name", "the name is not one line"); else pass("report-name");
    free(text);
}
static void mode_bugreport(void) {
    pid_t pid = fork();
    if (!pid) { execl("/bin/nexus-bugreport", "nexus-bugreport", "-o", "/tmp/bugreport.tar", (char*)NULL); _exit(127); }
    int status = child_status(pid); size_t size = 0;
    char* tar = slurp("/tmp/bugreport.tar", &size);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) fail("bugreport", "nexus-bugreport failed");
    else if (!tar || size < 4096 || memcmp(tar + 257, "ustar", 5)) fail("bugreport", "no tar archive");
    else if (!memmem(tar, size, "proc/meminfo", 12) || !memmem(tar, size, "dmesg.txt", 9) || !memmem(tar, size, "MANIFEST", 8)) fail("bugreport", "archive incomplete");
    else pass("bugreport");
    free(tar);
}
static void mode_leak(void) {
    probe(0x6B18, 0, 0);
    sleep(11);
    char* first = slurp("/proc/kmemleak", NULL); free(first);
    sleep(1);
    char* text = slurp("/proc/kmemleak", NULL);
    printf("%s", text ? text : "(no /proc/kmemleak)\n");
    if (!text || !strstr(text, "unreferenced object") || !strstr(text, "stab_probe")) fail("leak", "kmemleak did not report the leaked objects");
    else pass("leak");
    free(text);
    probe(0x6B18, 1, 0);   /* free them again: the kernel's page-ownership check at exit must balance */
}
int main(int argc, char** argv) {
    char modes[256] = "";
    if (argc > 1 && argv[1][0] != '-') snprintf(modes, sizeof(modes), "%s", argv[1]);
    else { char* m = slurp("/nexus/stab-mode", NULL); if (m) { snprintf(modes, sizeof(modes), "%s", m); free(m); } }
    for (char* p = modes; *p; p++) if (*p == '\n' || *p == '\r') *p = 0;
    printf("STAB START modes=%s archive=%s\n", modes, archive_dir()); fflush(stdout);
    for (char* mode = strtok(modes, ","); mode; mode = strtok(NULL, ",")) {
        if (!strcmp(mode, "user")) mode_user();
        else if (!strcmp(mode, "oops")) mode_oops();
        else if (!strcmp(mode, "softlockup")) mode_softlockup();
        else if (!strcmp(mode, "hung")) mode_hung();
        else if (!strcmp(mode, "panic")) { printf("STAB PANIC NOW\n"); fflush(stdout); probe(0x6B12, 0, 0); fail("panic", "returned"); }
        else if (!strcmp(mode, "check-panic")) mode_check_panic();
        else if (!strcmp(mode, "cycle")) {   /* first boot: panic; the next one: check its archive + a user report */
            char latest[256]; snprintf(latest, sizeof(latest), "%s/LATEST", archive_dir()); char* line = slurp(latest, NULL);
            int done = line && strstr(line, "stab.probe: test panic"); free(line);
            int ext4 = on_ext4(archive_dir());
            if (!done) { if (ext4) plant_names(); printf("STAB PANIC NOW\n"); fflush(stdout); probe(0x6B12, 0, 0); fail("panic", "returned"); }
            else { mode_check_panic(); if (ext4) mode_crash_files(); mode_user(); }
        }
        else if (!strcmp(mode, "bugreport")) mode_bugreport();
        else if (!strcmp(mode, "leak")) mode_leak();
        else if (!strcmp(mode, "lockdep")) { probe(0x6B14, 0, 0); pass("lockdep-probe"); }
        else if (!strcmp(mode, "slab")) { probe(0x6B17, 0, 0); pass("slab-probe"); }
        else if (!strcmp(mode, "uaf")) { probe(0x6B16, 0, 0); pass("uaf-probe"); }
        else if (!strcmp(mode, "atomic")) { probe(0x6B19, 0, 0); pass("atomic-probe"); }
        else if (!strcmp(mode, "doublefree")) { printf("STAB DOUBLEFREE NOW\n"); fflush(stdout); probe(0x6B15, 0, 0); fail("doublefree", "returned"); }
        else if (!strcmp(mode, "sysrq")) mode_sysrq();
        else if (!strcmp(mode, "pstore-changed")) {   /* pstore.bin's first sector rewritten since boot: the panic must not write */
            int fd = open("/nexus/crash/pstore.bin", O_WRONLY | O_CLOEXEC); char zero[512]; memset(zero, 0, sizeof(zero));
            if (fd < 0 || pwrite(fd, zero, sizeof(zero), 0) != (ssize_t)sizeof(zero) || fsync(fd)) fail("pstore-changed", strerror(errno));
            if (fd >= 0) close(fd);
            printf("STAB PANIC NOW\n"); fflush(stdout); probe(0x6B12, 0, 0); fail("panic", "returned");
        }
        else if (!strcmp(mode, "segv")) {   /* an application crash (tests/test_aurora_crash.py): raise = tgkill, an I/O-free call */
            sleep(3); printf("STAB SEGV NOW pid=%d\n", (int)getpid()); fflush(stdout); raise(SIGSEGV); fail("segv", "survived");
        }
        else if (!strcmp(mode, "probe-off")) { if (probe(0x6B10, 1, 0) == -1 && errno == ENOSYS) pass("probe-off"); else fail("probe-off", "probes armed without stab.probe"); }
        else fail(mode, "unknown mode");
    }
    printf("STAB DONE failures=%d\n", failures); fflush(stdout);
    sync();
    return failures ? 1 : 0;
}
