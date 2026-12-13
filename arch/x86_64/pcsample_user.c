/* nexus-pcsample: where do the threads of a process spend their time? (games round; a test and diagnosis helper)
 *
 *   nexus-pcsample PID SECONDS [HZ]
 *
 * Attaches to every thread of PID with ptrace, stops each one HZ times a second (default 50) with SIGSTOP, reads its
 * instruction pointer and lets it run on. At the end, per thread: the mappings of /proc/PID/maps the samples fell
 * into, with the offset inside the mapped file in 64 KiB steps ("[64] PCS tid=T name=N samples=S" and
 * "[64] PCS  count percent file+0xOFFSET"). A thread inside a system call is seen at the instruction after it (libc,
 * ntdll.so, the vDSO). The process is slowed down a little while it is sampled; nothing of it is changed. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_THREADS 96
#define MAX_MAPS 4096
#define MAX_BUCKETS 512
struct map { uint64_t start, end, offset; char path[160]; };
struct bucket { int map; uint64_t page; unsigned count; };
struct thread { pid_t tid; char name[32]; bool attached; unsigned samples, missed; struct bucket buckets[MAX_BUCKETS]; int used; };
static struct map maps[MAX_MAPS]; static int map_count;
static struct thread threads[MAX_THREADS]; static int thread_count;

static void read_maps(pid_t pid) {
    char path[64], line[512]; snprintf(path, sizeof(path), "/proc/%d/maps", (int)pid);
    FILE* f = fopen(path, "r"); if (!f) return;
    map_count = 0;
    while (map_count < MAX_MAPS && fgets(line, sizeof(line), f)) {
        unsigned long long start, end, offset; char perms[8], device[16], name[256] = ""; unsigned long long inode;
        int n = sscanf(line, "%llx-%llx %7s %llx %15s %llu %255[^\n]", &start, &end, perms, &offset, device, &inode, name);
        if (n < 6) continue;
        struct map* m = &maps[map_count++]; m->start = start; m->end = end; m->offset = offset;
        const char* leaf = name; while (*leaf == ' ') leaf++;
        const char* slash = strrchr(leaf, '/'); snprintf(m->path, sizeof(m->path), "%s", *leaf ? (slash ? slash + 1 : leaf) : "(anonymous)");
    }
    fclose(f);
}
static int map_of(uint64_t address) {
    for (int i = 0; i < map_count; i++) if (address >= maps[i].start && address < maps[i].end) return i;
    return -1;
}
static void record(struct thread* t, uint64_t rip) {
    int m = map_of(rip); uint64_t page = m < 0 ? rip >> 16 : (rip - maps[m].start + maps[m].offset) >> 16;
    t->samples++;
    for (int i = 0; i < t->used; i++) if (t->buckets[i].map == m && t->buckets[i].page == page) { t->buckets[i].count++; return; }
    if (t->used < MAX_BUCKETS) t->buckets[t->used++] = (struct bucket){m, page, 1};
}
/* Wait until the thread is in the stop our SIGSTOP made; other signals it stops with go on to it. */
static bool wait_stop(pid_t tid) {
    for (int tries = 0; tries < 64; tries++) {
        int status = 0; pid_t got = waitpid(tid, &status, __WALL);
        if (got < 0) { if (errno == EINTR) continue; return false; }
        if (!WIFSTOPPED(status)) return false;                      /* it ended */
        if (WSTOPSIG(status) == SIGSTOP) return true;
        ptrace(PTRACE_CONT, tid, NULL, (void*)(long)WSTOPSIG(status));
    }
    return false;
}
static int by_count(const void* a, const void* b) { return (int)((const struct bucket*)b)->count - (int)((const struct bucket*)a)->count; }

