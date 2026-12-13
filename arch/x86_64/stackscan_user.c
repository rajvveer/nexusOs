/* nexus-stackscan: where does every thread of a process stand, and through which code did it get there?
 * A diagnosis helper for a program that hangs without saying anything (a Windows program under Wine has no
 * debugger here that could tell).
 *
 *   nexus-stackscan PID [WORDS]          every thread, stopped with ptrace (the caller must be allowed to: an
 *                                        ancestor of PID, or CAP_SYS_PTRACE - Yama's ptrace_scope)
 *   nexus-stackscan --tid PID TID [WORDS]   one unix thread of PID only, stopped with ptrace
 *   nexus-stackscan --peek PID LIBRARY VADDR...   the pthread mutexes at those addresses of LIBRARY (relative to its
 *                                        load base): lock word, owner thread and what that thread is called; then
 *                                        every thread of the process with its state. Who holds the lock the others
 *                                        wait for?
 *   nexus-stackscan --teb PID [WORDS]    a Wine process, through /proc/PID/mem only (same user is enough): the thread
 *                                        blocks (TEB) of its Windows threads are found in its memory, and each holds
 *                                        the registers Wine saved when the thread entered its last system call - for
 *                                        a thread that waits, that is where it waits
 *
 * WORDS (default 2048) 8-byte words of each stack are searched for values that point into executable mappings of the
 * process: those are (mostly) the return addresses of the calls the thread is in, innermost first. Every hit is
 * printed as the mapped file (or "anon@START" for memory without a file: a Windows DLL that Wine could not map from
 * its file) and the offset in that file - lead tooling on the host turns the offsets into names with the symbol and
 * export tables of the files.
 *   STACKSCAN thread TID NAME pc=FILE+0xOFFSET sp=0x...
 *   STACKSCAN   [index] FILE+0xOFFSET
 * Nothing in the process is changed. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_MAPS 16384
struct map { uint64_t start, end, offset; int exec, write; char path[120]; };
static struct map maps[MAX_MAPS]; static int map_count;

static void read_maps(pid_t pid) {
    char path[64], line[512]; snprintf(path, sizeof(path), "/proc/%d/maps", (int)pid);
    FILE* f = fopen(path, "r"); if (!f) { perror(path); return; }
    while (map_count < MAX_MAPS && fgets(line, sizeof(line), f)) {
        unsigned long long start, end, offset; char perms[8] = "", name[256] = ""; int consumed = 0;
        if (sscanf(line, "%llx-%llx %7s %llx %*s %*s %n", &start, &end, perms, &offset, &consumed) < 4) continue;
        if (consumed) { strncpy(name, line + consumed, sizeof(name) - 1); name[strcspn(name, "\n")] = 0; }
        struct map* m = &maps[map_count++];
        m->start = start; m->end = end; m->offset = offset; m->exec = perms[2] == 'x'; m->write = perms[1] == 'w';
        const char* base = strrchr(name, '/'); base = base ? base + 1 : name;
        snprintf(m->path, sizeof(m->path), "%s", base);
    }
    fclose(f);
}
static const struct map* find_map(uint64_t address) {
    int low = 0, high = map_count - 1;                 /* /proc/PID/maps is sorted by address */
    while (low <= high) {
        int mid = (low + high) / 2;
        if (address < maps[mid].start) high = mid - 1; else if (address >= maps[mid].end) low = mid + 1; else return &maps[mid];
    }
    return NULL;
}
static void place(char* out, size_t size, uint64_t address) {
    const struct map* m = find_map(address);
    if (!m) snprintf(out, size, "?0x%llx", (unsigned long long)address);
    else if (m->path[0] && m->path[0] != '[') snprintf(out, size, "%s+0x%llx", m->path, (unsigned long long)(address - m->start + m->offset));
    else snprintf(out, size, "anon@%llx+0x%llx", (unsigned long long)m->start, (unsigned long long)(address - m->start));
}
static void scan(const uint64_t* stack, int have) {
    char where[200]; int printed = 0; uint64_t last = 0;
    for (int i = 0; i < have && printed < 72; i++) {
        const struct map* m = find_map(stack[i]);
        if (!m || !m->exec || stack[i] == last) continue;
        place(where, sizeof(where), stack[i]); printf("STACKSCAN   [%d] %s\n", i, where); printed++; last = stack[i];
    }
}

