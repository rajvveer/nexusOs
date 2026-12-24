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
 *   step-syscall   SINGLESTEP over system calls: one TRAP_TRACE stop per instruction, the call's result in place; a
 *                  child forked while its parent is stepped is not stepped itself
 *   seccomp-trace  SECCOMP_RET_TRACE: PTRACE_EVENT_SECCOMP with the filter's data, the call let through, changed (and
 *                  filtered again), skipped; ENOSYS without a tracer that asked for the event
 *   exec-traced    after an exec the thread is still traced as before (a default-ignored signal stops it); an exec from
 *                  a second thread: EVENT_EXEC under the leader's id, its message the thread's former id
 *   vfork          the child of a vfork is resumed, ends and is collected while its parent is still in the event stop;
 *                  VFORK_DONE names it all the same
 *   kill-entry     a thread killed at a system call entry stop or a seccomp stop (SIGKILL, EXITKILL) does not make the call
 *   asleep         INTERRUPT of a thread asleep in a system call (nanosleep, poll, read, futexes, wait4, sigsuspend): it stops
 *                  at once, and the call goes on as if nothing had happened - no EINTR, a timed one with its old deadline;
 *                  with PTRACE_SYSCALL the next stop is the entry of the same call (strace -p); attach + detach and
 *                  SIGSTOP + SIGCONT leave timed sleeps alone too. INTERRUPT during another stop: one more stop after it; in
 *                  a traced call: the exit stop, and the call goes on after CONT or DETACH
 *   thread-parent  TRACEME of a child forked by a second thread: that thread is the tracer (Go's debugger)
 *   storm          attach, wait, PEEKUSER, detach and at once the same again, while signals arrive (Wine's server does
 *                  it for every GetThreadContext): no attach is lost, the target is never left stopped
 *   early-end      detach before the attach's stop, and a tracer that exits right after its attach: the target runs on
 *   races          system calls of the tracer whose user pages come from the disk while another thread of the tracer
 *                  kills and collects the tracee
 *   auxv           /proc/PID/auxv is the vector the program got; not readable for another user
 *   hangup         a process group that is orphaned gets SIGHUP and SIGCONT for its stopped members from the exit that cut its
 *                  last tie to the session, and from no other exit (a debugger's stopped child, some other child ends)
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
#include <sys/vfs.h>
#include <poll.h>
#include <sched.h>
#include <sys/user.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <time.h>
#include <unistd.h>

enum { P_TRACEME = 0, P_PEEKTEXT = 1, P_PEEKUSER = 3, P_POKETEXT = 4, P_POKEUSER = 6, P_CONT = 7, P_KILL = 8, P_SINGLESTEP = 9,
       P_GETREGS = 12, P_SETREGS = 13, P_GETFPREGS = 14, P_SETFPREGS = 15, P_ATTACH = 16, P_DETACH = 17, P_SYSCALL = 24,
       P_SETOPTIONS = 0x4200, P_GETEVENTMSG = 0x4201, P_GETSIGINFO = 0x4202, P_GETREGSET = 0x4204, P_SETREGSET = 0x4205, P_SEIZE = 0x4206,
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
    struct user_fpregs_struct odd = fp; odd.mxcsr = 0xFFFFFFFFU; odd.mxcr_mask = 0xFFFFFFFFU;   /* reserved MXCSR bits fault in the kernel's restore */
    FAILIF(PT(P_SETFPREGS, c, 0, &odd) != -1 || errno != EINVAL, "reserved MXCSR bits accepted");
    struct user_regs_struct rs; struct iovec io = {&rs, sizeof(rs)};
    FAILIF(PT(P_GETREGSET, c, 1, &io) || io.iov_len != sizeof(rs) || rs.r12 != 0x1234, "NT_PRSTATUS len %zu", io.iov_len);
    unsigned char fx[512]; io.iov_base = fx; io.iov_len = sizeof(fx);
    FAILIF(PT(P_GETREGSET, c, 2, &io) || io.iov_len != 512, "NT_PRFPREG");
    static unsigned char xs[4096]; io.iov_base = xs; io.iov_len = sizeof(xs);
    if (PT(P_GETREGSET, c, 0x202, &io) == 0) {
        uint64_t xcr0 = *(uint64_t*)(xs + 464);
        FAILIF(io.iov_len < 576 || !(xcr0 & 3), "NT_X86_XSTATE len %zu xcr0 %llx", io.iov_len, (unsigned long long)xcr0);
        printf("[64] PTRACE   NT_X86_XSTATE %zu bytes, XCR0 %llx\n", io.iov_len, (unsigned long long)xcr0);
        size_t whole = io.iov_len; uint32_t mxcsr = *(uint32_t*)(xs + 24);
        *(uint32_t*)(xs + 24) = 0xFFFFFFFFU; FAILIF(PT(P_SETREGSET, c, 0x202, &io) != -1 || errno != EINVAL, "XSTATE with reserved MXCSR bits accepted");
        *(uint32_t*)(xs + 24) = mxcsr; xs[540] = 1; FAILIF(PT(P_SETREGSET, c, 0x202, &io) != -1 || errno != EINVAL, "XSTATE with a bad header accepted");
        xs[540] = 0; io.iov_len = 300; FAILIF(PT(P_SETREGSET, c, 0x202, &io) != -1, "a part of XSTATE accepted");
        io.iov_len = whole; xs[512] |= 3; memset(xs + 160 + 16 * 7, 0x5A, 16); FAILIF(PT(P_SETREGSET, c, 0x202, &io), "SETREGSET XSTATE errno %d", errno);   /* XMM7 */
        FAILIF(PT(P_GETFPREGS, c, 0, &fp) || ((unsigned char*)fp.xmm_space)[16 * 7 + 3] != 0x5A, "XMM7 not set");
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
static double seconds(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
/* A tracer that comes too early (its target has not made its exec or its prctl yet: a slow host) tries again. */
static long patient(long request, pid_t pid) {
    double begin = seconds(); long error;
    while ((error = PT(request, pid, 0, 0)) && errno == EPERM && seconds() - begin < 5) usleep(10000);
    return error;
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
    if (!u2) { as_user(1000); if (patient(P_ATTACH, v)) _exit(51); int s; waitpid(v, &s, __WALL); PT(P_DETACH, v, 0, 0); _exit(0); }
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
        if (patient(P_SEIZE, v)) _exit(60);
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
    bool mounted = !mount("tmpfs", "/tmp/ptsuid", "tmpfs", 0, "mode=0755"); struct statfs fs;
    if (!mounted && (statfs("/tmp/ptsuid", &fs) || fs.f_type != 0xEF53)) { printf("[64] PTRACE   (neither tmpfs nor ext4 for a set-user-ID file: not checked)\n"); return 0; }
    int ok = 1;
    { int in = open(self, O_RDONLY), out = open("/tmp/ptsuid/ptrace64", O_WRONLY | O_CREAT | O_TRUNC, 0755); char buf[65536]; ssize_t n;
      if (in < 0 || out < 0) ok = 0; else while ((n = read(in, buf, sizeof(buf))) > 0) if (write(out, buf, (size_t)n) != n) ok = 0;
      if (in >= 0) close(in); if (out >= 0) close(out); }
    if (!ok || chown("/tmp/ptsuid/ptrace64", 0, 0) || chmod("/tmp/ptsuid/ptrace64", 04755)) { unlink("/tmp/ptsuid/ptrace64"); if (mounted) umount("/tmp/ptsuid"); FAILIF(1, "set-user-ID copy"); }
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
    int st; waitpid(u, &st, 0); unlink("/tmp/ptsuid/ptrace64"); if (mounted) umount("/tmp/ptsuid"); rmdir("/tmp/ptsuid");
    printf("[64] PTRACE   set-user-ID file on %s\n", mounted ? "tmpfs" : "the ext4 root");
    if (WIFEXITED(st)) { control = WEXITSTATUS(st) / 16; traced = WEXITSTATUS(st) % 16; }
    FAILIF(control != 10 || traced != 11, "set-user-ID exec: untraced euid0=%d (want 10), traced %d (want 11: no privilege)", control, traced);
    return 0;
}

/* The instructions a stepped child runs: getpid with SYSCALL, then the result stored; one nop after each. */
extern char step_start[], step_end[];
static __attribute__((noinline)) long step_target(void) {
    long rv; __asm__ volatile(".globl step_start\nstep_start:\n\tnop\n\tsyscall\n\tnop\n\tnop\n.globl step_end\nstep_end:\n\tnop" : "=a"(rv) : "a"((long)SYS_getpid) : "rcx", "r11", "memory");
    return rv;
}
static int step_to_exit(pid_t c, int* steps) {   /* SINGLESTEP until the child has ended or 200000 steps */
    int st; siginfo_t si;
    for (*steps = 0; *steps < 200000; ++*steps) {
        if (PT(P_SINGLESTEP, c, 0, 0) || wait_one(c, &st) != c) return -1;
        if (WIFEXITED(st) || WIFSIGNALED(st)) return st;
        if (stopsig(st) == SIGCHLD) { PT(P_CONT, c, 0, SIGCHLD); if (wait_one(c, &st) != c) return -1; return st; }
        if (stopsig(st) != SIGTRAP || getsi(c, &si) || si.si_code != 2) { printf("[64] PTRACE   detail: step %d: status %x si_code %x\n", *steps, st, si.si_code); return -1; }
    }
    return -1;
}
static int case_step_syscall(void) {
    pid_t c = fork();
    if (!c) { PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP); _exit(step_target() == getpid() ? 0 : 5); }
    int st; siginfo_t si; struct user_regs_struct r;
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    long word = 0; uintptr_t a = (uintptr_t)step_start; PT(P_PEEKTEXT, c, a, &word); PT(P_POKETEXT, c, a, (word & ~0xFFL) | 0xCC);
    PT(P_CONT, c, 0, 0); FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGTRAP, "no breakpoint %x", st);
    PT(P_POKETEXT, c, a, word); PT(P_GETREGS, c, 0, &r); r.rip = a; FAILIF(PT(P_SETREGS, c, 0, &r), "SETREGS");
    static const int lengths[] = {1, 2, 1, 1}; uintptr_t at = a;   /* nop, syscall, nop, nop */
    for (int i = 0; i < 4; i++) {
        PT(P_SINGLESTEP, c, 0, 0); FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGTRAP || event(st), "step %d status %x", i, st);
        FAILIF(getsi(c, &si) || si.si_code != 2, "step %d si_code %x", i, si.si_code);
        PT(P_GETREGS, c, 0, &r); at += (uintptr_t)lengths[i];
        FAILIF(r.rip != at || (r.eflags & 0x100), "step %d rip %llx want %lx flags %llx", i, (unsigned long long)r.rip, (unsigned long)at, (unsigned long long)r.eflags);
        FAILIF(i == 1 && r.rax != (unsigned long)c, "getpid under a step returned %lld", (long long)r.rax);
    }
    PT(P_CONT, c, 0, 0); FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st), "child %x", st);
    c = fork();
    if (!c) {
        PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP);
        long g = syscall(SYS_fork); if (!g) { for (volatile int i = 0; i < 100; i++) { } _exit(6); }
        int gs; waitpid((pid_t)g, &gs, 0); _exit(WIFEXITED(gs) && WEXITSTATUS(gs) == 6 ? 0 : 7);
    }
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop of the forking child");
    int steps = 0; st = step_to_exit(c, &steps);
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "a stepped fork: status %x after %d steps (7: the grandchild inherited the step)", st, steps);
    printf("[64] PTRACE   %d steps through fork and waitpid\n", steps);
    return 0;
}
static int install_trace_filter(unsigned first, unsigned second) {   /* RET_TRACE with data 77 / 78 for two system calls */
    struct sock_filter f[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, first, 0, 1), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRACE | 77),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, second, 0, 1), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRACE | 78),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getgid, 0, 1), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | 99),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)};
    struct sock_fprog p = {sizeof(f) / sizeof(*f), f};
    return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &p, 0, 0);
}
static int case_seccomp_trace(void) {
    pid_t c = fork();
    if (!c) {   /* no tracer: ENOSYS */
        if (install_trace_filter(SYS_getppid, SYS_getuid)) _exit(20);
        errno = 0; _exit(syscall(SYS_getppid) == -1 && errno == ENOSYS ? 0 : 21);
    }
    int st; FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st), "RET_TRACE without a tracer (%x)", st);
    c = fork();
    if (!c) {
        PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP);
        if (install_trace_filter(SYS_getppid, SYS_getuid)) _exit(20);
        long parent = syscall(SYS_getppid);          /* let through */
        long changed = syscall(SYS_getppid);         /* changed to getpid */
        long skipped = syscall(SYS_getuid);          /* skipped with a result */
        errno = 0; long again = syscall(SYS_getuid); int e = errno;   /* changed to getgid, which the filter answers with errno 99 */
        _exit(changed != getpid() ? 23 : skipped != 4321 ? 24 : again != -1 || e != 99 ? 25 : parent <= 0 ? 26 : 0);
    }
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    FAILIF(PT(P_SETOPTIONS, c, 0, 0x80), "TRACESECCOMP errno %d", errno);
    for (int n = 0;; n++) {
        PT(P_CONT, c, 0, 0); FAILIF(wait_one(c, &st) != c, "wait");
        if (WIFEXITED(st)) { FAILIF(WEXITSTATUS(st) || n < 4, "child %x after %d events", st, n); break; }
        FAILIF(st >> 8 != (SIGTRAP | 7 << 8), "event %d status %x", n, st);
        unsigned long data = 0; struct user_regs_struct r; unsigned char info[88]; memset(info, 0, sizeof(info));
        FAILIF(PT(P_GETEVENTMSG, c, 0, &data) || PT(P_GETREGS, c, 0, &r), "GETEVENTMSG/GETREGS errno %d", errno);
        long size = PT(P_GET_SYSCALL_INFO, c, sizeof(info), info);
        FAILIF(size != 84 || info[0] != 3 || *(uint32_t*)(info + 80) != data, "GET_SYSCALL_INFO size %ld op %d data %u", size, info[0], *(uint32_t*)(info + 80));
        FAILIF(data != (r.orig_rax == SYS_getppid ? 77UL : 78UL), "event %d call %llu data %lu", n, (unsigned long long)r.orig_rax, data);
        if (n == 1) { r.orig_rax = SYS_getpid; PT(P_SETREGS, c, 0, &r); }
        if (n == 2) { r.orig_rax = (unsigned long)-1; r.rax = 4321; PT(P_SETREGS, c, 0, &r); }
        if (n == 3) { r.orig_rax = SYS_getgid; PT(P_SETREGS, c, 0, &r); }
    }
    return 0;
}
static void* thread_exec(void* arg) { *(volatile pid_t*)arg = (pid_t)syscall(SYS_gettid); execl(self, "ptrace64", "7", (char*)NULL); _exit(98); }
static int case_exec_traced(void) {
    pid_t c = fork();
    if (!c) { PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP); execl(self, "ptrace64", "i", (char*)NULL); _exit(99); }
    int st; FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    PT(P_SETOPTIONS, c, 0, O_EXEC); PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || st >> 8 != (SIGTRAP | E_EXEC << 8), "exec event %x", st);
    PT(P_CONT, c, 0, 0);
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGCHLD, "a default-ignored signal after the exec did not stop it (%x)", st);
    PT(P_CONT, c, 0, 0); FAILIF(wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 9, "status %x", st);
    volatile pid_t* former = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); FAILIF(former == MAP_FAILED, "mmap");
    c = fork();
    if (!c) { PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP); pthread_t t; pthread_create(&t, NULL, thread_exec, (void*)former); pthread_join(t, NULL); _exit(97); }
    FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop of the threaded child");
    PT(P_SETOPTIONS, c, 0, O_EXEC | O_CLONE); PT(P_CONT, c, 0, 0);
    unsigned long msg = 0; int seen = 0;
    for (int n = 0; n < 50; n++) {
        pid_t who = wait_one(-1, &st); if (who < 0) break;
        if (WIFEXITED(st) || WIFSIGNALED(st)) { if (who == c) break; continue; }
        if (event(st) == E_EXEC) { seen = who; PT(P_GETEVENTMSG, who, 0, &msg); }
        PT(P_CONT, who, 0, 0);
    }
    FAILIF(seen != c || msg != (unsigned long)*former || !msg, "exec of a thread: event of %d (want %d), former id %lu (want %d)", seen, (int)c, msg, (int)*former);
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st) != 7, "status after the threaded exec %x", st);
    munmap((void*)former, 4096); return 0;
}
static int case_vfork(void) {
    pid_t c = fork();
    if (!c) {
        PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP);
        pid_t v = vfork(); if (!v) _exit(6);
        int vs; _exit(waitpid(v, &vs, 0) == v && WIFEXITED(vs) && WEXITSTATUS(vs) == 6 ? 0 : 9);
    }
    int st; FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP, "first stop");
    PT(P_SETOPTIONS, c, 0, 0x04 | 0x20); PT(P_CONT, c, 0, 0);   /* TRACEVFORK, TRACEVFORKDONE */
    unsigned long v = 0, done = 0; pid_t child = 0;
    for (int n = 0; n < 2; n++) {   /* the event and the child's first stop, in any order */
        pid_t who = wait_one(-1, &st);
        if (who == c) { FAILIF(event(st) != 2 || PT(P_GETEVENTMSG, c, 0, &v), "vfork event %x", st); }
        else { FAILIF(stopsig(st) != SIGSTOP, "child's first stop %x", st); child = who; }
    }
    FAILIF(!v || (pid_t)v != child, "event of %lu, stop of %d", v, (int)child);
    PT(P_CONT, child, 0, 0); FAILIF(wait_one(child, &st) != child || !WIFEXITED(st) || WEXITSTATUS(st) != 6, "vfork child %x", st);
    usleep(100000); PT(P_CONT, c, 0, 0);
    double begin = seconds(); pid_t r;
    while ((r = waitpid(c, &st, __WALL | WNOHANG)) == 0 && seconds() - begin < 10) usleep(1000);
    FAILIF(r != c || event(st) != 5, "no VFORK_DONE: the parent waits for a child that is gone (%d %x)", (int)r, st);
    PT(P_GETEVENTMSG, c, 0, &done); FAILIF(done != v, "VFORK_DONE of %lu, want %lu", done, v);
    PT(P_CONT, c, 0, 0); FAILIF(wait_one(c, &st) != c, "wait");
    if (stopsig(st) == SIGCHLD) { PT(P_CONT, c, 0, SIGCHLD); FAILIF(wait_one(c, &st) != c, "wait"); }
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "status %x", st);
    return 0;
}
static int entry_of_mkdir(pid_t c, const char* path, int how) {   /* run c up to its mkdir (how 0: SYSCALL stops, 1: seccomp event) */
    int st; struct user_regs_struct r;
    if (how) { if (PT(P_SETOPTIONS, c, 0, 0x80 | O_EXITKILL) || PT(P_CONT, c, 0, 0) || wait_one(c, &st) != c || event(st) != 7) return -1; return 0; }
    PT(P_SETOPTIONS, c, 0, O_SYSGOOD | O_EXITKILL);
    for (int n = 0; n < 200; n++) {
        if (PT(P_SYSCALL, c, 0, 0) || wait_one(c, &st) != c || !WIFSTOPPED(st)) return -1;
        if (stopsig(st) == (SIGTRAP | 0x80) && !PT(P_GETREGS, c, 0, &r) && r.orig_rax == SYS_mkdir && r.rax == (unsigned long)-ENOSYS) return 0;
    }
    (void)path; return -1;
}
static int case_kill_entry(void) {
    static const char* path = "/tmp/ptkilled"; struct stat sb; rmdir(path);
    for (int how = 0; how < 4; how++) {   /* 0, 1: SIGKILL at the entry / seccomp stop; 2, 3: the tracer dies there (EXITKILL) */
        int fd[2]; FAILIF(pipe(fd), "pipe");
        pid_t c = fork();
        if (!c) {   /* the target of 2 and 3 waits for its tracer, a sibling */
            prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
            if (how < 2) { PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP); } else { char x; close(fd[1]); while (read(fd[0], &x, 1) < 0) { } }
            if (how & 1) install_trace_filter(SYS_mkdir, SYS_getuid);
            syscall(SYS_mkdir, path, 0755); _exit(0);
        }
        int st;
        if (how < 2) {
            FAILIF(wait_one(c, &st) != c || stopsig(st) != SIGSTOP || entry_of_mkdir(c, path, how & 1), "%d: not at the call", how);
            kill(c, SIGKILL);
        } else {
            pid_t t = fork();
            if (!t) {
                if (PT(P_SEIZE, c, 0, 0) || PT(P_INTERRUPT, c, 0, 0)) _exit(1);
                close(fd[0]); if (write(fd[1], "x", 1) != 1) _exit(2);
                if (wait_one(c, &st) != c || event(st) != E_STOP) _exit(3);
                _exit(entry_of_mkdir(c, path, how & 1) ? 4 : 0);
            }
            waitpid(t, &st, 0); FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "%d: tracer %x", how, st);
        }
        close(fd[0]); close(fd[1]);
        FAILIF(wait_one(c, &st) != c || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL, "%d: status %x", how, st);
        FAILIF(!stat(path, &sb), "%d: the killed thread made its system call", how);
    }
    return 0;
}
static void* thread_tracer(void* arg) {
    pid_t c = fork();
    if (!c) { if (PT(P_TRACEME, 0, 0, 0)) _exit(1); raise(SIGSTOP); _exit(3); }
    int st = 0; long rip = 0; intptr_t bad = 0;
    if (wait_one(c, &st) != c || stopsig(st) != SIGSTOP) bad = 1;
    else if (PT(P_PEEKUSER, c, offsetof(struct user_regs_struct, rip), &rip) || !rip) bad = 2;
    else if (PT(P_CONT, c, 0, 0) || wait_one(c, &st) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 3) bad = 3;
    if (bad) { kill(c, SIGKILL); waitpid(c, NULL, __WALL); }
    (void)arg; return (void*)bad;
}
static int case_thread_parent(void) {
    pthread_t t; void* bad = NULL; pthread_create(&t, NULL, thread_tracer, NULL); pthread_join(t, &bad);
    FAILIF(bad, "step %ld (2: the leader became the tracer, not the thread that forked)", (long)(intptr_t)bad);
    return 0;
}
static char task_state(pid_t pid) {
    char path[64], text[512]; snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    int fd = open(path, O_RDONLY); ssize_t n = fd >= 0 ? read(fd, text, sizeof(text) - 1) : -1; if (fd >= 0) close(fd);
    text[n > 0 ? n : 0] = 0; char* p = strrchr(text, ')'); return p && p[1] ? p[2] : '?';
}
struct shared { volatile uint64_t beats, handled; volatile double late; };
static struct shared* shared_page(void) { void* p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); return p == MAP_FAILED ? NULL : p; }
static struct shared* beat;
static void on_usr1(int sig) { (void)sig; beat->handled++; }
static void beating(void) {   /* a process that shows it runs, in user mode and through short sleeps */
    struct sigaction sa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = on_usr1; sa.sa_flags = SA_RESTART; sigaction(SIGUSR1, &sa, NULL);
    for (;;) { for (int i = 0; i < 20000; i++) beat->beats++; struct timespec t = {0, 100000}; nanosleep(&t, NULL); }
}
static int runs_on(pid_t pid) {   /* it makes progress and is not stopped */
    for (int i = 0; i < 100; i++) {
        uint64_t before = beat->beats; usleep(20000); char state = task_state(pid);
        if (beat->beats != before && state != 'T' && state != 't') return 1;
    }
    return 0;
}
static int case_storm(void) {
    beat = shared_page(); FAILIF(!beat, "mmap");
    pid_t c = fork(); if (!c) beating();
    usleep(50000); double begin = seconds(), worst = 0; int cycles = 0;
    for (; cycles < 1500 && seconds() - begin < 20; cycles++) {
        int st; if (cycles % 3 == 0) kill(c, SIGUSR1);
        double t0 = seconds();
        FAILIF(PT(P_ATTACH, c, 0, 0), "attach %d errno %d", cycles, errno);
        for (;;) {   /* poll: a lost stop must not hang the case */
            pid_t r = waitpid(c, &st, __WALL | WNOHANG);
            if (r == c && WIFSTOPPED(st)) { if (stopsig(st) == SIGSTOP) break; PT(P_CONT, c, 0, stopsig(st)); continue; }
            FAILIF(r == c || seconds() - t0 > 5, "cycle %d: %s (status %x, state %c)", cycles, r == c ? "the target ended" : "no stop within 5 s", st, task_state(c));
            sched_yield();
        }
        for (unsigned n = 0; n < 4; n++) { long v; FAILIF(PT(P_PEEKUSER, c, DR(n), &v), "PEEKUSER dr%u errno %d", n, errno); }
        FAILIF(PT(P_DETACH, c, 1, 0), "detach %d errno %d", cycles, errno);
        double took = seconds() - t0; if (took > worst) worst = took;
    }
    int alive = runs_on(c); char state = task_state(c);
    uint64_t handled = beat->handled; kill(c, SIGKILL); waitpid(c, NULL, 0);
    FAILIF(!alive, "the target does not run after the storm (state %c)", state);
    printf("[64] PTRACE   %d attach cycles, slowest %.1f ms, %llu signals handled\n", cycles, worst * 1000, (unsigned long long)handled);
    return 0;
}
static int case_early_end(void) {
    beat = shared_page(); FAILIF(!beat, "mmap");
    pid_t c = fork(); if (!c) beating();
    usleep(50000);
    for (int i = 0; i < 60; i++) {
        if (i & 1) {   /* a tracer that is gone before the target took its SIGSTOP */
            pid_t t = fork(); if (!t) _exit(PT(P_ATTACH, c, 0, 0) ? 1 : 0);
            int st; waitpid(t, &st, 0); FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "short tracer %x", st);
        } else {
            FAILIF(PT(P_ATTACH, c, 0, 0), "attach errno %d", errno);
            FAILIF(PT(P_DETACH, c, 0, 0), "detach before the stop: errno %d", errno);
        }
        FAILIF(!runs_on(c), "round %d: the target stands still (state %c)", i, task_state(c));
    }
    kill(c, SIGKILL); waitpid(c, NULL, 0); return 0;
}
/* races: the tracer's buffers lie in a private file mapping that is dropped before every call (its pages are read again),
 * and another thread kills and collects the tracee meanwhile. Nothing to see but a kernel that stays alive. */
