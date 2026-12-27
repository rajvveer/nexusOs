/* cgroup v2 conformance campaign (tests/test_x64_cgroup.py, kernel campaign /nexus/test-cgroup, as root):
 * the hierarchy and core files, hostile writes, subtree_control and the no-internal-process rule, migration, pids,
 * freezer, cgroup.kill, cpu.max throttling and cpu.weight shares (cpuset-pinned), memory.max OOM inside a group (an
 * outsider survives), page cache under memory.max, memory.high, io.stat/io.max, cgroup namespaces, CLONE_INTO_CGROUP,
 * delegation to uid 1000 (ownership of cgroup.procs/subtree_control, common-ancestor rule, nsdelegate). */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CG "/sys/fs/cgroup"
static int failures;
#define CHECK(c) do { if (!(c)) { printf("[64] CGROUP FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); failures++; } } while (0)
#define REQUIRE(c) do { if (!(c)) { printf("[64] CGROUP FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); exit(1); } } while (0)

static int wr(const char* path, const char* text) {
    int fd = open(path, O_WRONLY | O_CLOEXEC); if (fd < 0) return -errno;
    ssize_t n = write(fd, text, strlen(text)); int e = n < 0 ? -errno : 0; close(fd); return e;
}
static int rd(const char* path, char* buffer, size_t size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return -errno;
    ssize_t total = 0, n;
    while ((n = read(fd, buffer + total, size - 1 - (size_t)total)) > 0) total += n;
    int e = n < 0 ? -errno : 0; close(fd); buffer[total] = 0; return e ? e : (int)total;
}
static long long value(const char* path) { char b[256]; if (rd(path, b, sizeof b) < 0) return -1; if (!strncmp(b, "max", 3)) return -2; return atoll(b); }
static long long field(const char* path, const char* key) {
    char b[8192]; if (rd(path, b, sizeof b) < 0) return -1;
    size_t k = strlen(key);
    for (char* line = b; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL)
        if (!strncmp(line, key, k) && line[k] == ' ') return atoll(line + k + 1);
    return -1;
}
static bool contains(const char* path, const char* text) { char b[8192]; return rd(path, b, sizeof b) >= 0 && strstr(b, text); }
static char* P(const char* a, const char* b) { static char buffers[8][512]; static int at; char* p = buffers[at++ & 7]; snprintf(p, 512, "%s/%s", a, b); return p; }
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec; }
static void sleep_ms(unsigned ms) { struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L}; nanosleep(&t, NULL); }
static void enter(const char* cgroup) { char p[32]; snprintf(p, sizeof p, "%d", getpid()); REQUIRE(wr(P(cgroup, "cgroup.procs"), p) == 0); }
static int move_pid(const char* cgroup, pid_t pid) { char p[32]; snprintf(p, sizeof p, "%d", pid); return wr(P(cgroup, "cgroup.procs"), p); }
static pid_t spin_child(const char* cgroup) {   /* a busy child placed in cgroup */
    int pipefd[2]; REQUIRE(pipe(pipefd) == 0);
    pid_t pid = fork(); REQUIRE(pid >= 0);
    if (!pid) { close(pipefd[1]); char c; if (read(pipefd[0], &c, 1) != 1) _exit(3); volatile unsigned long x = 0; for (;;) x++; }
    close(pipefd[0]);
    if (cgroup) REQUIRE(move_pid(cgroup, pid) == 0);
    REQUIRE(write(pipefd[1], "g", 1) == 1); close(pipefd[1]);
    return pid;
}
static void reap(pid_t pid) { kill(pid, SIGKILL); int status; waitpid(pid, &status, 0); }

/* /proc/PID/cgroup: this hierarchy's line, "0::PATH" (after "1:devices:PATH" for tasks in a group of the v1 devices hierarchy) */
static bool in_group(const char* path, const char* line) {
    char b[4096]; if (rd(path, b, sizeof b) <= 0) return false;
    const char* own = strncmp(b, "0::", 3) ? strstr(b, "\n0::") : b; if (!own) return false;
    return !strcmp(own + (*own == '\n'), line);
}