/* Bytes that can be read from descriptor `fd` of process `pid` right now, or -errno. */
static int unread(pid_t pid, int fd) {
    char path[64]; int available = 0;
    if (fd < 0) return -1;
    snprintf(path, sizeof(path), "/proc/%d/fd/%d", (int)pid, fd);
    int mine = open(path, O_RDONLY | O_NONBLOCK);
    if (mine < 0) return -errno;
    if (ioctl(mine, FIONREAD, &available)) available = -errno;
    close(mine);
    return available;
}
/* Wine 10 on x86-64 (dlls/ntdll/unix/signal_x86_64.c): TEB.NtTib.Self at 0x30, StackBase 0x08, ClientId 0x40/0x48;
 * amd64_thread_data in TEB.GdiTebBatch (0x2f0) with syscall_frame at 0x328; in the frame rax 0x00, rip 0x70,
 * rsp 0x88, rbp 0x98. TEBs sit at the start of 64 KiB blocks. */
static int scan_tebs(pid_t pid, int memory, uint64_t* stack, int words) {
    int threads = 0;
    for (int i = 0; i < map_count; i++) {
        const struct map* m = &maps[i];
        if (!m->write || m->exec || (m->path[0] && m->path[0] != '[')) continue;
        for (uint64_t at = (m->start + 0xFFFF) & ~0xFFFFULL; at + 0x400 <= m->end; at += 0x10000) {
            uint64_t teb[0x78]; uint64_t frame[0x17];
            if (pread(memory, teb, sizeof(teb), (off_t)at) != (ssize_t)sizeof(teb)) continue;
            if (teb[0x30 / 8] != at || !teb[0x08 / 8] || teb[0x08 / 8] <= teb[0x10 / 8]) continue;      /* Self, StackBase > StackLimit */
            uint64_t frame_at = teb[0x328 / 8], tid = teb[0x48 / 8], owner = teb[0x40 / 8];
            if (!frame_at || pread(memory, frame, sizeof(frame), (off_t)frame_at) != (ssize_t)sizeof(frame)) {
                printf("STACKSCAN thread %04llx teb=%llx (process %04llx) has no readable syscall frame\n", (unsigned long long)tid, (unsigned long long)at, (unsigned long long)owner); continue;
            }
            uint64_t rip = frame[0x70 / 8], rsp = frame[0x88 / 8], rbp = frame[0x98 / 8];
            char where[200]; place(where, sizeof(where), rip);
            printf("STACKSCAN thread %04llx win pc=%s sp=0x%llx bp=0x%llx rax=0x%llx teb=%llx\n", (unsigned long long)tid, where,
                   (unsigned long long)rsp, (unsigned long long)rbp, (unsigned long long)frame[0], (unsigned long long)at);
            {
                int request = (int)(uint32_t)teb[0x378 / 8], reply = (int)(teb[0x378 / 8] >> 32), wait0 = (int)(uint32_t)teb[0x380 / 8], wait1 = (int)(teb[0x380 / 8] >> 32);
                printf("STACKSCAN   fds request=%d reply=%d wait=%d,%d unread: request=%d reply=%d wait=%d\n", request, reply, wait0, wait1, unread(pid, request), unread(pid, reply), unread(pid, wait0));
            }
            uint64_t top = teb[0x08 / 8]; int want = words;
            if (rsp >= teb[0x10 / 8] - 0x100000 && rsp < top && (top - rsp) / 8 < (uint64_t)want) want = (int)((top - rsp) / 8);
            ssize_t got = pread(memory, stack, (size_t)want * 8, (off_t)rsp);
            if (got > 0) scan(stack, (int)(got / 8));
            threads++;
        }
    }
    (void)pid;
    return threads;
}

