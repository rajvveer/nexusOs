/* Stability campaign program (stab3, wave 3): tests/test_x64_stab.py boots it as /sbin/init (or runs /bin/stab64 MODE).
 * The mode comes from argv[1] or /nexus/stab-mode (several, comma separated). Kernel triggers are the stab.probe
 * syscalls 0x6B10..0x6B19 (crashlog.c stab_probe; ENOSYS without the boot option). Output: "STAB PASS name" /
 * "STAB FAIL name: why" lines on the console, "STAB DONE" at the end.
 *   user        user crash report for a SIGSEGV (no core: RLIMIT_CORE 0) and an ELF core file + WCOREDUMP for SIGABRT
 *   oops        a kernel oops in a child (kguard kills it) -> oops-*.txt written by watchdogd
 *   softlockup  8 s in the kernel without a scheduler pass (boot option watchdog_thresh=3) -> softlockup-*.txt
 *   hung        25 s in uninterruptible sleep (hung_task_timeout_secs=5) -> hungtask-*.txt
 *   panic       a kernel panic (the next boot runs check-panic)
 *   check-panic the archived panic report and LATEST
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
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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
        struct rlimit all = {RLIM_INFINITY, RLIM_INFINITY}; setrlimit(RLIMIT_CORE, &all);
        if (chdir("/tmp")) _exit(3);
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
    free(elf); unlink(core);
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
            if (!done) { printf("STAB PANIC NOW\n"); fflush(stdout); probe(0x6B12, 0, 0); fail("panic", "returned"); }
            else { mode_check_panic(); mode_user(); }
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