static volatile pid_t race_target; static volatile int race_stop;
static void* race_killer(void* arg) {
    unsigned n = 0;
    while (!race_stop) {
        pid_t c = race_target; if (!c) { sched_yield(); continue; }
        for (volatile unsigned i = 0; i < (n * 977) % 60000; i++) { }
        n++; kill(c, SIGKILL); int st; while (waitpid(c, &st, __WALL) == c && !WIFEXITED(st) && !WIFSIGNALED(st)) { }
        race_target = 0;
    }
    (void)arg; return NULL;
}
static int case_races(void) {
    int fd = open(self, O_RDONLY); FAILIF(fd < 0, "open"); size_t span = 32 * 4096;
    unsigned char* file = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0); FAILIF(file == MAP_FAILED, "file mapping");
    pthread_t k; pthread_create(&k, NULL, race_killer, NULL);
    static const long requests[] = {P_SETREGS, P_GETREGS, P_SETFPREGS, P_GETFPREGS, 0x4205, P_GETREGSET, 0x4203, P_GETSIGINFO, 0x420B, 0x420A, P_PEEKUSER, 0x4209};
    double begin = seconds(); unsigned rounds = 0, calls = 0;
    while (seconds() - begin < 4) {
        pid_t c = fork(); if (!c) { PT(P_TRACEME, 0, 0, 0); raise(SIGSTOP); _exit(0); }
        int st; if (wait_one(c, &st) != c) continue;
        race_target = c;
        for (unsigned i = 0; race_target == c && i < 1000; i++) {
            long request = requests[i % (sizeof(requests) / sizeof(*requests))]; unsigned char* page = file + 4096 * (i % 32);
            long address = 0, data = (long)(page + 64);
            if (request == 0x4205 || request == P_GETREGSET) { struct iovec* io = (struct iovec*)(page + 32); address = i & 1 ? 1 : 2; io->iov_base = file + 4096 * ((i + 7) % 32); io->iov_len = 216; data = (long)io; madvise(file + 4096 * ((i + 7) % 32), 4096, MADV_DONTNEED); }
            else { madvise(page, 4096, MADV_DONTNEED); if (request == 0x420A || request == 0x420B) address = 8; if (request == 0x4209) { static struct { uint64_t off; uint32_t flags; int32_t nr; } args = {0, 1, 4}; address = (long)&args; } }
            PT(request, c, address, data); calls++;
        }
        while (race_target == c) sched_yield();
        rounds++;
    }
    race_stop = 1; pthread_join(k, NULL); munmap(file, span); close(fd);
    printf("[64] PTRACE   %u tracees killed under %u requests\n", rounds, calls);
    return rounds < 5;
}
static int case_auxv(void) {
    unsigned long v[64]; memset(v, 0, sizeof(v)); int fd = open("/proc/self/auxv", O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, v, sizeof(v)) : -1; if (fd >= 0) close(fd);
    FAILIF(n < 64 || n % 16, "/proc/self/auxv: %zd bytes errno %d", n, errno);
    unsigned long* p = (unsigned long*)environ; while (*p) p++;   /* the vector follows the environment (getauxval gives glibc's own idea of AT_HWCAP) */
    p++;
    int same = 0; for (ssize_t i = 0; i + 1 < n / 8 && v[i]; i += 2) { FAILIF(p[i] != v[i] || p[i + 1] != v[i + 1], "entry %zd: type %lu %lx, the program got %lu %lx", i / 2, v[i], v[i + 1], p[i], p[i + 1]); same++; }
    FAILIF(same < 10 || v[n / 8 - 2] || getauxval(AT_PAGESZ) != 4096, "%d entries, last type %lu", same, v[n / 8 - 2]);
    struct stat sb; FAILIF(stat("/proc/self/auxv", &sb) || (sb.st_mode & 07777) != 0400, "mode %o", sb.st_mode);
    pid_t u = fork();
    if (!u) { char path[64]; snprintf(path, sizeof(path), "/proc/%d/auxv", (int)getppid()); as_user(1000); fd = open(path, O_RDONLY); _exit(fd < 0 && errno == EACCES ? 0 : 1); }
    int st; waitpid(u, &st, 0); FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "uid 1000 read the vector of a root process");
    return 0;
}

