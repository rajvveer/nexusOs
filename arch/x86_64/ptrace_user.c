/* ptrace(2) campaign (app3b, wave 3b): tests/test_x64_ptrace.py, kernel campaign /nexus/test-ptrace, /bin/ptrace64 run
 * as root (children drop to uid 1000 for the refusals). Every case runs in its own tracer process with a time limit.
 *   traceme-exec   TRACEME, GETSIGINFO, SETOPTIONS, PTRACE_EVENT_EXEC + GETEVENTMSG, PTRACE_EVENT_EXIT (status), exit
 *   legacy-exec    the post-exec SIGTRAP without TRACEEXEC
 *   syscall        PTRACE_SYSCALL entry/exit stops (SIGTRAP|0x80, rax -ENOSYS at entry), GET_SYSCALL_INFO, a call
 *                  changed at its entry stop (getppid -> getpid) and one skipped (orig_rax -1, rax 1234)
 *   breakpoint     int3 through POKETEXT on read-only text (SIGTRAP SI_KERNEL, rip = bp + 1), the file and a fresh
 *                  exec of it still see the original byte (private copy, page cache untouched), SINGLESTEP x3
 *                  (TRAP_TRACE), SETREGS rip back, the child finishes with the right value
 *   hwbreak        u_debugreg: kernel address EINVAL (CVE-2018-1000199), I/O breakpoint EINVAL, an execute breakpoint
 *                  and a write watchpoint fire (TRAP_HWBKPT, DR6 bits), PEEKUSER reads back DR0
 *   movss          CVE-2018-8897: a read watchpoint on the MOV SS operand, then int3 and syscall right after it
 *   events         TRACEFORK/TRACECLONE: EVENT_FORK/EVENT_CLONE with the new ids, both new tasks auto-attached
 *                  (SIGSTOP), their exits reported to the tracer
 *   seize          SEIZE without a stop, INTERRUPT (EVENT_STOP), SIGSTOP signal stop, group stop as EVENT_STOP,
 *                  LISTEN, SIGCONT notification trap, the SIGCONT signal stop, DETACH
 *   kill / ignored PTRACE_KILL (WTERMSIG 9); a SIG_IGN'd signal still stops a traced thread (LTP ptrace01/05)
 *   exitkill       PTRACE_O_EXITKILL: the tracee dies with its tracer
 *   threads        ATTACH to every thread of a running process (/proc/PID/task), stops via __WALL, GETREGS, DETACH
 *   sigmask        GETSIGMASK/SETSIGMASK (SIGKILL never blockable), PEEKSIGINFO of the shared queue
 *   regs           GETREGS/SETREGS (a register the child then sees), SETREGS validation (EIO), GETFPREGS/SETFPREGS,
 *                  GETREGSET NT_PRSTATUS/NT_PRFPREG/NT_X86_XSTATE (XCR0 at byte 464)
 *   sec-*          uid 1000: no attach/SEIZE/proc mem write to a root process, to a non-dumpable own child
 *                  (PR_SET_DUMPABLE 0), to a process that dropped root (setuid 0 -> 1000, as Aurora's privdrop), to
 *                  pid 1; Yama: no attach to a non-descendant until it allows it (PR_SET_PTRACER_ANY); a set-user-ID
 *                  root program exec'd under ptrace runs without the privilege (control: untraced it gains euid 0). */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { P_TRACEME = 0, P_PEEKTEXT = 1, P_PEEKUSER = 3, P_POKETEXT = 4, P_POKEUSER = 6, P_CONT = 7, P_KILL = 8, P_SINGLESTEP = 9,
       P_GETREGS = 12, P_SETREGS = 13, P_GETFPREGS = 14, P_SETFPREGS = 15, P_ATTACH = 16, P_DETACH = 17, P_SYSCALL = 24,
       P_SETOPTIONS = 0x4200, P_GETEVENTMSG = 0x4201, P_GETSIGINFO = 0x4202, P_GETREGSET = 0x4204, P_SEIZE = 0x4206,
       P_INTERRUPT = 0x4207, P_LISTEN = 0x4208, P_GET_SYSCALL_INFO = 0x420E };
enum { O_SYSGOOD = 1, O_FORK = 2, O_CLONE = 8, O_EXEC = 0x10, O_EXIT = 0x40, O_EXITKILL = 0x100000 };
enum { E_FORK = 1, E_CLONE = 3, E_EXEC = 4, E_EXIT = 6, E_STOP = 128 };
#define PT(req, pid, addr, data) syscall(SYS_ptrace, (long)(req), (long)(pid), (long)(addr), (long)(data))
#define DR(n) (offsetof(struct user, u_debugreg) + (n) * sizeof(long))
#define FAILIF(cond, ...) do { if (cond) { printf("[64] PTRACE   detail: " __VA_ARGS__); printf("\n"); return 1; } } while (0)

static int failures;
static const char* self = "/bin/ptrace64";

static int wait_one(pid_t pid, int* status) {   /* a stop or exit of pid (any thread: __WALL) */
    for (;;) {
        pid_t r = waitpid(pid, status, __WALL);
        if (r >= 0 || errno != EINTR) return r;
    }
}
static int stopsig(int st) { return WIFSTOPPED(st) ? WSTOPSIG(st) : -1; }
static int event(int st) { return WIFSTOPPED(st) ? (st >> 16) & 0xFF : -1; }
static long getsi(pid_t pid, siginfo_t* si) { memset(si, 0, sizeof(*si)); return PT(P_GETSIGINFO, pid, 0, si); }