/* 1. the hierarchy, root files, statfs magic, /proc views */
static void basics(void) {
    struct statfs s; REQUIRE(statfs(CG, &s) == 0); CHECK((unsigned long)s.f_type == 0x63677270UL);
    char b[4096];
    CHECK(rd(CG "/cgroup.controllers", b, sizeof b) > 0 && !strcmp(b, "cpuset cpu io memory pids\n"));
    CHECK(in_group("/proc/self/cgroup", "0::/\n"));
    CHECK(contains("/proc/cgroups", "memory\t0\t") && contains("/proc/cgroups", "devices\t1\t"));
    struct stat v1; DIR* root = opendir(CG); bool listed = false; REQUIRE(root);   /* the v1 devices hierarchy keeps its directory */
    for (struct dirent* e; (e = readdir(root));) if (!strcmp(e->d_name, "devices")) listed = e->d_type == DT_DIR;
    closedir(root); CHECK(listed && stat(CG "/devices/devices.list", &v1) == 0 && S_ISREG(v1.st_mode) && mkdir(CG "/devices", 0755) == -1 && errno == EEXIST);
    CHECK(mkdir(CG "/devices/t", 0755) == 0 && access(CG "/devices/t/devices.allow", F_OK) == 0 && access(CG "/t", F_OK) == -1 && rmdir(CG "/devices/t") == 0);
    CHECK(contains("/proc/self/mountinfo", " /sys/fs/cgroup ") && contains("/proc/self/mountinfo", " - cgroup2 cgroup2 "));
    CHECK(contains("/proc/filesystems", "cgroup2"));
    CHECK(access(CG "/cgroup.procs", R_OK | W_OK) == 0 && access(CG "/cgroup.type", F_OK) == -1 && errno == ENOENT);
    CHECK(access(CG "/memory.max", F_OK) == -1 && access(CG "/memory.stat", R_OK) == 0 && access(CG "/cpu.stat", R_OK) == 0);
    CHECK(contains(CG "/cgroup.procs", "1\n") || contains(CG "/cgroup.procs", "\n1\n"));
    struct stat st; CHECK(stat(CG, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(mkdir(CG "/t1", 0755) == 0);
    CHECK(mkdir(CG "/t1", 0755) == -1 && errno == EEXIST);
    CHECK(stat(CG "/t1/cgroup.procs", &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0644);
    CHECK(stat(CG "/t1/cgroup.kill", &st) == 0 && (st.st_mode & 0777) == 0200);
    CHECK(rd(CG "/t1/cgroup.type", b, sizeof b) > 0 && !strcmp(b, "domain\n"));
    CHECK(rd(CG "/t1/cgroup.events", b, sizeof b) > 0 && !strcmp(b, "populated 0\nfrozen 0\n"));
    CHECK(rd(CG "/t1/cgroup.controllers", b, sizeof b) >= 0 && !strcmp(b, "\n"));
    CHECK(field(CG "/cgroup.stat", "nr_descendants") >= 1);
    /* hostile names and writes */
    char longname[300]; memset(longname, 'a', 299); longname[299] = 0;
    CHECK(mkdir(P(CG, longname), 0755) == -1 && errno == ENAMETOOLONG);
    CHECK(mkdir(CG "/cgroup.procs", 0755) == -1 && errno == EEXIST);
    CHECK(mkdir(CG "/t1/memory.max", 0755) == 0 && rmdir(CG "/t1/memory.max") == 0);   /* not a file of t1 (no memory controller): a name */
    CHECK(wr(CG "/t1/cgroup.procs", "garbage") == -EINVAL);
    CHECK(wr(CG "/t1/cgroup.procs", "99999999") == -ESRCH);
    CHECK(wr(CG "/t1/cgroup.procs", "-5") == -EINVAL);
    CHECK(wr(CG "/t1/cgroup.max.depth", "18446744073709551616") == -ERANGE);
    CHECK(wr(CG "/t1/cgroup.max.depth", "max") == 0 && value(CG "/t1/cgroup.max.depth") == -2);
    CHECK(wr(CG "/t1/cgroup.type", "domain") == -EINVAL);
    CHECK(wr(CG "/t1/cgroup.freeze", "2") == -EINVAL);
    CHECK(wr(CG "/t1/cgroup.kill", "0") == -EINVAL);
    CHECK(open(CG "/t1/cgroup.events", O_WRONLY) == -1 && errno == EACCES);
    CHECK(open(CG "/t1/cgroup.kill", O_RDONLY) == -1 && errno == EACCES);
    CHECK(wr(CG "/cgroup.subtree_control", "+nosuch") == -EINVAL);
    CHECK(wr(CG "/cgroup.subtree_control", "pids") == -EINVAL);
    CHECK(wr(CG "/t1/cgroup.subtree_control", "+memory") == -ENOENT);   /* not in t1's cgroup.controllers */
    char junk[600]; for (int i = 0; i < 599; i++) junk[i] = (char)(1 + (i * 37) % 250); junk[599] = 0;
    CHECK(wr(CG "/t1/cgroup.procs", junk) == -EINVAL && wr(CG "/t1/cgroup.max.descendants", junk) == -EINVAL);
    CHECK(rmdir(CG "/t1") == 0 && access(CG "/t1", F_OK) == -1);
    CHECK(rmdir(CG) == -1);
    puts("[64] CGROUP PASS: hierarchy, root files, statfs magic, /proc/self/cgroup, /proc/cgroups, hostile names and writes"); fflush(stdout);
}

/* 2. subtree_control, no internal processes, migration, populated, max.depth/descendants */
static void control_and_migration(void) {
    REQUIRE(wr(CG "/cgroup.subtree_control", "+cpuset +cpu +io +memory +pids") == 0);
    char b[512]; CHECK(rd(CG "/cgroup.subtree_control", b, sizeof b) > 0 && !strcmp(b, "cpuset cpu io memory pids\n"));
    REQUIRE(mkdir(CG "/a", 0755) == 0 && mkdir(CG "/a/b", 0755) == 0);
    CHECK(rd(CG "/a/cgroup.controllers", b, sizeof b) > 0 && !strcmp(b, "cpuset cpu io memory pids\n"));
    CHECK(access(CG "/a/memory.max", W_OK) == 0 && access(CG "/a/pids.max", W_OK) == 0 && access(CG "/a/cpu.max", W_OK) == 0);
    CHECK(access(CG "/a/b/memory.max", F_OK) == -1);   /* a does not delegate memory yet */
    pid_t c = spin_child(CG "/a/b");
    CHECK(contains(CG "/a/b/cgroup.procs", "") && field(CG "/a/b/cgroup.events", "populated") == 1 && field(CG "/a/cgroup.events", "populated") == 1);
    char path[64]; snprintf(path, sizeof path, "/proc/%d/cgroup", c);
    CHECK(in_group(path, "0::/a/b\n"));
    CHECK(wr(CG "/a/cgroup.subtree_control", "+memory +pids +cpu") == 0);    /* a has no processes itself */
    CHECK(access(CG "/a/b/memory.max", W_OK) == 0);
    CHECK(wr(CG "/a/b/cgroup.subtree_control", "+pids") == -EBUSY);        /* b has a process: no internal processes */
    CHECK(rmdir(CG "/a/b") == -1 && errno == EBUSY);
    CHECK(wr(CG "/cgroup.subtree_control", "-memory") == -EBUSY);          /* a still enables memory below */
    CHECK(mkdir(CG "/a/b/c", 0755) == 0);
    CHECK(wr(CG "/a/b/cgroup.subtree_control", "+pids") == -EBUSY);
    CHECK(move_pid(CG "/a", c) == -EBUSY);                                  /* a has controllers in subtree_control */
    CHECK(move_pid(CG "/a/b/c", c) == 0 && field(CG "/a/b/cgroup.events", "populated") == 1);
    CHECK(wr(CG "/a/b/cgroup.subtree_control", "+pids") == 0);              /* b is empty itself now */
    CHECK(in_group(path, "0::/a/b/c\n"));
    reap(c);
    CHECK(field(CG "/a/cgroup.events", "populated") == 0);
    CHECK(wr(CG "/a/cgroup.max.depth", "1") == 0 && mkdir(CG "/a/b/c/d", 0755) == -1 && errno == EAGAIN);
    CHECK(wr(CG "/a/cgroup.max.depth", "max") == 0 && wr(CG "/a/cgroup.max.descendants", "2") == 0 && mkdir(CG "/a/x", 0755) == -1 && errno == EAGAIN);
    CHECK(wr(CG "/a/cgroup.max.descendants", "max") == 0);
    CHECK(rmdir(CG "/a/b/c") == 0 && wr(CG "/a/b/cgroup.subtree_control", "-pids") == 0 && rmdir(CG "/a/b") == 0);
    CHECK(wr(CG "/a/cgroup.subtree_control", "-memory -pids -cpu") == 0 && rmdir(CG "/a") == 0);
    puts("[64] CGROUP PASS: subtree_control, no internal processes (EBUSY), migration, populated, max.depth/max.descendants"); fflush(stdout);
}

/* 3. pids */
static void pids(void) {
    REQUIRE(mkdir(CG "/p", 0755) == 0);
    REQUIRE(wr(CG "/p/pids.max", "4") == 0);
    CHECK(wr(CG "/p/pids.max", "-1") == -EINVAL && wr(CG "/p/pids.max", "abc") == -EINVAL);
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {   /* inside: 1 (self) + 3 children allowed, the 4th fork fails */
        enter(CG "/p");
        pid_t kids[8]; int made = 0, error = 0;
        for (int i = 0; i < 6; i++) { pid_t k = fork(); if (k == 0) { pause(); _exit(0); } if (k < 0) { error = errno; break; } kids[made++] = k; }
        long long current = value(CG "/p/pids.current");
        for (int i = 0; i < made; i++) { kill(kids[i], SIGKILL); waitpid(kids[i], NULL, 0); }
        _exit(made == 3 && error == EAGAIN && current == 4 ? 0 : 10 + made);
    }
    int status; waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(field(CG "/p/pids.events", "max") >= 1 && value(CG "/p/pids.peak") == 4 && value(CG "/p/pids.current") == 0);
    /* an io_uring worker is a thread of its process: the group counts and limits it, and it ends with its ring */
    child = fork(); REQUIRE(child >= 0);
    if (!child) {
        enter(CG "/p");
        struct io_uring_params p; char b[256]; memset(&p, 0, sizeof p); p.flags = IORING_SETUP_SQPOLL; p.sq_thread_idle = 10;
        int ring = (int)syscall(SYS_io_uring_setup, 4, &p); if (ring < 0) _exit(20);
        char* line = rd(CG "/p/cgroup.threads", b, sizeof b) > 0 ? strchr(b, '\n') : NULL;
        if (value(CG "/p/pids.current") != 2 || !line || !strchr(line + 1, '\n')) _exit(21);
        memset(&p, 0, sizeof p); p.flags = IORING_SETUP_SQPOLL;
        if (wr(CG "/p/pids.max", "2") != 0 || syscall(SYS_io_uring_setup, 4, &p) != -1 || errno != EAGAIN) _exit(22);
        close(ring);
        for (int i = 0; i < 300 && value(CG "/p/pids.current") != 1; i++) sleep_ms(10);
        _exit(value(CG "/p/pids.current") == 1 ? 0 : 23);
    }
    REQUIRE(waitpid(child, &status, 0) == child); if (!WIFEXITED(status) || WEXITSTATUS(status)) printf("[64] CGROUP io_uring worker: status %#x\n", status);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(rmdir(CG "/p") == 0);
    puts("[64] CGROUP PASS: pids.max (EAGAIN at the limit), pids.current, pids.events, pids.peak"); fflush(stdout);
}

/* 4. freezer and cgroup.kill */
static uint64_t cpu_ticks(pid_t pid) {
    char path[64], b[1024]; snprintf(path, sizeof path, "/proc/%d/stat", pid);
    if (rd(path, b, sizeof b) <= 0) return 0;
    char* p = strrchr(b, ')'); if (!p) return 0;
    unsigned long long ut = 0; int field_no = 2;
    for (char* q = p + 2; *q; q++) if (*q == ' ' && ++field_no == 13) { ut = strtoull(q + 1, NULL, 10); break; }
    return ut;
}
static void freezer(void) {
    REQUIRE(mkdir(CG "/f", 0755) == 0);
    pid_t a = spin_child(CG "/f"), b2 = spin_child(CG "/f");
    sleep_ms(300);
    CHECK(wr(CG "/f/cgroup.freeze", "1") == 0);
    bool frozen = false;
    for (int i = 0; i < 100 && !frozen; i++) { sleep_ms(20); frozen = field(CG "/f/cgroup.events", "frozen") == 1; }
    CHECK(frozen);
    uint64_t t1 = cpu_ticks(a); sleep_ms(500); uint64_t t2 = cpu_ticks(a);
    CHECK(t2 - t1 <= 2);
    CHECK(wr(CG "/f/cgroup.freeze", "0") == 0);
    sleep_ms(500); uint64_t t3 = cpu_ticks(a);
    CHECK(t3 - t2 >= 10);
    CHECK(field(CG "/f/cgroup.events", "frozen") == 0);
    CHECK(wr(CG "/f/cgroup.freeze", "1") == 0); sleep_ms(100);
    CHECK(wr(CG "/f/cgroup.kill", "1") == 0);   /* frozen tasks die too */
    int status; CHECK(waitpid(a, &status, 0) == a && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(waitpid(b2, &status, 0) == b2 && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(field(CG "/f/cgroup.events", "populated") == 0);
    CHECK(wr(CG "/f/cgroup.freeze", "0") == 0 && rmdir(CG "/f") == 0);
    puts("[64] CGROUP PASS: cgroup.freeze stops and resumes CPU use, cgroup.events frozen, cgroup.kill (frozen tasks too)"); fflush(stdout);
}

/* 5. cpu: cpu.max bandwidth and cpu.weight shares on one CPU (cpuset) */
static long long usage(const char* cgroup) { return field(P(cgroup, "cpu.stat"), "usage_usec"); }
static void cpu(void) {
    REQUIRE(mkdir(CG "/c", 0755) == 0);
    CHECK(wr(CG "/c/cpu.weight", "0") == -ERANGE && wr(CG "/c/cpu.weight", "10001") == -ERANGE && wr(CG "/c/cpu.weight", "x") == -EINVAL);
    CHECK(wr(CG "/c/cpu.max", "500 100000") == -EINVAL && wr(CG "/c/cpu.max", "50000 10") == -EINVAL && wr(CG "/c/cpu.max", "50000 100000 9") == -EINVAL);
    CHECK(wr(CG "/c/cpu.max", "30000 100000") == 0);
    char b[256]; CHECK(rd(CG "/c/cpu.max", b, sizeof b) > 0 && !strcmp(b, "30000 100000\n"));
    pid_t s = spin_child(CG "/c");
    double share = 0;
    for (int attempt = 0; attempt < 3 && !(share > 0.22 && share < 0.38); attempt++) {   /* (a busy host may stop this CPU near the end) */
        long long u0 = usage(CG "/c"); uint64_t t0 = now_ns();
        sleep_ms(3000);
        long long u1 = usage(CG "/c"); uint64_t t1 = now_ns();
        share = (double)(u1 - u0) * 1000.0 / (double)(t1 - t0);
        printf("[64] CGROUP cpu.max 30%%: measured %.1f%% nr_throttled=%lld throttled_usec=%lld\n", share * 100, field(CG "/c/cpu.stat", "nr_throttled"), field(CG "/c/cpu.stat", "throttled_usec"));
    }
    CHECK(share > 0.22 && share < 0.38);
    CHECK(field(CG "/c/cpu.stat", "nr_throttled") > 5 && field(CG "/c/cpu.stat", "throttled_usec") > 500000 && field(CG "/c/cpu.stat", "nr_periods") > 10);
    /* cpu.max.burst keeps unused quota: a group that is always busy has none and gets its 30% as before */
    CHECK(wr(CG "/c/cpu.max.burst", "40000") == -EINVAL && wr(CG "/c/cpu.max.burst", "30000") == 0 && wr(CG "/c/cpu.max", "20000 100000") == -EINVAL);
    share = 1;
    for (int attempt = 0; attempt < 3 && share > 0.42; attempt++) {
        long long u0 = usage(CG "/c"); uint64_t t0 = now_ns(); sleep_ms(2000); share = (double)(usage(CG "/c") - u0) * 1000.0 / (double)(now_ns() - t0);
        printf("[64] CGROUP cpu.max 30%% with cpu.max.burst 30%%: measured %.1f%%\n", share * 100);
    }
    CHECK(share < 0.42 && wr(CG "/c/cpu.max.burst", "0") == 0);
    CHECK(wr(CG "/c/cpu.max", "max") == 0 && rd(CG "/c/cpu.max", b, sizeof b) > 0 && !strcmp(b, "max 100000\n"));
    sleep_ms(500); long long u2 = usage(CG "/c"); sleep_ms(1000); long long u3 = usage(CG "/c");
    CHECK(u3 - u2 > 800000);   /* unthrottled: about a whole CPU */
    reap(s);
    /* weights: two groups pinned to CPU 0 */
    REQUIRE(mkdir(CG "/w1", 0755) == 0 && mkdir(CG "/w2", 0755) == 0);
    CHECK(wr(CG "/w1/cpuset.cpus", "0") == 0 && wr(CG "/w2/cpuset.cpus", "0") == 0);
    CHECK(wr(CG "/w1/cpuset.cpus", "0-63") == -EINVAL && wr(CG "/w1/cpuset.cpus", "x") == -EINVAL);
    CHECK(rd(CG "/w1/cpuset.cpus.effective", b, sizeof b) > 0 && !strcmp(b, "0\n"));
    CHECK(wr(CG "/w1/cpu.weight", "100") == 0 && wr(CG "/w2/cpu.weight", "300") == 0);
    pid_t x = spin_child(CG "/w1"), y = spin_child(CG "/w2");
    sleep_ms(500);
    double ratio = 0;
    for (int attempt = 0; attempt < 3 && !(ratio > 2.2 && ratio < 4.0); attempt++) {
        uint64_t t0 = now_ns(); long long a0 = usage(CG "/w1"), b0 = usage(CG "/w2");
        sleep_ms(4000);
        long long a1 = usage(CG "/w1"), b1 = usage(CG "/w2"); uint64_t t1 = now_ns();
        ratio = (double)(b1 - b0) / (double)(a1 - a0 > 0 ? a1 - a0 : 1);
        printf("[64] CGROUP cpu.weight 100:300 on cpuset 0: used %lld us : %lld us, ratio %.2f\n", a1 - a0, b1 - b0, ratio);
        CHECK((a1 - a0) + (b1 - b0) < (long long)((t1 - t0) / 1000) + 50000);   /* together at most the one CPU of the cpuset */
    }
    CHECK(ratio > 2.2 && ratio < 4.0);
    reap(x); reap(y);
    CHECK(wr(CG "/w1/cpu.weight.nice", "-21") == -ERANGE && wr(CG "/w1/cpu.weight.nice", "5") == 0 && value(CG "/w1/cpu.weight.nice") == 5);
    CHECK(rmdir(CG "/w1") == 0 && rmdir(CG "/w2") == 0 && rmdir(CG "/c") == 0);
    puts("[64] CGROUP PASS: cpu.max throttling (30%), cpu.stat throttle counters, cpu.weight 1:3 shares on a cpuset"); fflush(stdout);
}

/* 6. memory */
/* CPU-pinned tasks never run outside their affinity mask while cgroup group scheduling (cpu controller) picks */
static long stat_processor(pid_t pid) {   /* /proc/PID/stat field 39 */
    char path[64], b[1024]; snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    if (rd(path, b, sizeof b) <= 0) return -1;
    char* q = strrchr(b, ')'); if (!q) return -1;
    int n = 2; for (; *q; q++) if (*q == ' ' && ++n == 39) return strtol(q + 1, NULL, 10);
    return -1;
}
/* a cpuset's tasks wake on its own CPUs, whichever CPU is idle; sched_getaffinity shows the cpuset (nproc, Go, runc) */
static void cpuset_wake(void) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN); REQUIRE(mkdir(CG "/cs", 0755) == 0);
    for (long i = cpus; i--;) {
        char text[8]; snprintf(text, sizeof text, "%ld", i); CHECK(wr(CG "/cs/cpuset.cpus", text) == 0);
        int go[2], back[2]; REQUIRE(pipe(go) == 0 && pipe(back) == 0);
        pid_t pid = fork(); REQUIRE(pid >= 0);
        if (!pid) {
            char ch; close(go[1]); close(back[0]); if (read(go[0], &ch, 1) != 1) _exit(3);
            cpu_set_t set; if (sched_getaffinity(0, sizeof set, &set) || CPU_COUNT(&set) != 1 || !CPU_ISSET(i, &set)) _exit(4);
            CPU_ZERO(&set); CPU_SET(!i, &set); if (cpus > 1 && (sched_setaffinity(0, sizeof set, &set) != -1 || errno != EINVAL)) _exit(5);
            while (read(go[0], &ch, 1) == 1) if (sched_getcpu() != i || write(back[1], &ch, 1) != 1) _exit(6);
            _exit(0);
        }
        close(go[0]); close(back[1]); REQUIRE(move_pid(CG "/cs", pid) == 0 && write(go[1], "g", 1) == 1);
        int answered = 0; char ch;
        for (; answered < 40; answered++) {
            sleep_ms(4); struct pollfd p = {back[0], POLLIN, 0};
            if (write(go[1], "p", 1) != 1 || poll(&p, 1, 10000) != 1 || read(back[0], &ch, 1) != 1) break;
        }
        CHECK(answered == 40);
        close(go[1]); int status = 0; REQUIRE(waitpid(pid, &status, 0) == pid); CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        if (status) printf("[64] CGROUP cpuset %ld: child status 0x%x\n", i, status);
        close(back[0]);
    }
    CHECK(rmdir(CG "/cs") == 0);
    puts("[64] CGROUP PASS: tasks of a cpuset wake on each of its CPUs, sched_getaffinity shows it, EINVAL outside"); fflush(stdout);
}
static void affinity(void) {
    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) { puts("[64] CGROUP affinity: one CPU, skipped"); fflush(stdout); return; }
    REQUIRE(mkdir(CG "/aff", 0755) == 0);
    CHECK(wr(CG "/aff/cpu.max", "80000 100000") == 0);
    pid_t kids[2]; int go[2][2];
    for (int i = 0; i < 2; i++) {
        REQUIRE(pipe(go[i]) == 0);
        pid_t pid = fork(); REQUIRE(pid >= 0);
        if (!pid) {
            close(go[i][1]); char ch; if (read(go[i][0], &ch, 1) != 1) _exit(3);
            cpu_set_t set; CPU_ZERO(&set); CPU_SET(i, &set);
            if (sched_setaffinity(0, sizeof(set), &set)) _exit(4);
            unsigned bad = 0, samples = 0; uint64_t end = now_ns() + 1500000000ULL;
            while (now_ns() < end) { for (volatile int k = 0; k < 20000; k++) {} samples++; if (sched_getcpu() != i) bad++; }
            _exit(bad ? 5 : samples ? 0 : 6);
        }
        close(go[i][0]); kids[i] = pid;
        REQUIRE(move_pid(CG "/aff", pid) == 0);
    }
    for (int i = 0; i < 2; i++) { REQUIRE(write(go[i][1], "g", 1) == 1); close(go[i][1]); }
    sleep_ms(300);
    unsigned seen = 0, outside = 0;
    for (int round = 0; round < 10; round++, sleep_ms(100))
        for (int i = 0; i < 2; i++) { long cpu = stat_processor(kids[i]); if (cpu >= 0) { seen++; if (cpu != i) outside++; } }
    for (int i = 0; i < 2; i++) { int status = 0; REQUIRE(waitpid(kids[i], &status, 0) == kids[i]); CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0); }
    printf("[64] CGROUP affinity: %u /proc/PID/stat samples, %u outside the mask\n", seen, outside); fflush(stdout);
    CHECK(seen >= 10 && outside == 0);
    CHECK(rmdir(CG "/aff") == 0);
    puts("[64] CGROUP PASS: CPU-pinned tasks stay on their CPUs under cgroup group scheduling (cpu.max)"); fflush(stdout);
}
static void memory(void) {
    REQUIRE(mkdir(CG "/m", 0755) == 0);
    CHECK(wr(CG "/m/memory.max", "-1") == -EINVAL && wr(CG "/m/memory.max", "1x") == -EINVAL);
    CHECK(wr(CG "/m/memory.max", "32M") == 0 && value(CG "/m/memory.max") == 32 << 20);
    CHECK(wr(CG "/m/memory.max", "33554433") == 0 && value(CG "/m/memory.max") == 32 << 20);   /* rounded down to pages */
    /* an outsider process (in the root cgroup) holds memory meanwhile and must survive the group's OOM */
    int ready[2], go[2]; REQUIRE(pipe(ready) == 0 && pipe(go) == 0);
    pid_t outsider = fork(); REQUIRE(outsider >= 0);
    if (!outsider) {
        size_t bytes = 24 << 20; char* p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) _exit(2);
        memset(p, 0x5A, bytes); if (write(ready[1], "r", 1) != 1) _exit(3);
        char c; if (read(go[0], &c, 1) != 1) _exit(4);
        for (size_t i = 0; i < bytes; i += 4096) if (p[i] != 0x5A) _exit(5);
        _exit(0);
    }
    { char c; REQUIRE(read(ready[0], &c, 1) == 1); }
    pid_t hog = fork(); REQUIRE(hog >= 0);
    if (!hog) {
        enter(CG "/m");
        size_t size = 96 << 20; char* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) _exit(2);
        for (size_t i = 0; i < size; i += 4096) p[i] = 1;   /* no swap: the group's OOM killer must end this */
        _exit(3);
    }
    int status; waitpid(hog, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(field(CG "/m/memory.events", "oom_kill") == 1 && field(CG "/m/memory.events", "max") >= 1 && field(CG "/m/memory.events.local", "oom") >= 1);
    CHECK(value(CG "/m/memory.peak") <= (32 << 20) + (256 << 10) && value(CG "/m/memory.peak") > (16 << 20));
    REQUIRE(write(go[1], "g", 1) == 1);
    CHECK(waitpid(outsider, &status, 0) == outsider && WIFEXITED(status) && WEXITSTATUS(status) == 0);   /* alive, memory intact */
    close(ready[0]); close(ready[1]); close(go[0]); close(go[1]);
    sleep_ms(100);
    CHECK(value(CG "/m/memory.current") < (2 << 20));
    /* memory.stat and charging of a live process */
    int pipefd[2]; REQUIRE(pipe(pipefd) == 0);
    pid_t user = fork(); REQUIRE(user >= 0);
    if (!user) {
        enter(CG "/m");
        char* p = mmap(NULL, 8 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (p == MAP_FAILED) _exit(2);
        memset(p, 1, 8 << 20); if (write(pipefd[1], "x", 1) != 1) _exit(3); pause(); _exit(0);
    }
    char c; REQUIRE(read(pipefd[0], &c, 1) == 1);
    long long current = value(CG "/m/memory.current"), anon = field(CG "/m/memory.stat", "anon");
    printf("[64] CGROUP memory.current=%lld anon=%lld\n", current, anon);
    CHECK(current >= (8 << 20) && current < (14 << 20) && anon >= (8 << 20));
    CHECK(wr(CG "/m/memory.max", "4M") == 0);   /* below usage, no swap: the group's OOM killer takes the process */
    CHECK(waitpid(user, &status, 0) == user && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    close(pipefd[0]); close(pipefd[1]);
    CHECK(field(CG "/m/memory.events", "oom_kill") == 2);
    /* page cache under memory.max: writing 24 MiB through a 8 MiB limit reclaims the group's own cache */
    CHECK(wr(CG "/m/memory.max", "8M") == 0 && wr(CG "/m/memory.peak", "reset") == 0);
    pid_t writer = fork(); REQUIRE(writer >= 0);
    if (!writer) {
        enter(CG "/m");
        int fd = open("/tmp/cgroup-cache.bin", O_CREAT | O_TRUNC | O_WRONLY, 0600); if (fd < 0) _exit(2);
        static char chunk[65536]; memset(chunk, 7, sizeof chunk);
        for (int i = 0; i < 384; i++) if (write(fd, chunk, sizeof chunk) != (ssize_t)sizeof chunk) _exit(3);
        fsync(fd); close(fd);
        fd = open("/tmp/cgroup-cache.bin", O_RDONLY); if (fd < 0) _exit(4);
        long sum = 0; while (read(fd, chunk, sizeof chunk) > 0) sum += chunk[0];
        close(fd); _exit(sum == 7 * 384 ? 0 : 5);
    }
    CHECK(waitpid(writer, &status, 0) == writer && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    long long peak = value(CG "/m/memory.peak");
    CHECK(value(CG "/m/memory.current") <= (8 << 20) && field(CG "/m/memory.events", "oom_kill") == 2);
    CHECK(peak > (4 << 20) && peak <= (8 << 20) + (256 << 10));   /* the cache was charged, and held at the limit */
    printf("[64] CGROUP page cache under 8M: peak=%lld file=%lld\n", peak, field(CG "/m/memory.stat", "file"));
    unlink("/tmp/cgroup-cache.bin");
    CHECK(wr(CG "/m/memory.peak", "reset") == 0 && value(CG "/m/memory.peak") == value(CG "/m/memory.current"));
    CHECK(wr(CG "/m/memory.oom.group", "2") == -EINVAL && wr(CG "/m/memory.oom.group", "1") == 0 && value(CG "/m/memory.oom.group") == 1);
    CHECK(wr(CG "/m/memory.high", "max") == 0 && wr(CG "/m/memory.low", "1M") == 0 && wr(CG "/m/memory.min", "0") == 0 && wr(CG "/m/memory.swap.max", "0") == 0);
    CHECK(wr(CG "/m/memory.reclaim", "1M junk") == -EINVAL);
    CHECK(rmdir(CG "/m") == 0);
    puts("[64] CGROUP PASS: memory.max OOM inside the group (outsider intact), memory.current/peak/stat/events, page cache reclaimed within memory.max"); fflush(stdout);
}

/* 7. io.stat and io.max on the boot disk */
static void io(void) {
    char devline[64] = ""; struct stat st;
    REQUIRE(stat("/bin/cgroup64", &st) == 0);
    unsigned major = (unsigned)(st.st_dev >> 8) & 0xFFF, minor = (unsigned)(st.st_dev & 0xFF);
    (void)major; (void)minor;
    REQUIRE(mkdir(CG "/io", 0755) == 0);
    CHECK(wr(CG "/io/io.max", "999:999 rbps=1") == -ENODEV && wr(CG "/io/io.max", "garbage") == -EINVAL);
    CHECK(wr(CG "/io/io.weight", "default 0") == -ERANGE && wr(CG "/io/io.weight", "default 500") == 0);
    pid_t r = fork(); REQUIRE(r >= 0);
    if (!r) {
        enter(CG "/io");
        int fd = open("/proc/sys/vm/drop_caches", O_WRONLY); if (fd >= 0) { if (write(fd, "1", 1) < 0) {} close(fd); }
        fd = open("/bin/kabi64", O_RDONLY); if (fd < 0) _exit(2);
        char buffer[65536]; while (read(fd, buffer, sizeof buffer) > 0) {}
        close(fd); _exit(0);
    }
    int status; waitpid(r, &status, 0); CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    char b[1024]; CHECK(rd(CG "/io/io.stat", b, sizeof b) > 0 && strstr(b, "rbytes=") && strstr(b, "rios="));
    printf("[64] CGROUP io.stat: %s", b);
    if (sscanf(b, "%63s", devline) == 1) {
        char rule[128]; snprintf(rule, sizeof rule, "%s rbps=262144", devline);
        CHECK(wr(CG "/io/io.max", rule) == 0 && contains(CG "/io/io.max", "rbps=262144 wbps=max"));
        pid_t t = fork(); REQUIRE(t >= 0);
        if (!t) {
            enter(CG "/io");
            int fd = open("/proc/sys/vm/drop_caches", O_WRONLY); if (fd >= 0) { if (write(fd, "1", 1) < 0) {} close(fd); }
            fd = open("/bin/kabi2", O_RDONLY); if (fd < 0) _exit(2);
            char buffer[65536]; while (read(fd, buffer, sizeof buffer) > 0) {}
            close(fd); _exit(0);
        }
        uint64_t t0 = now_ns(); waitpid(t, &status, 0); uint64_t took = now_ns() - t0;
        struct stat k; stat("/bin/kabi2", &k);
        printf("[64] CGROUP io.max rbps=256K: read %lld bytes in %llu ms\n", (long long)k.st_size, (unsigned long long)(took / 1000000));
        CHECK(took >= (uint64_t)k.st_size * 1000000000ULL / 262144 / 2);   /* at least half the limited time (one second of budget) */
        snprintf(rule, sizeof rule, "%s rbps=max", devline);
        CHECK(wr(CG "/io/io.max", rule) == 0);
    }
    CHECK(rmdir(CG "/io") == 0);
    puts("[64] CGROUP PASS: io.stat per device, io.max read throttling, io.weight"); fflush(stdout);
}

/* 8. cgroup namespaces, CLONE_INTO_CGROUP */
struct clone_args64 { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup; };
static void namespaces_and_clone(void) {
    REQUIRE(mkdir(CG "/ns", 0755) == 0 && mkdir(CG "/ns/inner", 0755) == 0 && mkdir(CG "/other", 0755) == 0);
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {
        enter(CG "/ns/inner");
        char before[64], after[64];
        if (readlink("/proc/self/ns/cgroup", before, sizeof before) < 0) _exit(2);
        if (syscall(SYS_unshare, CLONE_NEWCGROUP) != 0) _exit(3);
        ssize_t n = readlink("/proc/self/ns/cgroup", after, sizeof after); if (n < 0) _exit(4);
        after[n] = 0;
        if (!strcmp(before, after) || strncmp(after, "cgroup:[", 8)) _exit(5);
        if (!in_group("/proc/self/cgroup", "0::/\n")) _exit(6);
        if (wr(CG "/ns/inner/cgroup.procs", "0") != 0) _exit(7);   /* inside the namespace */
        if (wr(CG "/other/cgroup.procs", "0") != -ENOENT) _exit(8);  /* nsdelegate: outside the namespace */
        if (wr(CG "/ns/inner/cgroup.max.depth", "5") != -EPERM) _exit(9);   /* the namespace root's non-delegatable file */
        if (mkdir(CG "/ns/inner/leaf", 0755) != 0 || wr(CG "/ns/inner/leaf/cgroup.procs", "0") != 0) _exit(10);
        if (!in_group("/proc/self/cgroup", "0::/leaf\n")) _exit(11);
        if (wr(CG "/ns/inner/cgroup.procs", "0") != 0 || rmdir(CG "/ns/inner/leaf") != 0) _exit(12);
        int fd = open("/proc/1/ns/cgroup", O_RDONLY); if (fd < 0) _exit(13);
        if (syscall(SYS_setns, fd, CLONE_NEWCGROUP) != 0) _exit(14);
        if (!in_group("/proc/self/cgroup", "0::/ns/inner\n")) _exit(15);
        _exit(0);
    }
    int status; waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) printf("[64] CGROUP namespace child status %d\n", status);
    /* the parent's view of a process in a namespace rooted below it */
    /* CLONE_INTO_CGROUP */
    int dir = open(CG "/other", O_RDONLY | O_DIRECTORY); REQUIRE(dir >= 0);
    struct clone_args64 args = {.flags = 0x200000000ULL, .exit_signal = SIGCHLD, .cgroup = (uint64_t)dir};
    pid_t c = (pid_t)syscall(SYS_clone3, &args, sizeof args);
    if (c == 0) { _exit(in_group("/proc/self/cgroup", "0::/other\n") ? 0 : 1); }
    CHECK(c > 0 && waitpid(c, &status, 0) == c && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    int notcg = open("/etc", O_RDONLY | O_DIRECTORY); args.cgroup = (uint64_t)notcg;
    CHECK(syscall(SYS_clone3, &args, sizeof args) == -1 && errno == EBADF);
    close(notcg);
    REQUIRE(mkdir(CG "/other/sub", 0755) == 0 && wr(CG "/cgroup.subtree_control", "+pids") == 0 && wr(CG "/other/cgroup.subtree_control", "+pids") == 0);
    args.cgroup = (uint64_t)dir;
    CHECK(syscall(SYS_clone3, &args, sizeof args) == -1 && errno == EBUSY);   /* other has controllers below it */
    CHECK(wr(CG "/other/cgroup.subtree_control", "-pids") == 0);
    REQUIRE(wr(CG "/other/pids.max", "0") == 0);
    CHECK(syscall(SYS_clone3, &args, sizeof args) == -1 && errno == EAGAIN);  /* pids.max inside the target */
    close(dir);
    CHECK(rmdir(CG "/other/sub") == 0 && rmdir(CG "/other") == 0 && rmdir(CG "/ns/inner") == 0 && rmdir(CG "/ns") == 0);
    puts("[64] CGROUP PASS: cgroup namespaces (unshare, setns, /proc/self/cgroup, nsdelegate ENOENT/EPERM), CLONE_INTO_CGROUP (EBADF, EBUSY, EAGAIN)"); fflush(stdout);
}

/* 9. delegation of a subtree to uid 1000 */
static void delegation(void) {
    REQUIRE(mkdir(CG "/user", 0755) == 0 && mkdir(CG "/user/u1000", 0755) == 0 && mkdir(CG "/sys2", 0755) == 0);
    CHECK(chown(CG "/user/u1000", 1000, 1000) == 0);
    CHECK(chown(CG "/user/u1000/cgroup.procs", 1000, 1000) == 0 && chown(CG "/user/u1000/cgroup.subtree_control", 1000, 1000) == 0 &&
          chown(CG "/user/u1000/cgroup.threads", 1000, 1000) == 0);
    struct stat st; CHECK(stat(CG "/user/u1000/cgroup.procs", &st) == 0 && st.st_uid == 1000 && stat(CG "/user/u1000/memory.max", &st) == -1);
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {
        enter(CG "/user/u1000");
        if (setgid(1000) || setuid(1000)) _exit(2);
        if (mkdir(CG "/user/u1000/app", 0755) != 0) _exit(3);
        struct stat s; if (stat(CG "/user/u1000/app/cgroup.procs", &s) || s.st_uid != 1000) _exit(4);   /* created files are the creator's */
        if (wr(CG "/user/u1000/app/cgroup.procs", "0") != 0) _exit(5);       /* common ancestor u1000: its procs is ours */
        if (wr(CG "/user/u1000/cgroup.procs", "0") != 0) _exit(6);
        if (wr(CG "/sys2/cgroup.procs", "0") != -EACCES) _exit(7);           /* not ours */
        if (mkdir(CG "/evil", 0755) != -1 || errno != EACCES) _exit(8);
        if (wr(CG "/user/u1000/cgroup.max.depth", "1") != -EACCES) _exit(9); /* still root's file */
        if (chown(CG "/user/u1000/cgroup.max.depth", 1000, 1000) != -1 || errno != EPERM) _exit(10);
        if (wr(CG "/user/cgroup.procs", "0") != -EACCES) _exit(11);          /* the parent is root's */
        if (wr(CG "/cgroup.procs", "1") != -EACCES) _exit(12);
        if (wr(CG "/user/u1000/app/cgroup.procs", "1") != -EACCES) _exit(13); /* init lives in the root: common ancestor is the root */
        if (wr(CG "/user/u1000/cgroup.subtree_control", "+pids") != -ENOENT && wr(CG "/user/u1000/cgroup.subtree_control", "+pids") != 0) _exit(14);
        if (rmdir(CG "/user/u1000/app") != 0) _exit(15);
        _exit(0);
    }
    int status; waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) printf("[64] CGROUP delegation child status %d\n", status);
    CHECK(rmdir(CG "/user/u1000") == 0 && rmdir(CG "/user") == 0 && rmdir(CG "/sys2") == 0);
    puts("[64] CGROUP PASS: delegation to uid 1000 (owned procs/subtree_control, creator-owned children, common-ancestor rule, EACCES/EPERM outside)"); fflush(stdout);
}

/* 10. threaded mode */
static void* idle_thread(void* arg) { (void)arg; for (;;) pause(); return NULL; }
static void threaded(void) {
    REQUIRE(mkdir(CG "/td", 0755) == 0 && mkdir(CG "/td/t", 0755) == 0);
    CHECK(wr(CG "/td/t/cgroup.type", "threaded") == 0);
    char b[128]; CHECK(rd(CG "/td/cgroup.type", b, sizeof b) > 0 && !strcmp(b, "domain threaded\n"));
    CHECK(rd(CG "/td/t/cgroup.type", b, sizeof b) > 0 && !strcmp(b, "threaded\n"));
    pid_t child = fork(); REQUIRE(child >= 0);
    if (!child) {
        enter(CG "/td");
        pthread_t th; if (pthread_create(&th, NULL, idle_thread, NULL)) _exit(2);
        sleep_ms(50);
        char path[64], tid[32];
        long t = 0; char tb[512];
        /* find the second thread's id */
        for (long id = getpid() + 1; id < getpid() + 64 && !t; id++) { snprintf(path, sizeof path, "/proc/%d/task/%ld/stat", getpid(), id); if (rd(path, tb, sizeof tb) > 0) t = id; }
        if (!t) _exit(3);
        snprintf(tid, sizeof tid, "%ld", t);
        if (wr(CG "/td/t/cgroup.threads", tid) != 0) _exit(4);
        if (wr(CG "/td/t/cgroup.procs", "0") != -EOPNOTSUPP) _exit(5);
        if (!contains(CG "/td/t/cgroup.threads", tid)) _exit(6);
        _exit(0);
    }
    int status; waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) printf("[64] CGROUP threaded child status %d\n", status);
    CHECK(rmdir(CG "/td/t") == 0 && rmdir(CG "/td") == 0);
    puts("[64] CGROUP PASS: threaded cgroups (cgroup.type, cgroup.threads, EOPNOTSUPP for procs)"); fflush(stdout);
}

/* 11. the device controller: BPF_PROG_TYPE_CGROUP_DEVICE programs (what crun and systemd load), verifier, enforcement */
#include <sys/mount.h>
#include <sys/sysmacros.h>
struct insn { uint8_t code, regs; int16_t off; int32_t imm; };
#define I(c, dst, src, o, i) ((struct insn){(c), (uint8_t)((dst) | (src) << 4), (o), (i)})
static int bpf_(int cmd, void* attr, unsigned size) { return (int)syscall(SYS_bpf, cmd, attr, size); }
static int load_prog(const struct insn* p, unsigned n) {
    uint64_t attr[16] = {0}; uint32_t* a = (uint32_t*)attr; a[0] = 15; a[1] = n; attr[1] = (uint64_t)(uintptr_t)p; attr[2] = (uint64_t)(uintptr_t)"GPL";
    return bpf_(5, attr, sizeof attr);
}
static int attach_prog(int cgroup_fd, int prog, unsigned flags, int replace) {
    uint32_t attr[16] = {0}; attr[0] = (uint32_t)cgroup_fd; attr[1] = (uint32_t)prog; attr[2] = 6; attr[3] = flags; attr[4] = (uint32_t)replace;
    return bpf_(8, attr, sizeof attr);
}
static void devices(void) {
    /* crun's program for: allow c 1:3 rwm, allow c 1:5 r, deny everything else */
    const struct insn allow_null[] = {
        I(0x61, 2, 1, 0, 0), I(0x54, 2, 0, 0, 0xFFFF), I(0x61, 3, 1, 0, 0), I(0x74, 3, 0, 0, 16), I(0x61, 4, 1, 4, 0), I(0x61, 5, 1, 8, 0),
        I(0x55, 2, 0, 4, 2), I(0x55, 4, 0, 3, 1), I(0x55, 5, 0, 2, 3), I(0xb7, 0, 0, 0, 1), I(0x95, 0, 0, 0, 0),           /* c 1:3 */
        I(0x55, 2, 0, 7, 2), I(0xbc, 1, 3, 0, 0), I(0x54, 1, 0, 0, 2), I(0x5d, 1, 3, 4, 0), I(0x55, 4, 0, 3, 1),           /* c 1:5 r */
        I(0x55, 5, 0, 2, 5), I(0xb7, 0, 0, 0, 1), I(0x95, 0, 0, 0, 0),
        I(0xb7, 0, 0, 0, 0), I(0x95, 0, 0, 0, 0)};
    const unsigned count = sizeof(allow_null) / sizeof(allow_null[0]);
    const struct insn backward[] = {I(0xb7, 0, 0, 0, 1), I(0x05, 0, 0, -2, 0), I(0x95, 0, 0, 0, 0)};
    const struct insn call[] = {I(0x85, 0, 0, 0, 1), I(0x95, 0, 0, 0, 0)};
    const struct insn store[] = {I(0x62, 10, 0, -8, 0), I(0x95, 0, 0, 0, 0)};
    const struct insn ctx_after_write[] = {I(0xb7, 1, 0, 0, 0), I(0x61, 2, 1, 0, 0), I(0x95, 0, 0, 0, 0)};
    const struct insn no_exit[] = {I(0xb7, 0, 0, 0, 1)};
    CHECK(load_prog(backward, 3) == -1 && errno == EINVAL && load_prog(call, 2) == -1 && errno == EINVAL && load_prog(store, 2) == -1 && errno == EINVAL);
    CHECK(load_prog(ctx_after_write, 3) == -1 && errno == EINVAL && load_prog(no_exit, 1) == -1 && errno == EINVAL);
    {   /* cilium/ebpf's feature probe (runc): a BPF_PROG_TYPE_CGROUP_SKB "r0 = 0; exit" loads; skb programs reading their
         * context do not, and none attaches (no cgroup skb hooks here) */
        const struct insn zero[] = {I(0xb7, 0, 0, 0, 0), I(0x95, 0, 0, 0, 0)};
        const struct insn reads[] = {I(0x61, 2, 1, 0, 0), I(0xb7, 0, 0, 0, 0), I(0x95, 0, 0, 0, 0)};
        uint64_t attr[16] = {0}; uint32_t* a = (uint32_t*)attr; a[0] = 8; a[1] = 2; attr[1] = (uint64_t)(uintptr_t)zero; attr[2] = (uint64_t)(uintptr_t)"MIT";
        int skb = bpf_(5, attr, sizeof attr); CHECK(skb >= 0);
        a[1] = 3; attr[1] = (uint64_t)(uintptr_t)reads; CHECK(bpf_(5, attr, sizeof attr) == -1 && errno == EINVAL);
        int root = open("/sys/fs/cgroup", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        CHECK(root >= 0 && attach_prog(root, skb, 2, 0) == -1 && errno == EINVAL);
        if (root >= 0) close(root);
        if (skb >= 0) close(skb);
    }
    /* the rest of the rejection suite: jumps past the end, a back-edge through a conditional, registers past r10, writes to
     * r10, context offsets outside the 12-byte struct or misaligned, 64-bit immediates, END, oversize programs */
    const struct insn past_end[] = {I(0x55, 2, 0, 5, 0), I(0xb7, 0, 0, 0, 1), I(0x95, 0, 0, 0, 0)};
    const struct insn back_edge[] = {I(0xb7, 0, 0, 0, 1), I(0x55, 0, 0, -2, 0), I(0x95, 0, 0, 0, 0)};
    const struct insn bad_reg[] = {I(0xb7, 11, 0, 0, 1), I(0x95, 0, 0, 0, 0)};
    const struct insn write_r10[] = {I(0xb7, 10, 0, 0, 1), I(0x95, 0, 0, 0, 0)};
    const struct insn ctx_far[] = {I(0x61, 2, 1, 12, 0), I(0xb7, 0, 0, 0, 1), I(0x95, 0, 0, 0, 0)};
    const struct insn ctx_misaligned[] = {I(0x61, 2, 1, 2, 0), I(0xb7, 0, 0, 0, 1), I(0x95, 0, 0, 0, 0)};
    const struct insn ctx_negative[] = {I(0x61, 2, 1, -4, 0), I(0xb7, 0, 0, 0, 1), I(0x95, 0, 0, 0, 0)};
    const struct insn ld_imm64[] = {I(0x18, 0, 0, 0, 1), I(0x00, 0, 0, 0, 0), I(0x95, 0, 0, 0, 0)};
    const struct insn endian[] = {I(0xd4, 0, 0, 0, 16), I(0x95, 0, 0, 0, 0)};
    CHECK(load_prog(past_end, 3) == -1 && errno == EINVAL && load_prog(back_edge, 3) == -1 && errno == EINVAL);
    CHECK(load_prog(bad_reg, 2) == -1 && errno == EINVAL && load_prog(write_r10, 2) == -1 && errno == EINVAL);
    CHECK(load_prog(ctx_far, 3) == -1 && errno == EINVAL && load_prog(ctx_misaligned, 3) == -1 && errno == EINVAL && load_prog(ctx_negative, 3) == -1 && errno == EINVAL);
    CHECK(load_prog(ld_imm64, 3) == -1 && errno == EINVAL && load_prog(endian, 2) == -1 && errno == EINVAL);
    /* reserved fields: ALU off (ISA v4 sdiv/smod/movsx), JMP K with a src register, JMP X with an immediate, EXIT/LDX extras */
    const struct insn alu_off[] = {I(0xb7, 0, 0, 1, 1), I(0x95, 0, 0, 0, 0)};
    const struct insn jmp_k_src[] = {I(0x55, 2, 3, 0, 1), I(0xb7, 0, 0, 0, 1), I(0x95, 0, 0, 0, 0)};
    const struct insn jmp_x_imm[] = {I(0x5d, 2, 3, 0, 1), I(0xb7, 0, 0, 0, 1), I(0x95, 0, 0, 0, 0)};
    const struct insn exit_extra[] = {I(0xb7, 0, 0, 0, 1), I(0x95, 0, 0, 0, 7)};
    const struct insn ldx_imm[] = {I(0x61, 2, 1, 0, 5), I(0xb7, 0, 0, 0, 1), I(0x95, 0, 0, 0, 0)};
    CHECK(load_prog(alu_off, 2) == -1 && errno == EINVAL && load_prog(jmp_k_src, 3) == -1 && errno == EINVAL && load_prog(jmp_x_imm, 3) == -1 && errno == EINVAL);
    CHECK(load_prog(exit_extra, 2) == -1 && errno == EINVAL && load_prog(ldx_imm, 3) == -1 && errno == EINVAL);
    uint64_t oversize[600] = {0}; CHECK(bpf_(5, oversize, 4097) == -1 && errno == E2BIG);
    struct insn* huge = calloc(4097, sizeof(struct insn));
    if (huge) { for (int k = 0; k < 4097; k++) huge[k] = I(0xb7, 0, 0, 0, 1); huge[4096] = I(0x95, 0, 0, 0, 0); CHECK(load_prog(huge, 4097) == -1 && errno == EINVAL); CHECK(load_prog(NULL, 0) == -1 && errno == EINVAL); free(huge); }
    uint64_t other[16] = {0}; ((uint32_t*)other)[0] = 1; ((uint32_t*)other)[1] = 2; other[1] = (uint64_t)(uintptr_t)allow_null;
    CHECK(bpf_(5, other, sizeof other) == -1 && errno == EINVAL);   /* other program types */
    int prog = load_prog(allow_null, count); CHECK(prog >= 0);
    REQUIRE(mkdir(CG "/dev", 0755) == 0);
    int dir = open(CG "/dev", O_RDONLY | O_DIRECTORY | O_CLOEXEC); CHECK(dir >= 0);
    CHECK(attach_prog(dir, prog, 2, 0) == 0 && attach_prog(dir, prog, 2, 0) == -1 && errno == EEXIST);
    uint32_t ids[4] = {0}; uint32_t q[16] = {0}; q[0] = (uint32_t)dir; q[1] = 6; *(uint64_t*)&q[4] = (uint64_t)(uintptr_t)ids; q[6] = 4;
    CHECK(bpf_(16, q, sizeof q) == 0 && q[6] == 1 && ids[0] && q[3] == 2);
    q[6] = 0; *(uint64_t*)&q[4] = 0; CHECK(bpf_(16, q, sizeof q) == 0 && q[6] == 1);
    CHECK(bpf_(16, q, 16) == -1 && errno == EINVAL);   /* too short to hold the answer */
    uint32_t byid[16] = {0}; byid[0] = ids[0]; int again = bpf_(13, byid, sizeof byid); CHECK(again >= 0);
    mkdir("/tmp/devt", 0755); REQUIRE(mount("tmpfs", "/tmp/devt", "tmpfs", 0, NULL) == 0);
    CHECK(mknod("/tmp/devt/zero", S_IFCHR | 0666, makedev(1, 5)) == 0 && mknod("/tmp/devt/full", S_IFCHR | 0666, makedev(1, 9)) == 0);
    pid_t pid = fork();
    if (!pid) {
        char p[32]; snprintf(p, sizeof p, "%d", getpid()); if (wr(CG "/dev/cgroup.procs", p)) _exit(2);
        if (mknod("/tmp/devt/null", S_IFCHR | 0666, makedev(1, 3))) _exit(3);                        /* m allowed for 1:3 */
        if (mknod("/tmp/devt/zero2", S_IFCHR | 0666, makedev(1, 5)) != -1 || errno != EPERM) _exit(4);   /* 1:5 has no m */
        int fd = open("/tmp/devt/null", O_RDWR); if (fd < 0 || write(fd, "x", 1) != 1) _exit(5); close(fd);
        fd = open("/tmp/devt/zero", O_RDONLY); char c = 1; if (fd < 0 || read(fd, &c, 1) != 1 || c) _exit(6); close(fd);
        if (open("/tmp/devt/zero", O_WRONLY) != -1 || errno != EPERM) _exit(7);                      /* 1:5 read only */
        if (open("/tmp/devt/full", O_RDONLY) != -1 || errno != EPERM) _exit(8);                      /* not listed */
        if (mknod("/tmp/devt/w", S_IFCHR, makedev(0, 0))) _exit(9);                                  /* whiteouts are not devices */
        /* the kernel's own nodes are checked as well (sec3): /dev/null 1:3 rw, /dev/zero 1:5 r only, the rest denied */
        fd = open("/dev/null", O_RDWR); if (fd < 0) _exit(10); close(fd);
        fd = open("/dev/zero", O_RDONLY); if (fd < 0) _exit(11); close(fd);
        if (open("/dev/zero", O_RDWR) != -1 || errno != EPERM) _exit(12);
        if (open("/dev/urandom", O_RDONLY) != -1 || errno != EPERM) _exit(13);
        if (open("/dev/kmsg", O_RDONLY) != -1 || errno != EPERM) _exit(14);
        if (open("/dev/tty", O_RDWR) != -1 && errno == 0) _exit(15);
        _exit(0);
    }
    int status; CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (WIFEXITED(status) && WEXITSTATUS(status)) printf("[64] CGROUP devices child exit %d\n", WEXITSTATUS(status));
    int fd = open("/tmp/devt/full", O_RDONLY); CHECK(fd >= 0); if (fd >= 0) close(fd);   /* outside the cgroup: allowed */
    uint32_t det[16] = {0}; det[0] = (uint32_t)dir; det[1] = (uint32_t)again; det[2] = 6;
    CHECK(bpf_(9, det, sizeof det) == 0 && bpf_(9, det, sizeof det) == -1 && errno == ENOENT);
    q[6] = 4; *(uint64_t*)&q[4] = (uint64_t)(uintptr_t)ids; CHECK(bpf_(16, q, sizeof q) == 0 && q[6] == 0);
    CHECK(attach_prog(dir, prog, 2, 0) == 0);   /* a removed cgroup drops its programs */
    close(again); close(prog); close(dir);
    CHECK(umount("/tmp/devt") == 0 && rmdir(CG "/dev") == 0);
    byid[0] = ids[0]; CHECK(bpf_(13, byid, sizeof byid) == -1 && errno == ENOENT);   /* freed with its last reference */
    /* only bit 0 of the result allows (Linux): a program returning 2 denies, 3 allows */
    const struct insn two[] = {I(0xb7, 0, 0, 0, 2), I(0x95, 0, 0, 0, 0)}, three[] = {I(0xb7, 0, 0, 0, 3), I(0x95, 0, 0, 0, 0)};
    REQUIRE(mkdir(CG "/dev2", 0755) == 0); dir = open(CG "/dev2", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int p2 = load_prog(two, 2), p3 = load_prog(three, 2); CHECK(dir >= 0 && p2 >= 0 && p3 >= 0 && attach_prog(dir, p2, 0, 0) == 0);
    for (int round = 0; round < 2; round++) {
        pid = fork();
        if (!pid) {
            char p[32]; snprintf(p, sizeof p, "%d", getpid()); if (wr(CG "/dev2/cgroup.procs", p)) _exit(2);
            int nfd = open("/dev/null", O_RDONLY); _exit(round == 0 ? (nfd == -1 && errno == EPERM ? 0 : 3) : (nfd >= 0 ? 0 : 4));
        }
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        if (!round) CHECK(attach_prog(dir, p3, 0, 0) == 0);   /* without ALLOW_MULTI: replaces the program */
    }
    close(p2); close(p3); close(dir); CHECK(rmdir(CG "/dev2") == 0);
    pid = fork();
    if (!pid) {
        if (setuid(1000)) _exit(2);
        uint32_t idq[16] = {0}; idq[0] = 1; if (bpf_(13, idq, sizeof idq) != -1 || errno != EPERM) _exit(4);   /* GET_FD_BY_ID: CAP_SYS_ADMIN */
        int d2 = open(CG, O_RDONLY | O_DIRECTORY); uint32_t qq[16] = {0}; qq[0] = (uint32_t)d2; qq[1] = 6;
        if (bpf_(16, qq, sizeof qq) != -1 || errno != EPERM) _exit(5);                                   /* QUERY: CAP_NET_ADMIN */
        _exit(load_prog(allow_null, count) == -1 && errno == EPERM ? 0 : 3);
    }
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("[64] CGROUP PASS: device controller (bpf CGROUP_DEVICE: verifier, attach/query/detach/get-by-id, mknod and open enforcement, EPERM unprivileged)"); fflush(stdout);
}

int main(int argc, char** argv) {
    (void)argc; (void)argv;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (getuid() != 0) { puts("[64] CGROUP FAIL: must run as root"); return 1; }
    basics();
    control_and_migration();
    pids();
    freezer();
    cpu();
    cpuset_wake();
    affinity();
    memory();
    io();
    namespaces_and_clone();
    delegation();
    threaded();
    devices();
    wr(CG "/cgroup.subtree_control", "-cpuset -cpu -io -memory -pids");
    char b[256]; rd(CG "/cgroup.subtree_control", b, sizeof b);
    CHECK(!strcmp(b, "\n"));
    if (failures) { printf("[64] CGROUP FAILED: %d checks\n", failures); return 1; }
    puts("[64] CGROUP ALL PASSED: cgroup v2 hierarchy, controllers, namespaces, delegation");
    return 0;
}