/* asleep: what the child sleeps in; each returns 0 when the call ended as it should and at the right time */
enum { SL_NANOSLEEP, SL_CLOCK, SL_FUTEX_TIMED, SL_POLL_TIMED, SL_WAIT4, SL_READ, SL_POLL, SL_FUTEX, SL_FUTEX_PRIVATE, SL_SIGSUSPEND, SL_COUNT };
static const char* const sleep_names[SL_COUNT] = {"nanosleep", "clock_nanosleep", "timed futex", "timed poll", "wait4", "read", "poll", "futex", "private futex", "sigsuspend"};
static volatile int* sleep_word;
static int private_word = 7, private_fd;
static void* private_waker(void* arg) { char x; if (read(private_fd, &x, 1) == 1) while (syscall(SYS_futex, &private_word, 129, 1, NULL, NULL, 0) == 0) usleep(1000); (void)arg; return NULL; }
static int sleep_in(int kind, int fd) {
    struct timespec t = {0, 900000000}; double begin = seconds(); char x = 0; int word = 7, st = 0, ok = 0;
    switch (kind) {
    case SL_NANOSLEEP: ok = nanosleep(&t, NULL) == 0; break;
    case SL_CLOCK: ok = clock_nanosleep(CLOCK_MONOTONIC, 0, &t, NULL) == 0; break;
    case SL_FUTEX_TIMED: ok = syscall(SYS_futex, &word, 128, 7, &t, NULL, 0) == -1 && errno == ETIMEDOUT; break;
    case SL_POLL_TIMED: { struct pollfd p = {fd, POLLIN, 0}; ok = poll(&p, 1, 900) == 0; break; }
    case SL_WAIT4: { pid_t g = fork(); if (!g) { usleep(900000); _exit(3); } ok = waitpid(g, &st, 0) == g && WIFEXITED(st) && WEXITSTATUS(st) == 3; break; }
    case SL_READ: return read(fd, &x, 1) == 1 && x == 'x' ? 0 : 1;
    case SL_POLL: { struct pollfd p = {fd, POLLIN, 0}; return poll(&p, 1, 60000) == 1 && (p.revents & POLLIN) ? 0 : 1; }
    case SL_FUTEX: return syscall(SYS_futex, sleep_word, 0, 7, NULL, NULL, 0) == 0 ? 0 : 1;
    case SL_FUTEX_PRIVATE: {   /* the futex path without the big lock (task_futex_fast), what a thread waiting for a mutex or a condition is in */
        pthread_t waker; private_fd = fd; if (pthread_create(&waker, NULL, private_waker, NULL)) return 1;
        return syscall(SYS_futex, &private_word, 128, 7, NULL, NULL, 0) == 0 ? 0 : 1;
    }
    case SL_SIGSUSPEND: { sigset_t none; sigemptyset(&none); uint64_t before = beat->handled; int r = sigsuspend(&none); return r == -1 && errno == EINTR && beat->handled == before + 1 ? 0 : 1; }
    }
    double took = seconds() - begin;   /* a sleep that starts anew after each stop lasts until the last one (1.8 s) + 0.9 s */
    if (!ok || took < 0.88 || took > 2.4) { printf("[64] PTRACE   detail: %s ended after %.2f s, result %s, errno %d\n", sleep_names[kind], took, ok ? "right" : "wrong", errno); return 1; }
    return 0;
}
static pid_t wait_for(pid_t pid, int* st, int flags, double limit) {   /* like wait_one, but gives up */
    double begin = seconds(); pid_t r;
    while ((r = waitpid(pid, st, __WALL | WNOHANG | flags)) == 0 && seconds() - begin < limit) usleep(500);
    return r;
}
/* Stops the sleeping child once and lets it go on. 0: done, 1: it has ended meanwhile (its status in *st), -1: wrong. */
static int disturb(pid_t c, int kind, int how, const int* fd, bool last, int* st, double* longest) {
    static const char* const names[] = {"INTERRUPT", "ATTACH", "SIGSTOP"}; struct user_regs_struct r; double t0 = seconds(); *st = 0;
    long error = how == 0 ? PT(P_INTERRUPT, c, 0, 0) : how == 1 ? PT(P_ATTACH, c, 0, 0) : kill(c, SIGSTOP); int number = errno;
    pid_t w = wait_for(c, st, how == 2 ? WUNTRACED : 0, 3); double took = seconds() - t0;
    if (w == c && how < 2 && stopsig(*st) == SIGCHLD && !event(*st)) { PT(P_CONT, c, 0, SIGCHLD); w = wait_for(c, st, 0, 3); }   /* wait4: its child ended just now, that stop came first */
    if (w == c && !WIFSTOPPED(*st)) return 1;
    if (error || w != c || (how == 0 ? event(*st) != E_STOP : WSTOPSIG(*st) != SIGSTOP) || task_state(c) != (how == 2 ? 'T' : 't')) {
        printf("[64] PTRACE   detail: %s in %s: errno %d, status %x, state %c after %.2f s\n", names[how], sleep_names[kind], error ? number : 0, *st, task_state(c), took); return -1;
    }
    if (took > *longest) *longest = took;
    if (how == 2) { kill(c, SIGCONT); return 0; }
    if (PT(P_GETREGS, c, 0, &r) || !r.rip) { printf("[64] PTRACE   detail: GETREGS errno %d\n", errno); return -1; }
    if (how == 0 && kind == SL_READ && last) {   /* strace -p on an idle program shows the call it is in */
        int in = 0, out = 0; long call = -1, result = -1;
        PT(P_SYSCALL, c, 0, 0); if (wait_for(c, &in, 0, 3) == c && !PT(P_GETREGS, c, 0, &r)) call = (long)r.orig_rax;
        PT(P_SYSCALL, c, 0, 0); usleep(20000); if (write(fd[1], "x", 1) == 1 && wait_for(c, &out, 0, 3) == c && !PT(P_GETREGS, c, 0, &r)) result = (long)r.rax;
        if (stopsig(in) != (SIGTRAP | 0x80) || call != SYS_read || stopsig(out) != (SIGTRAP | 0x80) || result != 1) { printf("[64] PTRACE   detail: entry %x of call %ld, exit %x with %ld\n", in, call, out, result); return -1; }
    }
    if (PT(how == 0 ? P_CONT : P_DETACH, c, 0, 0)) { printf("[64] PTRACE   detail: resume errno %d\n", errno); return -1; }
    return 0;
}
static int finish(pid_t c, int* st) {   /* a traced child reports the signals it gets */
    for (int stops = 0; stops < 6; stops++) {
        if (wait_for(c, st, 0, 5) != c) return -1;
        if (!WIFSTOPPED(*st)) return 0;
        PT(P_CONT, c, 0, event(*st) ? 0 : stopsig(*st));
    }
    return -1;
}
static void settle(pid_t c) { for (int i = 0; i < 500; i++) { usleep(10000); if (task_state(c) == 'S') return; } }   /* it sleeps (in its call) */
/* A process that sleeps 20 ms at a time and adds up how much too long that took: when the whole machine stands still for
 * seconds (a busy host), a sleep ends late through no fault of the kernel. */