/* ---- targets (exec'd or forked) ---- */
static __attribute__((noinline)) int bp_target(int x) { __asm__ volatile(""); return x * 3 + 1; }
static __attribute__((noinline)) int hw_target(int x) { __asm__ volatile(""); return x + 1; }
static volatile long watched;
static volatile short ssval;
static void* thread_sleeper(void* arg) { (void)arg; for (;;) { struct timespec t = {0, 20000000}; nanosleep(&t, NULL); } return NULL; }
static void* thread_quick(void* arg) { return arg; }
static void sleeper_loop(void) { for (int i = 0; i < 3000; i++) { struct timespec t = {0, 10000000}; nanosleep(&t, NULL); } _exit(0); }
static void drop_to(uid_t uid) { if (setresgid(uid, uid, uid) || setresuid(uid, uid, uid)) _exit(97); }
/* an ordinary process of that user: the uid change left it non-dumpable (as on Linux); a login's programs are exec'd
 * and dumpable again - PR_SET_DUMPABLE 1 stands in for that exec */
static void as_user(uid_t uid) { drop_to(uid); prctl(PR_SET_DUMPABLE, 1, 0, 0, 0); }

/* ---- cases (each runs in its own tracer process) ---- */
static int case_traceme_exec(void) {
    pid_t c = fork();
    if (!c) { PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP); execl(self, "ptrace64", "7", (char*)NULL); _exit(99); }
    int st; siginfo_t si;
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop %x", st);
    FAILIF(getsi(c, &si) || si.si_signo != SIGSTOP, "GETSIGINFO %d signo %d", errno, si.si_signo);
    {   /* /proc/PID/status: State t (tracing stop), TracerPid = us */
        char path[64], text[2048]; snprintf(path, sizeof(path), "/proc/%d/status", (int)c);
        int fd = open(path, O_RDONLY); ssize_t n = fd >= 0 ? read(fd, text, sizeof(text) - 1) : -1; if (fd >= 0) close(fd);
        text[n > 0 ? n : 0] = 0; char want[64]; snprintf(want, sizeof(want), "TracerPid:\t%d\n", (int)getpid());
        FAILIF(!strstr(text, "State:\tt (tracing stop)") || !strstr(text, want), "/proc status of the tracee: %.200s", text);
    }
    FAILIF(PT(P_SETOPTIONS, c, 0, O_SYSGOOD | O_EXEC | O_EXIT), "SETOPTIONS errno %d", errno);
    FAILIF(PT(P_SETOPTIONS, c, 0, 0x80000000L) != -1 || errno != EINVAL, "SETOPTIONS bad option accepted");
    FAILIF(PT(P_SETOPTIONS, c, 0, O_SYSGOOD | O_EXEC | O_EXIT), "SETOPTIONS again");
    PT(P_CONT, c, 0, 0);
    unsigned long msg = 0;
    FAILIF(wait_one(c, &st) != c || st >> 8 != (SIGTRAP | E_EXEC << 8), "exec event status %x", st);
    FAILIF(PT(P_GETEVENTMSG, c, 0, &msg) || msg != (unsigned long)c, "exec message %lu", msg);
    FAILIF(getsi(c, &si) || si.si_signo != SIGTRAP || si.si_code != (SIGTRAP | E_EXEC << 8), "exec siginfo code %x", si.si_code);
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || st >> 8 != (SIGTRAP | E_EXIT << 8), "exit event status %x", st);
    FAILIF(PT(P_GETEVENTMSG, c, 0, &msg) || msg != 7 << 8, "exit message %lx", msg);
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 7, "final status %x", st);
    return 0;
}
static int case_legacy_exec(void) {
    pid_t c = fork();
    if (!c) { PT(P_TRACEME, 0, 0, 0); execl(self, "ptrace64", "7", (char*)NULL); _exit(99); }
    int st; siginfo_t si;
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGTRAP || event(st), "post-exec stop %x", st);
    FAILIF(getsi(c, &si) || si.si_signo != SIGTRAP, "siginfo");
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 7, "final %x", st);
    return 0;
}
static int case_syscall(void) {
    pid_t c = fork();
    if (!c) {
        PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP);
        long a = syscall(SYS_getppid), b = syscall(SYS_getuid);
        _exit(a == getpid() && b == 1234 ? 0 : 3);
    }
    int st; FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop %x", st);
    PT(P_SETOPTIONS, c, 0, O_SYSGOOD);
    int entries = 0, exits = 0, changed = 0, skipped = 0, getpid_rval = 0, info_ok = 1; long pending = -1;
    for (;;) {
        PT(P_SYSCALL, c, 0, 0);
        if (wait_one(c, &st) != c) return 1;
        if (WIFEXITED(st)) break;
        if (stopsig(st) != (SIGTRAP | 0x80)) continue;   /* other stops (none expected) */
        struct user_regs_struct r; PT(P_GETREGS, c, 0, &r);
        unsigned char info[88]; memset(info, 0, sizeof(info));
        long size = PT(P_GET_SYSCALL_INFO, c, sizeof(info), info);
        if (*(uint32_t*)(info + 4) != 0xC000003E || (info[0] != 1 && info[0] != 2)) info_ok = 0;
        if (info[0] == 1) {
            entries++;
            if (size != 80 || (long)r.rax != -ENOSYS || *(uint64_t*)(info + 24) != r.orig_rax) info_ok = 0;
            if (r.orig_rax == SYS_getppid) { r.orig_rax = SYS_getpid; PT(P_SETREGS, c, 0, &r); changed = 1; pending = SYS_getpid; }
            else if (r.orig_rax == SYS_getuid) { r.orig_rax = (unsigned long)-1; r.rax = 1234; PT(P_SETREGS, c, 0, &r); skipped = 1; }
        } else {
            exits++;
            if (size != 33) info_ok = 0;
            if (pending == SYS_getpid && r.orig_rax == SYS_getpid) { getpid_rval = *(int64_t*)(info + 24) == c; pending = -1; }
        }
    }
    FAILIF(WEXITSTATUS(st) != 0, "child saw a=%s b=%s (exit %d)", changed ? "changed" : "-", skipped ? "skipped" : "-", WEXITSTATUS(st));
    FAILIF(!changed || !skipped || !getpid_rval || !info_ok || entries < 3 || entries < exits - 1 || exits < 2,
           "entries %d exits %d changed %d skipped %d rval %d info %d", entries, exits, changed, skipped, getpid_rval, info_ok);
    printf("[64] PTRACE   syscall stops: %d entries, %d exits\n", entries, exits);
    return 0;
}
static long file_offset_of(uintptr_t address) {   /* /proc/self/maps: the file offset of this program's address */
    FILE* f = fopen("/proc/self/maps", "r"); if (!f) return -1;
    char line[512]; long result = -1;
    while (fgets(line, sizeof(line), f)) {
        unsigned long lo, hi, off; char perms[8];
        if (sscanf(line, "%lx-%lx %7s %lx", &lo, &hi, perms, &off) == 4 && address >= lo && address < hi && strstr(line, "ptrace64")) { result = (long)(address - lo + off); break; }
    }
    fclose(f); return result;
}
static int case_breakpoint(void) {
    pid_t c = fork();
    if (!c) { PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP); int v = bp_target(13); _exit(v == 40 ? 0 : 4); }
    int st; siginfo_t si; struct user_regs_struct r;
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    uintptr_t a = (uintptr_t)bp_target;
    errno = 0; long orig = 0; FAILIF(PT(P_PEEKTEXT, c, a, &orig), "PEEKTEXT errno %d", errno);
    FAILIF(PT(P_POKETEXT, c, a, (orig & ~0xFFL) | 0xCC), "POKETEXT errno %d", errno);
    long now = 0; PT(P_PEEKTEXT, c, a, &now);
    FAILIF((now & 0xFF) != 0xCC, "breakpoint not in the child's text");
    FAILIF(*(volatile unsigned char*)bp_target == 0xCC, "the tracer's own text changed");
    long off = file_offset_of(a); unsigned char byte = 0;
    int fd = open(self, O_RDONLY); FAILIF(fd < 0 || off < 0 || pread(fd, &byte, 1, off) != 1, "file read (off %ld)", off); close(fd);
    FAILIF(byte == 0xCC || byte != (orig & 0xFF), "the page cache got the breakpoint (file byte %x)", byte);
    pid_t fresh = fork();
    if (!fresh) { execl(self, "ptrace64", "b", (char*)NULL); _exit(99); }
    int fst; waitpid(fresh, &fst, 0);
    FAILIF(!WIFEXITED(fst) || WEXITSTATUS(fst) != 0, "a fresh exec sees the breakpoint (status %x)", fst);
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGTRAP, "no breakpoint stop (%x)", st);
    FAILIF(getsi(c, &si) || si.si_code != 0x80, "int3 si_code %x (want SI_KERNEL)", si.si_code);
    PT(P_GETREGS, c, 0, &r);
    FAILIF(r.rip != a + 1, "rip %llx want %lx", (unsigned long long)r.rip, (unsigned long)a + 1);
    PT(P_POKETEXT, c, a, orig); r.rip = a; FAILIF(PT(P_SETREGS, c, 0, &r), "SETREGS rip");
    unsigned long long last = r.rip;
    for (int i = 0; i < 3; i++) {
        PT(P_SINGLESTEP, c, 0, 0);
        FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGTRAP, "step %d status %x", i, st);
        FAILIF(getsi(c, &si) || si.si_code != 2, "step %d si_code %x (want TRAP_TRACE)", i, si.si_code);
        PT(P_GETREGS, c, 0, &r);
        FAILIF(r.rip == last || (r.eflags & 0x100), "step %d rip %llx tf %llx", i, (unsigned long long)r.rip, (unsigned long long)(r.eflags & 0x100));
        last = r.rip;
    }
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st), "child after the breakpoint: %x", st);
    return 0;
}
static int case_hwbreak(void) {
    pid_t c = fork();
    if (!c) { PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP); int v = hw_target(1); watched = 42; _exit(v == 2 && watched == 42 ? 0 : 6); }
    int st; siginfo_t si; struct user_regs_struct r; long v = 0;
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    FAILIF(PT(P_POKEUSER, c, DR(0), 0xFFFF800000000000UL) != -1 || errno != EINVAL, "kernel-address DR0 accepted (errno %d)", errno);
    FAILIF(PT(P_POKEUSER, c, DR(0), (uintptr_t)hw_target), "DR0 errno %d", errno);
    FAILIF(PT(P_POKEUSER, c, DR(7), 1 | 2 << 16) != -1 || errno != EINVAL, "I/O breakpoint accepted");
    FAILIF(PT(P_POKEUSER, c, DR(1), (uintptr_t)&watched), "DR1");
    FAILIF(PT(P_POKEUSER, c, DR(7), 1 | 1 << 2 | 1UL << 20 | 2UL << 22), "DR7 errno %d", errno);
    FAILIF(PT(P_PEEKUSER, c, DR(0), &v) || v != (long)(uintptr_t)hw_target, "PEEKUSER DR0 %lx", v);
    FAILIF(PT(P_POKEUSER, c, DR(0), 0xFFFFFFFFFFFFFFFFUL) != -1 || errno != EINVAL, "enabled DR0 moved to a kernel address");
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGTRAP, "no execute breakpoint (%x)", st);
    FAILIF(getsi(c, &si) || si.si_code != 4, "execute breakpoint si_code %x", si.si_code);
    PT(P_GETREGS, c, 0, &r); PT(P_PEEKUSER, c, DR(6), &v);
    FAILIF(r.rip != (uintptr_t)hw_target || !(v & 1), "rip %llx dr6 %lx", (unsigned long long)r.rip, v);
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGTRAP, "no watchpoint (%x)", st);
    FAILIF(getsi(c, &si) || si.si_code != 4, "watchpoint si_code %x", si.si_code);
    PT(P_PEEKUSER, c, DR(6), &v); FAILIF(!(v & 2), "dr6 %lx", v);
    PT(P_POKEUSER, c, DR(7), 0); PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st), "child after the breakpoints: %x", st);
    return 0;
}
static int case_movss(void) {
    pid_t c = fork();
    if (!c) {
        PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP);
        __asm__ volatile("mov %%ss, %0\n\tmov %0, %%ss\n\tint3" : "+m"(ssval));
        long rv; __asm__ volatile("mov %%ss, %1\n\tmov %1, %%ss\n\tsyscall" : "=a"(rv), "+m"(ssval) : "a"((long)SYS_getpid) : "rcx", "r11", "memory");
        _exit(rv == getpid() ? 0 : 8);
    }
    int st; FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    FAILIF(PT(P_POKEUSER, c, DR(0), (uintptr_t)&ssval), "DR0");
    FAILIF(PT(P_POKEUSER, c, DR(7), 1 | 3 << 16 | 1 << 18), "DR7 read/write 2 bytes errno %d", errno);
    int traps = 0;
    for (;;) {
        PT(P_CONT, c, 0, 0);
        if (wait_one(c, &st) != c) return 1;
        if (WIFEXITED(st) || WIFSIGNALED(st)) break;
        if (stopsig(st) == SIGTRAP) traps++;
        FAILIF(traps > 20, "trap loop");
    }
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "child status %x after %d traps", st, traps);
    printf("[64] PTRACE   MOV SS + int3 / syscall with a watchpoint on the operand: %d traps, kernel alive\n", traps);
    return 0;
}
static int case_events(void) {
    pid_t c = fork();
    if (!c) {
        PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP);
        pid_t g = fork(); if (!g) _exit(5);
        int gs; waitpid(g, &gs, 0);
        pthread_t t; pthread_create(&t, NULL, thread_quick, NULL); pthread_join(t, NULL);
        _exit(WIFEXITED(gs) && WEXITSTATUS(gs) == 5 ? 0 : 9);
    }
    int st; FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    PT(P_SETOPTIONS, c, 0, O_FORK | O_CLONE);
    PT(P_CONT, c, 0, 0);
    unsigned long forked = 0, cloned = 0; int fork_stop = 0, clone_stop = 0, g_exit = 0, nstopped = 0; pid_t stopped[8], exited[8]; int nexited = 0, exitcode[8];
    for (int n = 0; n < 50; n++) {   /* a new task's first stop may come before or after its parent's event */
        pid_t who = wait_one(-1, &st); if (who < 0) break;
        if (who == c && (WIFEXITED(st) || WIFSIGNALED(st))) break;
        if (who == c && event(st) == E_FORK) PT(P_GETEVENTMSG, c, 0, &forked);
        else if (who == c && event(st) == E_CLONE) PT(P_GETEVENTMSG, c, 0, &cloned);
        else if (who != c && WIFSTOPPED(st) && stopsig(st) == SIGSTOP) { if (nstopped < 8) stopped[nstopped++] = who; }
        else if (who != c && (WIFEXITED(st) || WIFSIGNALED(st))) { if (nexited < 8) { exited[nexited] = who; exitcode[nexited++] = WIFEXITED(st) ? WEXITSTATUS(st) : -1; } continue; }
        PT(P_CONT, who, 0, 0);
    }
    for (int i = 0; i < nstopped; i++) { if ((unsigned long)stopped[i] == forked) fork_stop = 1; if ((unsigned long)stopped[i] == cloned) clone_stop = 1; }
    for (int i = 0; i < nexited; i++) if ((unsigned long)exited[i] == forked && exitcode[i] == 5) g_exit = 1;
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "child status %x", st);
    FAILIF(!forked || !cloned || !fork_stop || !clone_stop || !g_exit, "fork %lu clone %lu stops %d/%d grandchild exit %d", forked, cloned, fork_stop, clone_stop, g_exit);
    return 0;
}
static int case_seize(void) {
    pid_t c = fork();
    if (!c) sleeper_loop();
    int st; siginfo_t si;
    FAILIF(PT(P_SEIZE, c, 0, O_SYSGOOD), "SEIZE errno %d", errno);
    FAILIF(waitpid(c, &st, __WALL | WNOHANG) != 0, "SEIZE stopped the tracee");
    FAILIF(PT(P_INTERRUPT, c, 0, 0), "INTERRUPT errno %d", errno);
    FAILIF(wait_one(c, &st) != c || event(st) != E_STOP || stopsig(st) != SIGTRAP, "interrupt stop %x", st);
    FAILIF(getsi(c, &si) || si.si_code != (SIGTRAP | E_STOP << 8), "interrupt siginfo %x", si.si_code);
    PT(P_CONT, c, 0, 0);
    kill(c, SIGSTOP);
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP || event(st), "SIGSTOP signal stop %x", st);
    PT(P_CONT, c, 0, SIGSTOP);
    FAILIF(wait_one(c, &st) != c || event(st) != E_STOP || stopsig(st) != SIGSTOP, "group stop %x", st);
    FAILIF(PT(P_LISTEN, c, 0, 0), "LISTEN errno %d", errno);
    usleep(100000);
    FAILIF(waitpid(c, &st, __WALL | WNOHANG) != 0, "a report while listening");
    kill(c, SIGCONT);
    FAILIF(wait_one(c, &st) != c || event(st) != E_STOP || stopsig(st) != SIGTRAP, "SIGCONT notification %x", st);
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGCONT, "SIGCONT signal stop %x", st);
    FAILIF(PT(P_DETACH, c, 0, 0), "DETACH");
    usleep(50000); kill(c, SIGKILL); waitpid(c, &st, 0);
    FAILIF(!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL, "after detach %x", st);
    return 0;
}
static int case_kill(void) {
    pid_t c = fork();
    if (!c) { PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP); sleeper_loop(); }
    int st; FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    FAILIF(PT(P_KILL, c, 0, 0), "KILL errno %d", errno);
    FAILIF(wait_one(c, &st) != c || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL, "status %x", st);
    return 0;
}
static int case_ignored(void) {
    pid_t c = fork();
    if (!c) { signal(SIGUSR2, SIG_IGN); PT(P_TRACEME, 0, 0, 0); kill(getpid(), SIGUSR2); kill(getpid(), SIGCHLD); _exit(1); }
    int st;
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGUSR2, "ignored SIGUSR2 did not stop the tracee (%x)", st);
    PT(P_CONT, c, 0, SIGUSR2);
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGCHLD, "default-ignored SIGCHLD did not stop it (%x)", st);
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 1, "status %x", st);
    return 0;
}
static int case_exitkill(void) {
    pid_t s = fork();
    if (!s) sleeper_loop();
    pid_t m = fork();
    if (!m) { if (PT(P_SEIZE, s, 0, O_EXITKILL)) _exit(2); _exit(0); }
    int st; waitpid(m, &st, 0);
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "the middle tracer could not SEIZE (%x)", st);
    for (int i = 0; i < 100 && waitpid(s, &st, WNOHANG) == 0; i++) usleep(50000);
    FAILIF(!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL, "tracee survived its EXITKILL tracer (%x)", st);
    return 0;
}
static int case_threads(void) {
    int pipefd[2]; if (pipe(pipefd)) return 1;
    pid_t t = fork();
    if (!t) { pthread_t a, b; pthread_create(&a, NULL, thread_sleeper, NULL); pthread_create(&b, NULL, thread_sleeper, NULL); if (write(pipefd[1], "r", 1) != 1) _exit(3); sleeper_loop(); }
    char ready; if (read(pipefd[0], &ready, 1) != 1) return 1;
    char path[64]; snprintf(path, sizeof(path), "/proc/%d/task", (int)t);
    DIR* d = opendir(path); FAILIF(!d, "no %s", path);
    pid_t tids[16]; int n = 0; struct dirent* e;
    while ((e = readdir(d)) && n < 16) if (e->d_name[0] != '.') tids[n++] = atoi(e->d_name);
    closedir(d);
    FAILIF(n != 3, "%d threads listed", n);
    for (int i = 0; i < n; i++) FAILIF(PT(P_ATTACH, tids[i], 0, 0), "ATTACH %d errno %d", tids[i], errno);
    for (int i = 0; i < n; i++) {
        int st; FAILIF(wait_one(tids[i], &st) != tids[i] || stopsig(st) != SIGSTOP, "thread %d stop %x", tids[i], st);
        struct user_regs_struct r; FAILIF(PT(P_GETREGS, tids[i], 0, &r) || !r.rip, "thread %d GETREGS", tids[i]);
    }
    for (int i = 0; i < n; i++) FAILIF(PT(P_DETACH, tids[i], 0, 0), "DETACH %d", tids[i]);
    usleep(50000); kill(t, SIGKILL); int st; waitpid(t, &st, 0);
    printf("[64] PTRACE   attached to %d threads of a running process\n", n);
    return 0;
}
static int case_regs(void) {
    pid_t c = fork();
    if (!c) {
        PT(P_TRACEME, 0, 0, 0);
        long value = 0;
        __asm__ volatile("mov $0, %%r12\n\tmov %1, %%eax\n\tmov %2, %%edi\n\tmov %3, %%esi\n\tsyscall\n\tmov %%r12, %0"
                         : "=r"(value) : "i"(SYS_kill), "r"(getpid()), "i"(SIGSTOP) : "rax", "rdi", "rsi", "rcx", "r11", "r12", "memory");
        _exit(value == 0x1234 ? 0 : 10);
    }
    int st; FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    struct user_regs_struct r; FAILIF(PT(P_GETREGS, c, 0, &r), "GETREGS");
    FAILIF(r.cs != 0x33 || r.ss != 0x2b, "cs %llx ss %llx", (unsigned long long)r.cs, (unsigned long long)r.ss);
    struct user_regs_struct bad = r; bad.cs = 0x10;
    FAILIF(PT(P_SETREGS, c, 0, &bad) != -1 || errno != EIO, "kernel CS accepted");
    bad = r; bad.rip = 0xFFFF800000001000ULL;
    FAILIF(PT(P_SETREGS, c, 0, &bad) != -1 || errno != EIO, "kernel RIP accepted");
    r.r12 = 0x1234; FAILIF(PT(P_SETREGS, c, 0, &r), "SETREGS");
    long word = 0; FAILIF(PT(P_PEEKUSER, c, offsetof(struct user_regs_struct, r12), &word) || word != 0x1234, "PEEKUSER r12 %lx", word);
    struct user_fpregs_struct fp; FAILIF(PT(P_GETFPREGS, c, 0, &fp) || PT(P_SETFPREGS, c, 0, &fp), "GET/SETFPREGS errno %d", errno);
    struct user_regs_struct rs; struct iovec io = {&rs, sizeof(rs)};
    FAILIF(PT(P_GETREGSET, c, 1, &io) || io.iov_len != sizeof(rs) || rs.r12 != 0x1234, "NT_PRSTATUS len %zu", io.iov_len);
    unsigned char fx[512]; io.iov_base = fx; io.iov_len = sizeof(fx);
    FAILIF(PT(P_GETREGSET, c, 2, &io) || io.iov_len != 512, "NT_PRFPREG");
    static unsigned char xs[4096]; io.iov_base = xs; io.iov_len = sizeof(xs);
    if (PT(P_GETREGSET, c, 0x202, &io) == 0) {
        uint64_t xcr0 = *(uint64_t*)(xs + 464);
        FAILIF(io.iov_len < 576 || !(xcr0 & 3), "NT_X86_XSTATE len %zu xcr0 %llx", io.iov_len, (unsigned long long)xcr0);
        printf("[64] PTRACE   NT_X86_XSTATE %zu bytes, XCR0 %llx\n", io.iov_len, (unsigned long long)xcr0);
    } else FAILIF(errno != EINVAL, "NT_X86_XSTATE errno %d", errno);
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st), "the child did not see r12 (%x)", st);
    return 0;
}
static int case_sigmask(void) {   /* PTRACE_GETSIGMASK / SETSIGMASK / PEEKSIGINFO (CRIU's view of a stopped tracee) */
    pid_t c = fork();
    if (!c) {
        sigset_t set; sigemptyset(&set); sigaddset(&set, SIGUSR1); sigprocmask(SIG_BLOCK, &set, NULL);
        PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP);
        sigset_t now; sigprocmask(SIG_BLOCK, NULL, &now);
        _exit(sigismember(&now, SIGUSR2) && sigismember(&now, SIGUSR1) && !sigismember(&now, SIGKILL) ? 0 : 12);
    }
    int st; FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    uint64_t mask = 0; FAILIF(PT(0x420A, c, 8, &mask) || !(mask & 1ULL << (SIGUSR1 - 1)), "GETSIGMASK %llx errno %d", (unsigned long long)mask, errno);
    FAILIF(PT(0x420A, c, 4, &mask) != -1 || errno != EINVAL, "GETSIGMASK with a bad size accepted");
    uint64_t want = mask | 1ULL << (SIGUSR2 - 1) | 1ULL << (SIGKILL - 1);
    FAILIF(PT(0x420B, c, 8, &want), "SETSIGMASK errno %d", errno);
    kill(c, SIGUSR1);   /* blocked: stays queued (process-directed: the shared queue) */
    struct { uint64_t off; uint32_t flags; int32_t nr; } args = {0, 1, 4}; siginfo_t si[4]; memset(si, 0, sizeof(si));
    long n = PT(0x4209, c, &args, si);
    FAILIF(n != 1 || si[0].si_signo != SIGUSR1, "PEEKSIGINFO shared n=%ld signo %d errno %d", n, si[0].si_signo, errno);
    args.flags = 0; FAILIF(PT(0x4209, c, &args, si) != 0, "PEEKSIGINFO private not empty");
    args.flags = 2; FAILIF(PT(0x4209, c, &args, si) != -1 || errno != EINVAL, "PEEKSIGINFO bad flag accepted");
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st), "child's mask after SETSIGMASK (%x)", st);
    return 0;
}
/* ---- refusals: uid 1000 ---- */
static int case_sec_root_target(void) {
    pid_t rt = fork(); if (!rt) sleeper_loop();   /* stays root */
    pid_t u = fork();
    if (!u) {
        as_user(1000);
        if (PT(P_ATTACH, rt, 0, 0) != -1 || errno != EPERM) _exit(20);
        if (PT(P_SEIZE, rt, 0, 0) != -1 || errno != EPERM) _exit(21);
        char path[64]; snprintf(path, sizeof(path), "/proc/%d/mem", (int)rt);
        int fd = open(path, O_RDWR); if (fd >= 0 || errno != EACCES) _exit(22);
        if (PT(P_ATTACH, 1, 0, 0) != -1 || (errno != EPERM && errno != ESRCH)) _exit(23);   /* pid 1 (root) */
        _exit(0);
    }
    int st; waitpid(u, &st, 0); kill(rt, SIGKILL); waitpid(rt, NULL, 0);
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "uid 1000 got into a root process (step %d)", WEXITSTATUS(st));
    return 0;
}
static int case_sec_nondumpable(void) {
    pid_t u = fork();
    if (!u) {
        as_user(1000);
        int sync[2]; if (pipe(sync)) _exit(30);
        pid_t c1 = fork(); if (!c1) { prctl(PR_SET_DUMPABLE, 0, 0, 0, 0); if (write(sync[1], "x", 1) != 1) _exit(1); sleeper_loop(); }
        pid_t c2 = fork(); if (!c2) sleeper_loop();
        char x; if (read(sync[0], &x, 1) != 1) _exit(31);
        int bad = PT(P_ATTACH, c1, 0, 0) != -1 || errno != EPERM;
        int good = PT(P_ATTACH, c2, 0, 0) == 0;
        int st; if (good) { waitpid(c2, &st, __WALL); PT(P_DETACH, c2, 0, 0); }
        kill(c1, SIGKILL); kill(c2, SIGKILL); waitpid(c1, NULL, 0); waitpid(c2, NULL, 0);
        _exit(bad ? 32 : good ? 0 : 33);
    }
    int st; waitpid(u, &st, 0);
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "non-dumpable child / control (%d)", WEXITSTATUS(st));
    return 0;
}
static int case_sec_privdrop(void) {   /* root -> uid 1000 (Aurora's root phase drops this way): not dumpable afterwards */
    int sync[2]; if (pipe(sync)) return 1;
    pid_t d = fork();
    if (!d) { drop_to(1000); prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0); if (write(sync[1], "x", 1) != 1) _exit(1); sleeper_loop(); }
    char x; if (read(sync[0], &x, 1) != 1) return 1;
    pid_t a = fork();   /* a uid 1000 attacker that Yama would let in (PR_SET_PTRACER_ANY): the dumpable rule must refuse */
    if (!a) { as_user(1000); if (PT(P_ATTACH, d, 0, 0) != -1) _exit(41); _exit(errno == EPERM ? 0 : 42); }
    int st; waitpid(a, &st, 0);
    kill(d, SIGKILL); waitpid(d, NULL, 0);
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "a process that dropped root could be traced by uid 1000 (%d)", WEXITSTATUS(st));
    return 0;
}
static int case_sec_yama(void) {
    int sync[2]; if (pipe(sync)) return 1;
    pid_t v = fork();
    if (!v) { as_user(1000); char x; if (read(sync[0], &x, 1) != 1) _exit(1); prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0); sleeper_loop(); }
    pid_t u = fork();
    if (!u) {
        as_user(1000);
        if (PT(P_ATTACH, v, 0, 0) != -1 || errno != EPERM) _exit(50);   /* not a descendant (ptrace_scope 1) */
        _exit(0);
    }
    int st; waitpid(u, &st, 0);
    if (write(sync[1], "x", 1) != 1) return 1;
    usleep(100000);
    int st2 = 0; pid_t u2 = fork();
    if (!u2) { as_user(1000); if (PT(P_ATTACH, v, 0, 0)) _exit(51); int s; waitpid(v, &s, __WALL); PT(P_DETACH, v, 0, 0); _exit(0); }
    waitpid(u2, &st2, 0);
    kill(v, SIGKILL); waitpid(v, NULL, 0);
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "Yama: a non-descendant was traced (%d)", WEXITSTATUS(st));
    FAILIF(!WIFEXITED(st2) || WEXITSTATUS(st2), "Yama: PR_SET_PTRACER_ANY did not allow it (%d)", WEXITSTATUS(st2));
    return 0;
}
static volatile sig_atomic_t chld_seen;
static void on_chld(int sig) { (void)sig; chld_seen = 1; }
static int case_sigsuspend(void) {   /* gdb's linux-nat waits in sigsuspend for SIGCHLD: a ptrace stop must wake it */
    sigset_t block, old, none; sigemptyset(&block); sigaddset(&block, SIGCHLD); sigemptyset(&none);
    struct sigaction sa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = on_chld; sigaction(SIGCHLD, &sa, NULL);
    sigprocmask(SIG_BLOCK, &block, &old); chld_seen = 0;
    pid_t c = fork();
    if (!c) { sigprocmask(SIG_SETMASK, &old, NULL); PT(P_TRACEME, 0, 0, 0); usleep(200000); raise(SIGUSR1); _exit(4); }
    alarm(10); sigsuspend(&none); alarm(60);   /* returns once the handler ran (SIGALRM would kill the case) */
    int seen = chld_seen, st = 0;
    pid_t w = waitpid(c, &st, WNOHANG | __WALL);
    sigprocmask(SIG_SETMASK, &old, NULL); signal(SIGCHLD, SIG_DFL);
    FAILIF(!seen, "sigsuspend returned without SIGCHLD");
    FAILIF(w != c || stopsig(st) != SIGUSR1, "no ptrace stop to collect after the SIGCHLD (%d %x)", (int)w, st);
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 4, "status %x", st);
    return 0;
}
static int case_attach_exec(void) {   /* root -> uid 1000 (setpriv) then exec: the new image is dumpable again */
    pid_t v = fork();
    if (!v) { drop_to(1000); execl(self, self, "s", (char*)NULL); _exit(96); }
    usleep(300000);
    int st2 = 0; pid_t u = fork();
    if (!u) {
        as_user(1000);
        if (PT(P_SEIZE, v, 0, 0)) _exit(60);
        if (PT(P_INTERRUPT, v, 0, 0)) _exit(61);
        int s; if (waitpid(v, &s, __WALL) != v || !WIFSTOPPED(s) || (s >> 16) != 0x80) _exit(62);   /* EVENT_STOP */
        long rip = 0; if (PT(P_PEEKUSER, v, offsetof(struct user_regs_struct, rip), &rip) || !rip) _exit(63);   /* the raw call stores at data */
        if (PT(P_DETACH, v, 0, 0)) _exit(64);
        _exit(0);
    }
    waitpid(u, &st2, 0);
    usleep(100000);
    int alive = waitpid(v, NULL, WNOHANG) == 0;
    kill(v, SIGKILL); waitpid(v, NULL, 0);
    FAILIF(!WIFEXITED(st2) || WEXITSTATUS(st2), "uid 1000 could not trace its own exec'd process (%d)", WEXITSTATUS(st2));
    FAILIF(!alive, "the tracee died after the detach");
    return 0;
}
static int case_sec_setuid_exec(void) {
    mkdir("/tmp", 0777); mkdir("/tmp/ptsuid", 0755);
    if (mount("tmpfs", "/tmp/ptsuid", "tmpfs", 0, "mode=0755")) { printf("[64] PTRACE   (no tmpfs for a set-user-ID file: errno %d)\n", errno); return 0; }
    int ok = 1;
    { int in = open(self, O_RDONLY), out = open("/tmp/ptsuid/ptrace64", O_WRONLY | O_CREAT | O_TRUNC, 0755); char buf[65536]; ssize_t n;
      if (in < 0 || out < 0) ok = 0; else while ((n = read(in, buf, sizeof(buf))) > 0) if (write(out, buf, (size_t)n) != n) ok = 0;
      if (in >= 0) close(in); if (out >= 0) close(out); }
    if (!ok || chown("/tmp/ptsuid/ptrace64", 0, 0) || chmod("/tmp/ptsuid/ptrace64", 04755)) { umount("/tmp/ptsuid"); FAILIF(1, "set-user-ID copy"); }
    int control = -1, traced = -1;
    pid_t u = fork();
    if (!u) {   /* uid 1000: untraced the set-user-ID exec gains euid 0, traced it does not */
        as_user(1000);
        pid_t g = fork(); if (!g) { execl("/tmp/ptsuid/ptrace64", "ptrace64", "e", (char*)NULL); _exit(99); }
        int s; waitpid(g, &s, 0); int c1 = WIFEXITED(s) ? WEXITSTATUS(s) : 98;
        g = fork(); if (!g) { PT(P_TRACEME, 0, 0, 0); execl("/tmp/ptsuid/ptrace64", "ptrace64", "e", (char*)NULL); _exit(99); }
        waitpid(g, &s, 0);   /* the post-exec SIGTRAP */
        PT(P_CONT, g, 0, 0); waitpid(g, &s, 0); int c2 = WIFEXITED(s) ? WEXITSTATUS(s) : 98;
        _exit(c1 * 16 + (c2 & 15));
    }
    int st; waitpid(u, &st, 0); umount("/tmp/ptsuid");
    if (WIFEXITED(st)) { control = WEXITSTATUS(st) / 16; traced = WEXITSTATUS(st) % 16; }
    FAILIF(control != 10 || traced != 11, "set-user-ID exec: untraced euid0=%d (want 10), traced %d (want 11: no privilege)", control, traced);
    return 0;
}