int main(int argc, char** argv) {
    pid_t pid = 0; int seconds = 0, hz = 50; bool own = false;
    if (argc >= 7 && !strcmp(argv[1], "-e") && !strcmp(argv[5], "--")) {   /* -e DELAY SECONDS HZ -- PROGRAM ARGS... */
        int delay = atoi(argv[2]); seconds = atoi(argv[3]); hz = atoi(argv[4]); own = true;
        pid = fork(); if (pid < 0) { perror("fork"); return 1; }
        if (!pid) { execv(argv[6], argv + 6); perror(argv[6]); _exit(127); }
        printf("[64] PCS started pid=%d, sampling in %d s\n", (int)pid, delay); fflush(stdout);
        for (int waited = 0; waited < delay; waited++) { sleep(1); if (waitpid(pid, NULL, WNOHANG) == pid) { printf("[64] PCS the program ended before sampling\n"); return 1; } }
    } else if (argc >= 3) { pid = atoi(argv[1]); seconds = atoi(argv[2]); if (argc > 3) hz = atoi(argv[3]); }
    else { fprintf(stderr, "usage: nexus-pcsample PID SECONDS [HZ]\n       nexus-pcsample -e DELAY SECONDS HZ -- PROGRAM ARGS...   (starts the program: a tracer may only attach to its own descendants)\n"); return 2; }
    if (pid <= 0 || seconds <= 0 || hz <= 0 || hz > 1000) return 2;
    char path[64]; snprintf(path, sizeof(path), "/proc/%d/task", (int)pid);
    DIR* d = opendir(path); if (!d) { perror(path); return 1; }
    struct dirent* e;
    while ((e = readdir(d)) && thread_count < MAX_THREADS) {
        pid_t tid = atoi(e->d_name); if (tid <= 0) continue;
        struct thread* t = &threads[thread_count++]; memset(t, 0, sizeof(*t)); t->tid = tid;
        char comm[96]; snprintf(comm, sizeof(comm), "/proc/%d/task/%d/comm", (int)pid, (int)tid);
        FILE* f = fopen(comm, "r"); if (f) { if (fgets(t->name, sizeof(t->name), f)) t->name[strcspn(t->name, "\n")] = 0; fclose(f); }
    }
    closedir(d);
    for (int i = 0; i < thread_count; i++) {
        struct thread* t = &threads[i];
        if (ptrace(PTRACE_ATTACH, t->tid, NULL, NULL)) { printf("[64] PCS tid=%d name=%s attach errno=%d\n", (int)t->tid, t->name, errno); continue; }
        if (!wait_stop(t->tid)) { printf("[64] PCS tid=%d name=%s no attach stop\n", (int)t->tid, t->name); continue; }
        t->attached = true; ptrace(PTRACE_CONT, t->tid, NULL, NULL);
    }
    read_maps(pid);
    struct timespec pause = {0, 1000000000L / hz};
    for (long n = 0; n < (long)seconds * hz; n++) {
        for (int i = 0; i < thread_count; i++) {
            struct thread* t = &threads[i]; if (!t->attached) continue;
            if (syscall(SYS_tgkill, pid, t->tid, SIGSTOP)) { t->attached = false; continue; }
            if (!wait_stop(t->tid)) { t->attached = false; continue; }
            errno = 0; long rip = ptrace(PTRACE_PEEKUSER, t->tid, (void*)offsetof(struct user, regs.rip), NULL);
            if (errno) t->missed++; else record(t, (uint64_t)rip);
            ptrace(PTRACE_CONT, t->tid, NULL, NULL);
        }
        nanosleep(&pause, NULL);
    }
    read_maps(pid);   /* libraries loaded meanwhile */
    for (int i = 0; i < thread_count; i++) if (threads[i].attached) ptrace(PTRACE_DETACH, threads[i].tid, NULL, NULL);
    for (int i = 0; i < thread_count; i++) {
        struct thread* t = &threads[i];
        printf("[64] PCS tid=%d name=%s samples=%u missed=%u\n", (int)t->tid, t->name, t->samples, t->missed);
        qsort(t->buckets, (size_t)t->used, sizeof(*t->buckets), by_count);
        for (int k = 0; k < t->used && k < 14; k++) {
            struct bucket* b = &t->buckets[k]; if (b->count * 100 < t->samples * 2 && k > 3) break;
            if (b->map >= 0) printf("[64] PCS   %5u %3u%% %s+0x%llx\n", b->count, b->count * 100 / (t->samples ? t->samples : 1), maps[b->map].path, (unsigned long long)b->page << 16);
            else printf("[64] PCS   %5u %3u%% (unmapped 0x%llx)\n", b->count, b->count * 100 / (t->samples ? t->samples : 1), (unsigned long long)b->page << 16);
        }
    }
    printf("[64] PCS DONE\n"); fflush(stdout);
    if (own) { int status = 0; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {} return WIFEXITED(status) ? WEXITSTATUS(status) : 1; }
    return 0;
}