static void watch_delays(void) {
    pid_t parent = getpid(); if (fork()) return;
    for (double last = seconds(); getppid() == parent; ) { usleep(20000); double now = seconds(); if (now - last > .05) beat->late += now - last - .02; last = now; }
    _exit(0);
}
static pid_t round_child;
/* One sleep, stopped again and again. how 0: SEIZE + INTERRUPT, 1: ATTACH + DETACH, 2: SIGSTOP + SIGCONT */
static int asleep_round(int kind, int how, double* longest, int* rounds) {
    int fd[2], over = 0, st; bool timed = kind <= SL_WAIT4; FAILIF(pipe(fd), "pipe"); double started = seconds();
    pid_t c = round_child = fork();
    if (!c) {
        struct sigaction sa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = on_usr1; sigaction(SIGUSR1, &sa, NULL);
        sigset_t set; sigemptyset(&set); sigaddset(&set, SIGUSR1); if (kind == SL_SIGSUSPEND) sigprocmask(SIG_BLOCK, &set, NULL);
        close(fd[1]); _exit(sleep_in(kind, fd[0]));
    }
    close(fd[0]);
    usleep(150000);
    if (how == 0) FAILIF(PT(P_SEIZE, c, 0, O_SYSGOOD) && !timed, "SEIZE errno %d", errno);
    for (int i = 0; !over && (timed ? seconds() - started < 1.8 : i < 4); i++) {   /* to the end of the sleep, and beyond it if that moved */
        over = disturb(c, kind, how, fd, i == 3, &st, longest); FAILIF(over < 0, "%s, round %d", sleep_names[kind], i);
        (*rounds)++; if (!over) usleep(50000);
    }
    FAILIF(over && !timed, "%s ended by itself: %x", sleep_names[kind], st);
    if (kind == SL_POLL || kind == SL_FUTEX_PRIVATE || (kind == SL_READ && how)) FAILIF(write(fd[1], "x", 1) != 1, "write");
    if (kind == SL_FUTEX) for (int i = 0; i < 3000 && syscall(SYS_futex, sleep_word, 1, 1, NULL, NULL, 0) == 0; i++) usleep(1000);   /* until it is back in its call */
    if (kind == SL_SIGSUSPEND) kill(c, SIGUSR1);
    FAILIF(!over && finish(c, &st), "%s (%d): it did not end (state %c)", sleep_names[kind], how, task_state(c));
    FAILIF(!WIFEXITED(st) || WEXITSTATUS(st), "%s (%d): status %x", sleep_names[kind], how, st);
    close(fd[1]); return 0;
}
static int case_asleep(void) {
    beat = shared_page(); FAILIF(!beat, "mmap"); sleep_word = (volatile int*)shared_page(); FAILIF(!sleep_word, "mmap"); *sleep_word = 7;
    double longest = 0; int st, rounds = 0; signal(SIGPIPE, SIG_IGN); watch_delays();
    for (int kind = 0; kind < SL_COUNT; kind++) for (int how = 0; how < 3; how++) for (int again = 0;; again++) {
        beat->late = 0; if (!asleep_round(kind, how, &longest, &rounds)) break;
        kill(round_child, SIGKILL); waitpid(round_child, NULL, __WALL); usleep(100000); double late = beat->late;
        printf("[64] PTRACE   detail: that round had %.2f s of delays of the whole machine\n", late); FAILIF(again == 2 || late < .5, "%s (%d)", sleep_names[kind], how);
    }
    /* a signal that arrives during the stop and has a handler ends the call as it does without a stop: EINTR, only the
     * read under SA_RESTART goes on */
    for (int what = 0; what < 4; what++) for (int how = 0; how < 2; how++) {
        int fd[2]; FAILIF(pipe(fd), "pipe"); uint64_t before = beat->handled;
        pid_t c = fork();
        if (!c) {
            struct sigaction sa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = on_usr1; sa.sa_flags = what == 2 ? 0 : SA_RESTART; sigaction(SIGUSR1, &sa, NULL);
            struct timespec t = {20, 0}, left = {0, 0}; struct pollfd p = {fd[0], POLLIN, 0}; char x = 0; close(fd[1]); errno = 0;
            if (what == 0) _exit(nanosleep(&t, &left) == -1 && errno == EINTR && left.tv_sec > 10 ? 0 : 1);
            if (what == 1) _exit(poll(&p, 1, -1) == -1 && errno == EINTR ? 0 : 2);
            long n = read(fd[0], &x, 1); _exit(what == 2 ? (n == -1 && errno == EINTR ? 0 : 3) : n == 1 && x == 'x' ? 0 : 4);
        }
        settle(c);
        if (!how) { FAILIF(PT(P_SEIZE, c, 0, 0) || PT(P_INTERRUPT, c, 0, 0) || wait_for(c, &st, 0, 3) != c || event(st) != E_STOP, "INTERRUPT: %x errno %d", st, errno); kill(c, SIGUSR1); PT(P_CONT, c, 0, 0); }
        else { kill(c, SIGSTOP); FAILIF(wait_for(c, &st, WUNTRACED, 3) != c || !WIFSTOPPED(st), "SIGSTOP: %x", st); kill(c, SIGUSR1); kill(c, SIGCONT); }
        if (what == 3) { for (double t0 = seconds(); beat->handled == before && seconds() - t0 < 3; ) { if (!how && waitpid(c, &st, WNOHANG) == c && WIFSTOPPED(st)) PT(P_CONT, c, 0, stopsig(st)); usleep(1000); } usleep(20000); FAILIF(write(fd[1], "x", 1) != 1, "write"); }
        FAILIF(finish(c, &st) || !WIFEXITED(st) || WEXITSTATUS(st) || beat->handled != before + 1, "signal during the stop (%d, %d): status %x, state %c, %d handled", what, how, st, task_state(c), (int)(beat->handled - before));
        close(fd[0]); close(fd[1]);
    }
    /* INTERRUPT while the thread is in another stop: one more stop after that one, before the handler's first instruction */
    beat->handled = 0; pid_t c = fork();
    if (!c) { signal(SIGUSR1, on_usr1); while (!beat->handled) pause(); _exit(6); }
    settle(c); siginfo_t si; struct user_regs_struct r; memset(&si, 0, sizeof(si));
    FAILIF(PT(P_SEIZE, c, 0, 0) || kill(c, SIGUSR1) || waitid(P_PID, (id_t)c, &si, WSTOPPED | WNOWAIT | __WALL) || si.si_status != SIGUSR1, "no signal stop: %d errno %d", si.si_status, errno);
    FAILIF(PT(P_INTERRUPT, c, 0, 0) || wait_for(c, &st, 0, 3) != c || st != (SIGUSR1 << 8 | 0x7F), "INTERRUPT in a signal stop: %x errno %d", st, errno);
    FAILIF(PT(P_CONT, c, 0, SIGUSR1) || wait_for(c, &st, 0, 3) != c || event(st) != E_STOP || PT(P_GETREGS, c, 0, &r) || r.rip != (unsigned long)on_usr1, "INTERRUPT in a signal stop: next stop %x, rip %lx", st, (unsigned long)r.rip);
    FAILIF(PT(P_CONT, c, 0, 0) || wait_for(c, &st, 0, 3) != c || st != 6 << 8, "INTERRUPT in a signal stop: end %x", st);
    /* INTERRUPT of a call under PTRACE_SYSCALL: the stop at its exit is the answer, and the call goes on, also when the
     * tracer detaches there (strace -p ended with Ctrl-C while the program waits for input) */
    for (int how = 0; how < 2; how++) {
        int fd[2]; FAILIF(pipe(fd), "pipe");
        if (!(c = fork())) { char x = 0; close(fd[1]); errno = 0; long n = read(fd[0], &x, 1); _exit(n == 1 && x == 'x' ? 0 : errno); }
        settle(c); int in = 0, out = 0;
        FAILIF(PT(P_SEIZE, c, 0, O_SYSGOOD) || PT(P_INTERRUPT, c, 0, 0) || wait_for(c, &st, 0, 3) != c || event(st) != E_STOP, "INTERRUPT: %x", st);
        FAILIF(PT(P_SYSCALL, c, 0, 0) || wait_for(c, &in, 0, 3) != c || stopsig(in) != (SIGTRAP | 0x80) || PT(P_SYSCALL, c, 0, 0), "entry stop %x errno %d", in, errno);
        settle(c); FAILIF(PT(P_INTERRUPT, c, 0, 0) || wait_for(c, &out, 0, 3) != c || stopsig(out) != (SIGTRAP | 0x80), "INTERRUPT in a traced call: %x errno %d", out, errno);
        FAILIF(PT(how ? P_DETACH : P_CONT, c, 0, 0), "resume errno %d", errno);
        usleep(50000); pid_t w = waitpid(c, &st, WNOHANG | __WALL); FAILIF(w, "after the exit stop (%d): %x", how, st);
        FAILIF(write(fd[1], "x", 1) != 1 || wait_for(c, &st, 0, 3) != c || st, "the interrupted read (%d): %x", how, st);
        close(fd[0]); close(fd[1]);
    }
    printf("[64] PTRACE   %d kinds of sleep, %d stops, the slowest after %.1f ms\n", SL_COUNT, rounds, longest * 1000);
    return 0;
}