struct test_case { const char* name; int (*run)(void); };
static const struct test_case cases[] = {
    {"traceme-exec", case_traceme_exec}, {"legacy-exec", case_legacy_exec}, {"syscall", case_syscall}, {"breakpoint", case_breakpoint},
    {"hwbreak", case_hwbreak}, {"movss", case_movss}, {"events", case_events}, {"seize", case_seize}, {"kill", case_kill},
    {"ignored", case_ignored}, {"exitkill", case_exitkill}, {"threads", case_threads}, {"regs", case_regs}, {"sigmask", case_sigmask},
    {"sec-root-target", case_sec_root_target}, {"sec-nondumpable", case_sec_nondumpable}, {"sec-privdrop", case_sec_privdrop},
    {"sec-yama", case_sec_yama}, {"sec-setuid-exec", case_sec_setuid_exec},
    {"sigsuspend", case_sigsuspend}, {"attach-exec", case_attach_exec},
};

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char* mode = argc > 1 ? argv[1] : "0";
    if (!strcmp(mode, "7")) return 7;                                                 /* exec target */
    if (!strcmp(mode, "b")) return *(volatile unsigned char*)bp_target == 0xCC ? 5 : 0;   /* a fresh exec's text */
    if (!strcmp(mode, "e")) return geteuid() == 0 ? 10 : 11;
    if (!strcmp(mode, "s")) { prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0); sleeper_loop(); }   /* attach target */                          /* set-user-ID probe */
    const char* only = argc > 2 ? argv[2] : NULL;
    int passed = 0;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        if (only && !strstr(only, cases[i].name)) continue;
        pid_t p = fork();
        if (!p) { alarm(60); _exit(cases[i].run() ? 1 : 0); }
        int st = 0; pid_t r = -1;
        for (int t = 0; t < 1300 && (r = waitpid(p, &st, WNOHANG)) == 0; t++) usleep(50000);
        if (r == 0) { kill(p, SIGKILL); waitpid(p, &st, 0); }
        bool ok = r == p && WIFEXITED(st) && WEXITSTATUS(st) == 0;
        printf("[64] PTRACE %s %s%s\n", cases[i].name, ok ? "PASS" : "FAIL", r == 0 ? " (timeout)" : WIFSIGNALED(st) ? " (killed by a signal)" : "");
        if (ok) passed++; else failures++;
    }
    while (waitpid(-1, NULL, WNOHANG) > 0) { }
    printf("[64] PTRACE %s: %d passed, %d failed\n", failures ? "CAMPAIGN FAILED" : "ALL PASSED", passed, failures);
    return failures ? 1 : 0;
}