static void thread_name(pid_t pid, long tid, char* name, size_t size) {
    char path[96]; snprintf(path, sizeof(path), "/proc/%d/task/%ld/comm", (int)pid, tid); snprintf(name, size, "?");
    FILE* f = fopen(path, "r"); if (f) { if (fgets(name, (int)size, f)) name[strcspn(name, "\n")] = 0; fclose(f); }
}
static int peek(pid_t pid, const char* library, int count, char** addresses) {
    char path[96], name[64]; uint64_t base = 0; int have = 0;
    read_maps(pid);
    for (int i = 0; i < map_count && !have; i++) if (!strcmp(maps[i].path, library) && !maps[i].offset) { base = maps[i].start; have = 1; }
    snprintf(path, sizeof(path), "/proc/%d/mem", (int)pid);
    int memory = open(path, O_RDONLY);
    printf("STACKSCAN peek process %d %s base=0x%llx mem=%s\n", (int)pid, library, (unsigned long long)base, memory >= 0 ? "open" : "closed");
    if (!have || memory < 0) return 1;
    for (int i = 0; i < count; i++) {
        uint64_t at = strtoull(addresses[i], NULL, 16); int32_t words[10];
        if (pread(memory, words, sizeof(words), (off_t)(base + at)) != (ssize_t)sizeof(words)) { printf("STACKSCAN mutex %llx unreadable\n", (unsigned long long)at); continue; }
        thread_name(pid, words[2], name, sizeof(name));
        printf("STACKSCAN mutex %llx lock=%d count=%d owner=%d (%s) nusers=%d kind=%d\n", (unsigned long long)at, words[0], words[1], words[2], words[2] ? name : "-", words[3], words[4]);
    }
    snprintf(path, sizeof(path), "/proc/%d/task", (int)pid);
    DIR* dir = opendir(path); struct dirent* entry;
    while (dir && (entry = readdir(dir))) {
        long tid = atol(entry->d_name); if (tid <= 0) continue;
        char stat[512] = "", state = '?'; unsigned long utime = 0, stime = 0;
        thread_name(pid, tid, name, sizeof(name));
        snprintf(path, sizeof(path), "/proc/%d/task/%ld/stat", (int)pid, tid);
        FILE* f = fopen(path, "r");
        if (f) { if (fgets(stat, sizeof(stat), f)) { char* close = strrchr(stat, ')'); if (close) sscanf(close + 1, " %c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &state, &utime, &stime); } fclose(f); }
        printf("STACKSCAN task %ld %c ticks=%lu %s\n", tid, state, utime + stime, name);
    }
    if (dir) closedir(dir);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 5 && !strcmp(argv[1], "--peek")) return peek((pid_t)atoi(argv[2]), argv[3], argc - 4, argv + 4);
    int teb_mode = argc > 1 && !strcmp(argv[1], "--teb");
    pid_t only = 0;
    if (argc >= 4 && !strcmp(argv[1], "--tid")) { only = (pid_t)atoi(argv[3]); argv[3] = argv[2]; argv += 2; argc -= 2; }   /* now: PID [WORDS] */
    if (argc < 2 + teb_mode) { fprintf(stderr, "usage: nexus-stackscan [--teb] PID [WORDS] | --tid PID TID [WORDS] | --peek PID LIBRARY VADDR...\n"); return 64; }
    pid_t pid = (pid_t)atoi(argv[1 + teb_mode]); int words = argc > 2 + teb_mode ? atoi(argv[2 + teb_mode]) : 2048;
    if (words < 16) words = 16;
    if (words > 16384) words = 16384;
    read_maps(pid);
    char path[96]; snprintf(path, sizeof(path), "/proc/%d/mem", (int)pid);
    int memory = open(path, O_RDONLY);
    uint64_t* stack = malloc((size_t)words * 8); if (!stack) return 1;
    printf("STACKSCAN process %d maps=%d mem=%s%s\n", (int)pid, map_count, memory >= 0 ? "open" : "closed", teb_mode ? " (Wine thread blocks)" : "");
    if (teb_mode) {
        if (memory < 0) { printf("STACKSCAN cannot read /proc/%d/mem: %s\n", (int)pid, strerror(errno)); return 1; }
        printf("STACKSCAN done threads=%d\n", scan_tebs(pid, memory, stack, words)); return 0;
    }
    snprintf(path, sizeof(path), "/proc/%d/task", (int)pid);
    DIR* dir = opendir(path); if (!dir) { perror(path); return 1; }
    struct dirent* entry; int threads = 0;
    while ((entry = readdir(dir))) {
        pid_t tid = (pid_t)atoi(entry->d_name); if (tid <= 0 || (only && tid != only)) continue;
        char name[32] = "?"; snprintf(path, sizeof(path), "/proc/%d/task/%d/comm", (int)pid, (int)tid);
        FILE* f = fopen(path, "r"); if (f) { if (fgets(name, sizeof(name), f)) name[strcspn(name, "\n")] = 0; fclose(f); }
        for (char* c = name; *c; c++) if (*c == ' ') *c = '_';
        if (ptrace(PTRACE_ATTACH, tid, 0, 0) == -1) { printf("STACKSCAN thread %d %s attach failed: %s\n", (int)tid, name, strerror(errno)); continue; }
        int status = 0, stopped = 0;
        for (int tries = 0; tries < 8; tries++) {
            pid_t got = wait4(tid, &status, __WALL, NULL);
            if (got == -1 && errno == EINTR) continue;
            if (got != tid || !WIFSTOPPED(status)) break;
            if (WSTOPSIG(status) == SIGSTOP) { stopped = 1; break; }
            ptrace(PTRACE_CONT, tid, 0, (void*)(long)WSTOPSIG(status));       /* another signal first: pass it on */
        }
        if (!stopped) { printf("STACKSCAN thread %d %s did not stop (status 0x%x)\n", (int)tid, name, status); ptrace(PTRACE_DETACH, tid, 0, 0); continue; }
        errno = 0;
        uint64_t rip = (uint64_t)ptrace(PTRACE_PEEKUSER, tid, (void*)(16 * 8), 0), rsp = (uint64_t)ptrace(PTRACE_PEEKUSER, tid, (void*)(19 * 8), 0);
        uint64_t rbp = (uint64_t)ptrace(PTRACE_PEEKUSER, tid, (void*)(4 * 8), 0);
        char where[200]; place(where, sizeof(where), rip);
        printf("STACKSCAN thread %d %s pc=%s sp=0x%llx bp=0x%llx\n", (int)tid, name, where, (unsigned long long)rsp, (unsigned long long)rbp);
        printf("STACKSCAN   syscall=%ld rax=%ld (rdi=0x%llx rsi=0x%llx rdx=0x%llx)\n", ptrace(PTRACE_PEEKUSER, tid, (void*)(15 * 8), 0), ptrace(PTRACE_PEEKUSER, tid, (void*)(10 * 8), 0),
               (unsigned long long)ptrace(PTRACE_PEEKUSER, tid, (void*)(14 * 8), 0), (unsigned long long)ptrace(PTRACE_PEEKUSER, tid, (void*)(13 * 8), 0),
               (unsigned long long)ptrace(PTRACE_PEEKUSER, tid, (void*)(12 * 8), 0));
        int have = 0;
        if (memory >= 0) { ssize_t got = pread(memory, stack, (size_t)words * 8, (off_t)rsp); if (got > 0) have = (int)(got / 8); }
        if (!have) for (; have < words && have < 512; have++) {
            errno = 0; long word = ptrace(PTRACE_PEEKDATA, tid, (void*)(rsp + (uint64_t)have * 8), 0);
            if (errno) break;
            stack[have] = (uint64_t)word;
        }
        scan(stack, have);
        ptrace(PTRACE_DETACH, tid, 0, 0); threads++;
    }
    closedir(dir);
    printf("STACKSCAN done threads=%d\n", threads);
    return 0;
}