/* SIGHUP and SIGCONT for the stopped jobs of an orphaned process group: only from the exit that cut its last tie. what 0: a group
 * without a tie, one member stopped, another one ends: nothing happens; 1: the job's parent ends, a member of the group; 2: the
 * parent ends, not a member. */
static int case_hangup(void) {
    beat = shared_page(); FAILIF(!beat, "mmap");
    for (int what = 0; what < 3; what++) {
        int st = 0; beat->handled = beat->beats = 0; pid_t leader = fork();
        if (!leader) {
            signal(SIGHUP, on_usr1); if (setsid() < 0) _exit(1);
            pid_t c = fork();
            if (!what) {
                if (!c) for (;;) pause();
                settle(c); kill(c, SIGSTOP); if (waitpid(c, &st, WUNTRACED) != c || !WIFSTOPPED(st)) _exit(2);
                pid_t other = fork(); if (!other) _exit(0);
                if (waitpid(other, &st, 0) != other) _exit(3);
                usleep(50000); char state = task_state(c); kill(c, SIGKILL); waitpid(c, NULL, 0); _exit(beat->handled ? 4 : state == 'T' ? 0 : 5);
            }
            if (!c) {
                if (what == 1) setpgid(0, 0);
                pid_t job = fork();
                if (!job) { if (what == 2) setpgid(0, 0); raise(SIGSTOP); beat->beats = beat->handled + 1; _exit(0); }
                _exit(waitpid(job, &st, WUNTRACED) == job && WIFSTOPPED(st) ? 0 : 2);
            }
            if (waitpid(c, &st, 0) != c || st) _exit(6);
            for (int i = 0; i < 500 && !beat->beats; i++) usleep(10000);
            _exit(beat->beats == 2 ? 0 : 7);
        }
        FAILIF(waitpid(leader, &st, 0) != leader || st, "group without a tie (%d): status %x, %d hang-ups", what, st, (int)beat->handled);
    }
    return 0;
}

struct test_case { const char* name; int (*run)(void); };
static const struct test_case cases[] = {
    {"traceme-exec", case_traceme_exec}, {"legacy-exec", case_legacy_exec}, {"syscall", case_syscall}, {"breakpoint", case_breakpoint},
    {"hwbreak", case_hwbreak}, {"movss", case_movss}, {"events", case_events}, {"seize", case_seize}, {"kill", case_kill},
    {"ignored", case_ignored}, {"exitkill", case_exitkill}, {"threads", case_threads}, {"regs", case_regs}, {"sigmask", case_sigmask},
    {"sec-root-target", case_sec_root_target}, {"sec-nondumpable", case_sec_nondumpable}, {"sec-privdrop", case_sec_privdrop},
    {"sec-yama", case_sec_yama}, {"sec-setuid-exec", case_sec_setuid_exec},
    {"sigsuspend", case_sigsuspend}, {"attach-exec", case_attach_exec}, {"step-syscall", case_step_syscall},
    {"seccomp-trace", case_seccomp_trace}, {"exec-traced", case_exec_traced}, {"vfork", case_vfork}, {"kill-entry", case_kill_entry},
    {"asleep", case_asleep}, {"thread-parent", case_thread_parent},
    {"storm", case_storm}, {"early-end", case_early_end}, {"races", case_races}, {"auxv", case_auxv}, {"hangup", case_hangup},
};

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char* mode = argc > 1 ? argv[1] : "0";
    if (!strcmp(mode, "7")) return 7;                                                 /* exec target */
    if (!strcmp(mode, "b")) return *(volatile unsigned char*)bp_target == 0xCC ? 5 : 0;   /* a fresh exec's text */
    if (!strcmp(mode, "e")) return geteuid() == 0 ? 10 : 11;                              /* set-user-ID probe */
    if (!strcmp(mode, "i")) { kill(getpid(), SIGCHLD); return 9; }                       /* a default-ignored signal */
    if (!strcmp(mode, "s")) { prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0); sleeper_loop(); }   /* attach target */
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
