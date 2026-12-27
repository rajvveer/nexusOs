/* ptrace.c - Linux ptrace(2) for NexusOS (app3b, wave 3b). #included by process.c (it works on struct task / struct
 * process and the scheduler helpers there; build.py compiles only process.c).
 *
 * Requests: TRACEME, ATTACH, SEIZE (options), INTERRUPT, LISTEN, PEEK/POKE TEXT/DATA (forced writes: a breakpoint in
 * read-only text gets a private copy of the page - kernel.c space_access, never the shared page cache), PEEK/POKEUSER
 * (user_regs_struct incl. orig_rax/fs_base/gs_base, u_debugreg[0..7]), GETREGS/SETREGS, GETFPREGS/SETFPREGS,
 * GETREGSET/SETREGSET (NT_PRSTATUS, NT_PRFPREG, NT_X86_XSTATE), CONT, SYSCALL, SINGLESTEP (TF, reported as SIGTRAP
 * TRAP_TRACE; a step over a syscall instruction is reported at the syscall's exit as Linux), KILL, DETACH, SETOPTIONS,
 * GETEVENTMSG, GETSIGINFO/SETSIGINFO, PEEKSIGINFO, GETSIGMASK/SETSIGMASK, GET_SYSCALL_INFO, ARCH_PRCTL.
 * Stops (status = code << 8 | 0x7f): signal-delivery stops (also for ignored signals: signal.c keeps them queued for a
 * traced thread), group stops (SIGSTOP...; under SEIZE as PTRACE_EVENT_STOP, LISTEN waits in the group stop),
 * PTRACE_EVENT_STOP traps (INTERRUPT, a new SEIZE'd child, ATTACH/SEIZE of an already stopped thread - the request
 * waits until it is in the trap, Linux JOBCTL_TRAPPING), events FORK/VFORK/CLONE (the child is attached to the same
 * tracer before it runs: SIGSTOP, or EVENT_STOP under SEIZE), EXEC (else the legacy SIGTRAP), VFORK_DONE, EXIT,
 * SECCOMP (SECCOMP_RET_TRACE), and syscall-entry/exit stops (SIGTRAP | 0x80 with TRACESYSGOOD; at the entry stop
 * orig_rax may be changed or set to -1 to skip the call). The futex fast path is off for traced tasks.
 * Hardware breakpoints: u_debugreg[0..3] (user addresses only: a kernel address is EINVAL - CVE-2018-1000199), DR7
 * validated (no I/O breakpoints, aligned, execute = length 1), loaded on the CPU while the task runs
 * (ptrace_debug_switch); #DB runs on its own IST stack (entry.asm debug_entry: a MOV SS-delayed #DB on the first
 * instruction of a kernel entry - CVE-2018-8897 - is acknowledged there, a user #DB moves to the task stack).
 * Access: the attach checks of before (credentials_inspect_allowed: same uid/gid and dumpable, or CAP_SYS_PTRACE in
 * the tracee's user namespace; Yama ptrace_scope; Landlock); set-ID exec under ptrace runs without the privilege
 * (credentials_exec_traced with the link's recorded credentials).
 * PTRACE_INTERRUPT wakes a thread that sleeps in a system call as a signal would (signals_interrupt_pending): it stops on
 * the way to user mode and the call runs again, timed sleeps with their old deadline (task_restart_note).
 * Limits: SYSEMU and SECCOMP_GET_FILTER answer EIO; watchpoint hits by the kernel's own user copies are not reported. */

#define PT_TRACEME 0
#define PT_EVENT_FORK 1
#define PT_EVENT_VFORK 2
#define PT_EVENT_CLONE 3
#define PT_EVENT_EXEC 4
#define PT_EVENT_VFORK_DONE 5
#define PT_EVENT_EXIT 6
#define PT_EVENT_SECCOMP 7
#define PT_EVENT_STOP 128
#define PT_O_TRACESYSGOOD 0x1
#define PT_O_TRACEEXEC 0x10
#define PT_O_TRACEVFORKDONE 0x20
#define PT_O_TRACEEXIT 0x40
#define PT_O_TRACESECCOMP 0x80
#define PT_O_EXITKILL 0x100000
#define PT_O_MASK 0x1000FFU   /* SUSPEND_SECCOMP is EINVAL, as in a Linux without CONFIG_CHECKPOINT_RESTORE */
#define PT_TASK_SIZE_MAX 0x7FFFFFFFF000ULL
#define PT_TF (1ULL << 8)
#define PT_RF (1ULL << 16)
#define PT_FLAG_MASK 0x10DD5ULL   /* CF PF AF ZF SF TF DF OF RF: what a tracer may change (Linux FLAG_MASK without AC) */

enum { PTS_SIGNAL = 1, PTS_GROUP, PTS_TRAP, PTS_EVENT, PTS_SYSENTER, PTS_SYSEXIT, PTS_SECCOMP };
enum { PTM_CONT = 0, PTM_SYSCALL, PTM_STEP };
struct pt_siginfo { int32_t signo, error, code, pad; uint64_t data[14]; };   /* Linux siginfo_t (= signal.c info64) */
_Static_assert(sizeof(struct pt_siginfo) == 128, "siginfo ABI");
struct pt_user_regs { uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi, orig_rax, rip, cs, eflags, rsp, ss,
                      fs_base, gs_base, ds, es, fs, gs; };
_Static_assert(sizeof(struct pt_user_regs) == 216, "user_regs_struct ABI");
struct ptrace_state {          /* one per traced thread (task->pt), from attach to detach / release */
    uint32_t options; bool seized;
    uint32_t code; uint8_t kind;               /* the current stop: wait code and kind */
    uint64_t message;                          /* PTRACE_GETEVENTMSG */
    struct pt_siginfo info; bool info_set;     /* the stop's siginfo (SETSIGINFO may change it) */
    uint8_t mode; bool forced_tf;              /* resume mode; TF set by SINGLESTEP (cleared again at the next stop) */
    bool trap_pending, group_reported, listening, step_report, in_syscall;
    int64_t orig_rax;                          /* the system call of the stop (-1 none) */
    uint64_t seccomp_data;                     /* PTRACE_EVENT_SECCOMP: SECCOMP_RET_DATA */
    uint64_t dr[4], dr6, dr7;                  /* debug registers (DR6 virtual) */
};
unsigned ptrace_active;                        /* traced threads in the system: the hooks' predicted branch */
static unsigned ptrace_dr_tasks;               /* threads with enabled hardware breakpoints */
static uint8_t ptrace_dr_loaded[MAX_CPUS];     /* this CPU's debug registers hold a task's breakpoints */
static uint8_t ptrace_db_stacks[MAX_CPUS][1024] __attribute__((aligned(16)));   /* #DB IST stacks (entry.asm debug_entry) */
uint64_t ptrace_debug_stack_top(unsigned cpu) { return (uint64_t)(uintptr_t)&ptrace_db_stacks[cpu % MAX_CPUS][1024]; }
void signals_set_traced(struct signal_state* state, bool traced);   /* signal.c (app3b): keep ignored signals queued */
uint64_t signals_mask_get(struct signal_state* state); void signals_mask_set(struct signal_state* state, uint64_t mask);
bool signals_peek(struct signal_state* state, bool shared, uint64_t index, void* info);

static inline uint64_t dr_read6(void) { uint64_t v; __asm__ volatile("mov %%db6, %0" : "=r"(v)); return v; }
static inline void dr_write(unsigned n, uint64_t v) {
    switch (n) {
    case 0: __asm__ volatile("mov %0, %%db0" :: "r"(v)); break;
    case 1: __asm__ volatile("mov %0, %%db1" :: "r"(v)); break;
    case 2: __asm__ volatile("mov %0, %%db2" :: "r"(v)); break;
    case 3: __asm__ volatile("mov %0, %%db3" :: "r"(v)); break;
    case 6: __asm__ volatile("mov %0, %%db6" :: "r"(v)); break;
    default: __asm__ volatile("mov %0, %%db7" :: "r"(v)); break;
    }
}
static bool dr7_enabled(uint64_t dr7) { return (dr7 & 0xFF) != 0; }
/* Scheduler (process.c), after the FPU of the next task is restored: its breakpoints, or none. */
static void ptrace_debug_switch(struct task* t, unsigned cpu) {
    struct ptrace_state* pt = t->pt; bool want = pt && dr7_enabled(pt->dr7);
    cpu %= MAX_CPUS;
    if (!want && !ptrace_dr_loaded[cpu]) return;
    if (!want) { dr_write(7, 0); ptrace_dr_loaded[cpu] = 0; return; }
    dr_write(7, 0);
    for (unsigned i = 0; i < 4; i++) dr_write(i, pt->dr[i]);
    dr_write(6, 0xFFFF0FF0ULL);   /* the architectural reset value: B0-B3 and BS clear */
    uint64_t enable = (pt->dr7 & 0x55) | ((pt->dr7 & 0xAA) >> 1);   /* local enables only */
    dr_write(7, (pt->dr7 & 0xFFFF0000ULL) | enable | 0x400);
    ptrace_dr_loaded[cpu] = 1;
}
/* kernel.c: a #DB in kernel mode (a user watchpoint hit by a kernel user copy) - acknowledged, not reported. */
void ptrace_kernel_debug_trap(void) { dr_write(6, 0xFFFF0FF0ULL); }

/* The state lives from the first attach until the task is released (release_resources), never freed while the task can
 * run: the scheduler (debug registers) and trap64's lock-free paths read it without the big lock. Detached = reset. */
static void pt_reset(struct task* t) {   /* a tracee inside a stop still needs its system call number when it leaves (syscall-entry and seccomp stops) */
    int64_t call = t->traced_stop ? t->pt->orig_rax : -1;
    memset(t->pt, 0, sizeof(*t->pt)); t->pt->orig_rax = call;
}
static struct ptrace_state* pt_get(struct task* t) {
    if (!t->pt && (t->pt = kalloc(sizeof(*t->pt)))) memset(t->pt, 0, sizeof(*t->pt));
    if (t->pt) pt_reset(t);
    return t->pt;
}
/* In a ptrace stop and not resumed yet. A resumed tracee clears traced_stop itself, once it runs: until then it is not
 * stopped any more (Wine's server attaches to the same thread again 50 us after it let it go). */
static bool pt_stopped(struct task* t) { return t->traced_stop && t->traced_resume < 0; }
static void ptrace_state_free(struct task* t) {   /* release_resources: the task is gone */
    if (t->tracer && ptrace_active) ptrace_active--;   /* a traced leader its parent reaped (never collected through unlink) */
    t->tracer = NULL;
    struct ptrace_state* pt = t->pt; if (!pt) return;
    if (dr7_enabled(pt->dr7) && ptrace_dr_tasks) ptrace_dr_tasks--;
    t->pt = NULL; kfree(pt, sizeof(*pt));
}
/* debug.kstack: the rare ptrace and job-control events, one line each ("[64] PTRACE what tid=N") */
static void ptrace_note(const char* what, uint32_t tid, unsigned number) {
    bool boot_option(const char* word);
    static int on = -1; static unsigned lines;
    if (on < 0) on = boot_option("debug.kstack");
    if (!on || lines >= 200) return;
    lines++;
    char text[128]; unsigned n = 0;
    for (const char* c = "[64] PTRACE "; *c; c++) text[n++] = *c;
    for (const char* c = what; *c && n < 70; c++) text[n++] = *c;
    for (const char* c = " tid="; *c; c++) text[n++] = *c;
    char digits[12]; unsigned d = 0; do { digits[d++] = (char)('0' + tid % 10); tid /= 10; } while (tid);
    while (d) text[n++] = digits[--d];
    for (const char* c = " value="; *c; c++) text[n++] = *c;
    d = 0; do { digits[d++] = (char)('0' + number % 10); number /= 10; } while (number);
    while (d) text[n++] = digits[--d];
    text[n++] = '\n'; text[n] = 0; vga_print(text);
}
static void ptrace_resume(struct task* t, int signal) { t->traced_resume = (int8_t)signal; t->traced_resumed = native_clock_ns(); task_wake_channel(&t->traced_resume); }
static int ptrace_link(struct task* t, struct task* tracer) {
    int error; struct credentials* recorded = credentials_clone(current->credentials, false, &error); if (!recorded) return error;
    t->tracer = tracer; t->tracer_credentials = recorded; ptrace_active++; space_touch(t->space);
    if (t->signals) signals_set_traced(t->signals, true);
    return 0;
}
/* The link ends. An attach's SIGSTOP that the tracee has not taken yet goes with it: left queued, it would stop the whole
 * thread group once it is taken untraced. */
static void ptrace_unlink(struct task* t) {
    struct ptrace_state* pt = t->pt;
    if (t->attach_stop) {
        t->attach_stop = false;
        if (t->signals && t->state != ZOMBIE) { signals_discard_thread(t->signals, 1ULL << 18); ptrace_note("attach SIGSTOP dropped at unlink", t->pid, 19); }
    }
    if (pt) {   /* a stopped tracee resumes without the TF that SINGLESTEP set, without breakpoints and options */
        if (pt->forced_tf && t->traced_regs) t->traced_regs->flags &= ~PT_TF;
        if (dr7_enabled(pt->dr7) && ptrace_dr_tasks) ptrace_dr_tasks--;
        pt_reset(t);
    }
    if (t->tracer && ptrace_active) ptrace_active--;
    if (t->signals && t->state != ZOMBIE) signals_set_traced(t->signals, false);
    t->tracer = NULL; if (t->tracer_credentials) credentials_destroy(t->tracer_credentials); t->tracer_credentials = NULL;
}
static void ptrace_untrace(struct task* t) {   /* the tracer exited (terminate) */
    bool kill = t->pt && (t->pt->options & PT_O_EXITKILL) && t->state != ZOMBIE;
    ptrace_unlink(t); t->traced_exit = false;
    if (kill) signal_kernel(t->process, 9);
    if (pt_stopped(t)) ptrace_resume(t, 0);
}
static void ptrace_collect(struct task* t) { t->traced_exit = false; ptrace_unlink(t); zombies_pending = true; }
uint64_t task_ptrace_sender(void) { return current ? current->traced_sender : 0; }
bool task_ptraced(void) { return current && current->tracer && current->pt; }
/* The wait status of a ptrace stop (wait4: code << 8 | 0x7f; waitid: si_status = code). */
static uint32_t ptrace_wait_code(struct task* t) { return t->pt && t->pt->code ? t->pt->code : t->traced_signal; }

/* ---- stops ---- */
static void pt_notify_tracer(struct task* t, unsigned signal) {
    struct task* tracer = t->tracer; if (!tracer) return;
    struct task* recipient = tracer->state != ZOMBIE ? tracer : NULL;
    for (struct task* w = tasks; w; w = w->next) if (w->process == tracer->process && w->state != ZOMBIE) {
        task_wake_channel(w);
        if (!recipient || (signals_masked(recipient->signals, 17) && !signals_masked(w->signals, 17))) recipient = w;
    }
    /* SIGCHLD CLD_TRAPPED to the tracer's thread group, at a thread that does not block it (Linux
     * do_notify_parent_cldstop); a tracer asleep in sigsuspend/poll/select (gdb's event loop) must wake for it */
    if (recipient && recipient->signals && !signals_nocldstop(recipient->signals))
        signals_enqueue(recipient->signals, 17, 4, pid_number(t->identity, tracer->identity->space), credentials_kernel_id(t->credentials, false, 0), (int)signal, true);
    wake_process(tracer->process);
}
/* Stop the current thread for its tracer: code = the wait code (signal | event << 8, SIGTRAP | 0x80, ...). Returns the
 * signal the tracer resumed it with (0 none; -1 detached or killed meanwhile). The tracee's TF follows the resume. */
static bool pt_dying(void) { return task_exiting() || signals_kill_pending(); }
static int ptrace_stop(struct registers* r, uint32_t code, uint8_t kind, const struct pt_siginfo* info, bool exit_event) {
    struct task* t = current;
    if (!t || !t->tracer || !t->pt) return -1;
    if (exit_event ? signals_kill_pending() : pt_dying()) return -1;   /* no stop on the way out: a SIGKILL has already woken what it found stopped */
    struct ptrace_state* pt = t->pt;
    pt->code = code; pt->kind = kind; pt->info_set = true; pt->trap_pending = false;   /* any stop answers an INTERRUPT (Linux) */
    if (info) pt->info = *info;
    else {   /* Linux ptrace_do_notify: SIGTRAP with si_code = the code, the tracee's pid and uid */
        memset(&pt->info, 0, sizeof(pt->info)); pt->info.signo = 5; pt->info.code = (int32_t)code;
        pt->info.data[0] = (uint64_t)credentials_kernel_id(t->credentials, false, 0) << 32 | pid_number(t->process->identity, t->tracer->identity->space);
    }
    if (kind == PTS_GROUP && !pt->seized) pt->info_set = false;   /* GETSIGINFO EINVAL: how a tracer tells a group stop */
    if (kind == PTS_SIGNAL && code == 19) t->attach_stop = false;   /* the attach's stop is this one */
    t->traced_stop = true; t->traced_signal = (uint8_t)(code & 0x7F); t->traced_reported = false; t->traced_resume = -1; t->traced_regs = r;
    pt_notify_tracer(t, code & 0x7F);
    task_wake_channel(pt);   /* an ATTACH waiting for this trap (JOBCTL_TRAPPING) */
    while (t->traced_resume < 0 && t->tracer && !(exit_event ? signals_kill_pending() : pt_dying())) {
        sched_lock(); t->channel = &t->traced_resume; t->state = WAITING; rq_remove(t); wait_link(t); sched_unlock();
        task_yield();
        sched_lock(); wait_unlink(t); t->channel = NULL; sched_unlock();
    }
    int resume = t->traced_resume >= 0 ? t->traced_resume : -1;
    t->traced_stop = false; t->traced_regs = NULL; t->traced_resume = -1;
    pt = t->pt;   /* detached or the tracer exited meanwhile: no tracer (a DETACH's signal is still the resume value) */
    if (!t->tracer || !pt) return resume;   /* (another tracer may have attached before this thread ran: its state is a fresh one) */
    pt->code = 0; pt->kind = 0;
    if (pt->mode == PTM_STEP) { if (!(r->flags & PT_TF)) { r->flags |= PT_TF; pt->forced_tf = true; } }
    else if (pt->forced_tf) { r->flags &= ~PT_TF; pt->forced_tf = false; }
    return resume;
}
/* signal.c: a signal-delivery stop. *info may be replaced by SETSIGINFO; returns the signal to deliver (0 none). */
int task_ptrace_signal_stop(struct registers* r, void* info_raw) {
    struct pt_siginfo* info = info_raw; int number = info->signo;
    struct task* t = current;
    if (!t || !t->tracer || number == 9) return number;
    if (!t->pt) return number;
    int resume = ptrace_stop(r, (uint32_t)number, PTS_SIGNAL, info, false);
    if (resume < 0) return number == 19 || signals_kill_pending() ? 0 : number;   /* detached: as untraced; killed: by the SIGKILL */
    if (resume == number && t->tracer && t->pt && t->pt->info.signo == number) *info = t->pt->info;   /* SETSIGINFO */
    return resume;
}
int task_ptrace_stop(struct registers* r, int number) {   /* the old entry (kept for callers outside signal.c) */
    struct pt_siginfo info = {0}; info.signo = number; return task_ptrace_signal_stop(r, &info);
}
static void ptrace_event(struct registers* r, unsigned event, uint64_t message) {
    current->pt->message = message;
    ptrace_stop(r, 5 | event << 8, PTS_EVENT, NULL, event == PT_EVENT_EXIT);
}
/* signal.c, after the job-control wait point of every return to user mode: traps and group-stop reports. */
bool task_ptrace_jobctl(struct registers* r) {   /* true: it stopped (the caller looks again) */
    struct task* t = current; struct ptrace_state* pt = t ? t->pt : NULL;
    if (!pt || !t->tracer || task_exiting()) return false;
    struct process* p = t->process;
    if (pt->trap_pending) {
        pt->trap_pending = false;
        if (p->stopped) pt->group_reported = true;
        uint32_t code = pt->seized ? (p->stopped ? p->stop_signal : 5) | PT_EVENT_STOP << 8 : (p->stopped ? p->stop_signal : 19);
        ptrace_stop(r, code, p->stopped ? PTS_GROUP : PTS_TRAP, NULL, false);
        return true;
    }
    if (p->stopped && !p->exiting && !pt->group_reported) {
        pt->group_reported = true;
        ptrace_stop(r, pt->seized ? p->stop_signal | PT_EVENT_STOP << 8 : p->stop_signal, PTS_GROUP, NULL, false);
        return true;
    }
    if (!p->stopped && pt->group_reported) {
        bool was_listening = pt->listening; pt->group_reported = false; pt->listening = false;
        if (was_listening) { ptrace_stop(r, 5 | PT_EVENT_STOP << 8, PTS_TRAP, NULL, false); return true; }   /* LISTEN: the group stop ended */
    }
    return false;
}
/* process.c task_stop_point: a traced thread waits in a group stop only while LISTENing (the tracer runs it otherwise). */
static bool ptrace_trap_wanted(struct task* t) { return t->tracer && t->pt && t->pt->trap_pending; }   /* trap64's wake-IPI path */
bool task_trap_pending(void) { return current && ptrace_trap_wanted(current); }   /* signal.c: a sleeping call ends for it */
static bool ptrace_skips_group_stop(struct task* t) { return t->tracer && t->pt && (!t->pt->listening || t->pt->trap_pending); }

/* kernel.c, a user-mode #DB (1) or #BP (3) of a traced thread: SIGTRAP with Linux's si_code (int3 SI_KERNEL, single
 * step TRAP_TRACE, hardware breakpoint TRAP_HWBKPT) - gdb tells breakpoints from steps by it. No USER_FAULT trace. */
struct registers* task_ptrace_trap(struct registers* r) {
    struct ptrace_state* pt = current ? current->pt : NULL;
    int code = 0x80; uint64_t address = r->rip;
    if (r->vector == 1) {
        uint64_t dr6 = dr_read6(); dr_write(6, 0xFFFF0FF0ULL);
        if (dr6 & 0xF) {
            unsigned i = (unsigned)__builtin_ctzll(dr6 & 0xF); code = 4;
            if (pt) { address = pt->dr[i]; pt->dr6 = dr6 & 0x400F; if (!((pt->dr7 >> (16 + 4 * i)) & 3)) r->flags |= PT_RF; }   /* virtual DR6: this #DB's bits (Linux) */
        } else if (dr6 & 0x4000) {
            code = 2;
            if (pt) { pt->dr6 = 0x4000; if (pt->forced_tf) { r->flags &= ~PT_TF; pt->forced_tf = false; } }
        }
    } else address = r->rip - 1;
    return signal_fault(r, 5, code, address);
}

/* ---- system call stops (kernel.c native_dispatch / native_syscall_finish) ---- */
/* Before the call (and before seccomp, as Linux): true = skip it (rax holds what the tracer left, -ENOSYS by default). */
bool task_ptrace_syscall_enter(struct registers* r) {
    struct task* t = current; struct ptrace_state* pt = t ? t->pt : NULL;
    if (!pt || !t->tracer) return false;
    pt->in_syscall = false;
    if (pt->mode != PTM_SYSCALL) return false;
    int64_t nr = (int64_t)r->rax; pt->orig_rax = nr; r->rax = (uint64_t)-38;
    pt->in_syscall = true;
    int resume = ptrace_stop(r, 5 | ((t->pt && (t->pt->options & PT_O_TRACESYSGOOD)) ? 0x80 : 0), PTS_SYSENTER, NULL, false);
    pt = t->pt;
    if (resume > 0 && t->signals) signals_enqueue(t->signals, (uint64_t)resume, 0, 0, 0, 0, false);   /* Linux: a signal at a syscall stop is sent */
    if (!pt) { r->rax = (uint64_t)nr; return false; }
    if (pt->orig_rax < 0 || pt_dying()) return true;   /* a killed thread does not make the call. (After a detach at the entry stop it runs as that tracer left it, Linux) */
    r->rax = (uint64_t)pt->orig_rax; return false;
}
void task_ptrace_syscall_exit(struct registers* r, uint64_t call) {
    struct task* t = current; struct ptrace_state* pt = t ? t->pt : NULL;
    if (!pt || !t->tracer) return;
    bool entered = pt->in_syscall; pt->in_syscall = false;
    if (entered && pt->mode == PTM_SYSCALL) {
        pt->orig_rax = (int64_t)(call == (uint64_t)-1 ? (uint64_t)pt->orig_rax : call);
        int resume = ptrace_stop(r, 5 | ((pt->options & PT_O_TRACESYSGOOD) ? 0x80 : 0), PTS_SYSEXIT, NULL, false);
        if (resume > 0 && t->signals) signals_enqueue(t->signals, (uint64_t)resume, 0, 0, 0, 0, false);
        pt = t->pt; if (!t->tracer || !pt) return;
    }
    if (pt->mode == PTM_STEP && (r->flags & PT_TF) && call != 59 && call != 322) {   /* a step over the syscall instruction */
        struct pt_siginfo info = {0}; info.signo = 5; info.code = 2; info.data[0] = r->rip;
        pt->forced_tf = false; r->flags &= ~PT_TF;
        int resume = ptrace_stop(r, 5, PTS_SIGNAL, &info, false);
        if (resume > 0 && t->signals) signals_enqueue(t->signals, (uint64_t)resume, 0, 0, 0, 0, false);
    }
    if (t->pt) t->pt->orig_rax = -1;
}
/* seccomp.c, SECCOMP_RET_TRACE: 0 no tracer asked for it (ENOSYS), 1 run the (maybe changed) call, 2 skip it. */
int task_ptrace_seccomp(struct registers* r, uint32_t data) {
    struct task* t = current; struct ptrace_state* pt = t ? t->pt : NULL;
    if (!pt || !t->tracer || !(pt->options & PT_O_TRACESECCOMP)) return 0;
    pt->orig_rax = (int64_t)r->rax; pt->seccomp_data = data; pt->message = data; r->rax = (uint64_t)-38;
    ptrace_stop(r, 5 | PT_EVENT_SECCOMP << 8, PTS_SECCOMP, NULL, false);
    pt = t->pt; if (!pt || pt->orig_rax < 0 || pt_dying()) return 2;   /* skipped by the tracer, or killed (EXITKILL). (A tracer that detached or died here leaves the call to the filters, Linux) */
    r->rax = (uint64_t)pt->orig_rax; return 1;
}

/* ---- events: exec, clone/fork/vfork, exit ---- */
static uint32_t ptrace_visible_tid(struct task* t) { return t->tracer ? pid_number(t->identity, t->tracer->identity->space) : 0; }   /* as its tracer sees it */
static void ptrace_exec_event(struct registers* r, uint32_t former) {   /* task_exec, after the new image is in place; former: the thread's id before it took the leader's */
    struct task* t = current; struct ptrace_state* pt = t->pt;
    if (!pt || !t->tracer) return;
    signals_set_traced(t->signals, true);   /* exec made a new signal state */
    if (dr7_enabled(pt->dr7) && ptrace_dr_tasks) ptrace_dr_tasks--;
    memset(pt->dr, 0, sizeof(pt->dr)); pt->dr7 = 0; pt->dr6 = 0;   /* exec drops hardware breakpoints (Linux flush_thread) */
    ptrace_debug_switch(t, cpu_self()->index);
    if (pt->options & PT_O_TRACEEXEC) ptrace_event(r, PT_EVENT_EXEC, former);
    else if (!pt->seized) signals_enqueue(t->signals, 5, 0, 0, 0, 0, false);   /* the legacy post-exec SIGTRAP */
}
/* task_clone, before the child can run: attach it to the parent's tracer when the event is traced (or CLONE_PTRACE).
 * Returns the event to report in the parent, 0 none. */
static unsigned ptrace_clone_attach(struct task* child, uint64_t flags) {
    struct task* t = current; struct ptrace_state* pt = t->pt;
    if (pt && pt->forced_tf) child->initial.flags &= ~PT_TF;   /* the step of the parent, not of the child */
    if (!pt || !t->tracer || (flags & 0x00800000)) return 0;   /* CLONE_UNTRACED */
    unsigned event = (flags & 0x4000) ? PT_EVENT_VFORK : (flags & 0xFF) != 17 ? PT_EVENT_CLONE : PT_EVENT_FORK;
    bool traced = (pt->options >> event & 1) != 0;
    if (!traced && !(flags & 0x2000)) return 0;                   /* CLONE_PTRACE */
    int error; struct credentials* recorded = credentials_clone(t->tracer_credentials ? t->tracer_credentials : t->credentials, false, &error);
    if (!recorded) return 0;
    struct ptrace_state* cp = pt_get(child); if (!cp) { credentials_destroy(recorded); return 0; }
    cp->options = pt->options; cp->seized = pt->seized;
    child->tracer = t->tracer; child->tracer_credentials = recorded; ptrace_active++;
    signals_set_traced(child->signals, true);
    child->traced_resume = -1;
    if (cp->seized) cp->trap_pending = true;                       /* PTRACE_EVENT_STOP at its start */
    else if (!signals_enqueue(child->signals, 19, 0, 0, 0, 0, false)) child->attach_stop = true;   /* SIGSTOP: a signal-delivery stop at its start */
    return traced ? event : 0;
}
static void ptrace_clone_event(struct registers* r, unsigned event, uint32_t child_tid) {
    struct task* t = current;
    if (!event || !t->pt || !t->tracer) return;
    struct task* child = find(child_tid);
    uint32_t number = child ? pid_number(child->identity, t->tracer->identity->space) : 0;
    uint64_t saved = r->rax; r->rax = (uint64_t)-38;   /* inside the call (Linux: rax -ENOSYS, orig_rax the call) */
    t->pt->orig_rax = (int64_t)saved;
    ptrace_event(r, event, number);
    r->rax = saved; if (t->pt) t->pt->orig_rax = -1;
}
static void ptrace_vfork_done(struct registers* r, uint32_t child_tid, uint32_t number) {   /* number: the child as its parent sees it */
    struct task* t = current;
    if (!t->pt || !t->tracer || !(t->pt->options & PT_O_TRACEVFORKDONE)) return;
    struct task* child = find(child_tid);
    ptrace_event(r, PT_EVENT_VFORK_DONE, child ? pid_number(child->identity, t->tracer->identity->space) : number);
}
/* trap64, before terminate(): PTRACE_EVENT_EXIT with the exit status (a SIGKILL skips it, as Linux). */
void task_ptrace_exit_event(struct registers* r) {
    struct task* t = current;
    if (!t || !t->pt || !t->tracer || !(t->pt->options & PT_O_TRACEEXIT) || signals_kill_pending() || user_termination_signal == 9) return;
    uint64_t status = t->process->exiting ? (uint64_t)t->process->status : user_termination_signal ? user_termination_signal : (uint64_t)(user_result & 255) << 8;
    if (status == 9) return;
    ptrace_event(r, PT_EVENT_EXIT, status);
}

/* ---- registers ---- */
static void pt_get_regs(struct task* t, struct pt_user_regs* u) {
    struct registers* r = t->traced_regs; memset(u, 0, sizeof(*u)); if (!r) return;
    u->r15 = r->r15; u->r14 = r->r14; u->r13 = r->r13; u->r12 = r->r12; u->rbp = r->rbp; u->rbx = r->rbx; u->r11 = r->r11;
    u->r10 = r->r10; u->r9 = r->r9; u->r8 = r->r8; u->rax = r->rax; u->rcx = r->rcx; u->rdx = r->rdx; u->rsi = r->rsi; u->rdi = r->rdi;
    u->orig_rax = t->pt ? (uint64_t)t->pt->orig_rax : (uint64_t)-1;
    u->rip = r->rip; u->cs = r->cs; u->eflags = r->flags; u->rsp = r->rsp; u->ss = r->ss; u->fs_base = t->fs; u->gs_base = t->gs;
    if (t->pt && t->pt->forced_tf) u->eflags &= ~PT_TF;   /* a SINGLESTEP's TF is the kernel's (Linux TIF_FORCED_TF) */
}
static bool pt_canonical_user(uint64_t v) { return v < 0x800000000000ULL; }
/* One register by its user_regs_struct offset; Linux putreg's validation (EIO). */
static int pt_put_reg(struct task* t, uint64_t offset, uint64_t value) {
    struct registers* r = t->traced_regs; if (!r) return -5;
    switch (offset / 8) {
    case 0: r->r15 = value; return 0;  case 1: r->r14 = value; return 0;  case 2: r->r13 = value; return 0;  case 3: r->r12 = value; return 0;
    case 4: r->rbp = value; return 0;  case 5: r->rbx = value; return 0;  case 6: r->r11 = value; return 0;  case 7: r->r10 = value; return 0;
    case 8: r->r9 = value; return 0;   case 9: r->r8 = value; return 0;   case 10: r->rax = value; return 0; case 11: r->rcx = value; return 0;
    case 12: r->rdx = value; return 0; case 13: r->rsi = value; return 0; case 14: r->rdi = value; return 0;
    case 15: if (t->pt) t->pt->orig_rax = (int64_t)value; return 0;
    case 16: if (!pt_canonical_user(value)) return -5; r->rip = value; return 0;
    case 17: if (value != USER_CS && value != USER32_CS) return -5; r->cs = value; return 0;
    case 18: {
        uint64_t keep = t->pt && t->pt->forced_tf ? PT_TF : 0;
        if (t->pt && t->pt->forced_tf && (value & PT_TF)) { t->pt->forced_tf = false; keep = 0; }   /* the tracer's own TF now */
        r->flags = (r->flags & ~PT_FLAG_MASK) | (value & PT_FLAG_MASK) | keep; return 0;
    }
    case 19: if (!pt_canonical_user(value)) return -5; r->rsp = value; return 0;
    case 20: if (value != USER_DS) return -5; r->ss = value; return 0;
    case 21: if (value >= PT_TASK_SIZE_MAX) return -5; t->fs = value; return 0;
    case 22: if (value >= PT_TASK_SIZE_MAX) return -5; t->gs = value; return 0;
    case 23: case 24: case 25: case 26: return (value & 0xFFFF) == 0 || (value & 0xFFFF) == USER_DS ? 0 : -5;   /* data selectors: flat */
    }
    return -5;
}
static int pt_set_regs(struct task* t, const struct pt_user_regs* u) {
    struct registers* r = t->traced_regs; if (!r) return -5;
    if (!pt_canonical_user(u->rip) || !pt_canonical_user(u->rsp) || (u->cs != USER_CS && u->cs != USER32_CS) || u->ss != USER_DS ||
        u->fs_base >= PT_TASK_SIZE_MAX || u->gs_base >= PT_TASK_SIZE_MAX) return -5;
    const uint64_t* words = (const uint64_t*)u;
    for (unsigned i = 0; i < 23; i++) if (i != 18 && pt_put_reg(t, i * 8, words[i])) return -5;
    return pt_put_reg(t, 18 * 8, u->eflags);
}
/* Debug registers u_debugreg[n] (offset 848 + 8n). */
static uint64_t pt_get_dr(struct ptrace_state* pt, unsigned n) {
    return n < 4 ? pt->dr[n] : n == 6 ? pt->dr6 : n == 7 ? pt->dr7 : 0;
}
static int pt_dr7_check(struct ptrace_state* pt, uint64_t dr7, const uint64_t dr[4]) {
    for (unsigned i = 0; i < 4; i++) {
        if (!((dr7 >> (2 * i)) & 3)) continue;
        unsigned rw = (unsigned)(dr7 >> (16 + 4 * i)) & 3, len = (unsigned)(dr7 >> (18 + 4 * i)) & 3;
        uint64_t size = len == 0 ? 1 : len == 1 ? 2 : len == 3 ? 4 : 8;
        if (rw == 2 || (rw == 0 && len != 0)) return -22;   /* I/O breakpoints; an execute breakpoint has length 1 */
        if (dr[i] >= PT_TASK_SIZE_MAX || dr[i] + size > PT_TASK_SIZE_MAX || (dr[i] & (size - 1))) return -22;
    }
    (void)pt; return 0;
}
static int pt_put_dr(struct task* t, unsigned n, uint64_t value) {
    struct ptrace_state* pt = t->pt;
    if (n == 4 || n == 5) return -5;
    if (n < 4) {
        if (value >= PT_TASK_SIZE_MAX) return -22;   /* never a kernel address (CVE-2018-1000199, LTP ptrace08) */
        uint64_t dr[4]; memcpy(dr, pt->dr, sizeof(dr)); dr[n] = value;
        if (pt_dr7_check(pt, pt->dr7, dr)) return -22;
        pt->dr[n] = value;
    } else if (n == 6) pt->dr6 = value;
    else {
        if (value & 0xDC00ULL) return -22;   /* GD and the reserved bits 10-12, 14, 15 */
        int e = pt_dr7_check(pt, value, pt->dr); if (e) return e;
        bool was = dr7_enabled(pt->dr7), now = dr7_enabled(value);
        pt->dr7 = value & 0xFFFF03FFULL;
        if (now && !was) ptrace_dr_tasks++; else if (!now && was && ptrace_dr_tasks) ptrace_dr_tasks--;
    }
    return 0;
}
static uint64_t pt_peek_user(struct task* t, uint64_t offset) {
    if (offset < 216) { struct pt_user_regs u; pt_get_regs(t, &u); return ((uint64_t*)&u)[offset / 8]; }
    if (offset >= 848 && offset < 912) return pt_get_dr(t->pt, (unsigned)(offset - 848) / 8);
    return 0;
}
/* FPU state: saved in task->fpu (XSAVE standard format, or FXSAVE) whenever the tracee is switched out. */
uint32_t signals_mxcsr_mask(void);   /* signal.c */
static bool pt_fpu_bad(const uint8_t* fx) { return (*(const uint32_t*)(fx + 24) & ~signals_mxcsr_mask()) != 0; }   /* the restore would fault in the scheduler: EINVAL (Linux) */
static void pt_fpu_fixup(struct task* t) {
    memset(t->fpu + 464, 0, 48);   /* software-reserved bytes */
    if (xsave_mask) *(uint64_t*)(t->fpu + 512) |= 3;   /* XSTATE_BV: x87 and SSE come from the legacy area */
}
/* A copy to or from user memory may sleep (a page read from the disk, the big lock free meanwhile), and another thread
 * of the tracer can resume, kill and collect the tracee then: whatever touches the tracee after such a copy looks it up
 * again. NULL: gone, running or not ours (ESRCH). */
static struct task* pt_tracee(int64_t pid) {
    struct task* t = pid > 0 ? find(task_internal_pid((uint32_t)pid)) : NULL;
    return t && t->state != ZOMBIE && t->tracer == current && t->pt && pt_stopped(t) ? t : NULL;
}
static int pt_out(uint64_t address, const void* data, uint64_t size) { return accessible(address, size, true) && !copy_to_user((void*)address, data, size) ? 0 : -14; }
static int pt_in(void* data, uint64_t address, uint64_t size) { return accessible(address, size, false) && !copy_from_user(data, (const void*)address, size) ? 0 : -14; }
static int pt_regset(int64_t pid, unsigned type, uint64_t iov, bool set) {
    struct task* t;
    if (!accessible(iov, 16, true)) return -14;   /* iov_len is written back */
    uint64_t base = uget64(iov), length = uget64(iov + 8), size;
    if (type == 1) size = 216; else if (type == 2) size = 512; else if (type == 0x202 && xsave_mask) size = xsave_size; else return -22;
    uint64_t n = length < size ? length : size;
    if (set) {
        if (type == 1) {
            struct pt_user_regs in, u; if (n && pt_in(&in, base, n)) return -14;
            if (!(t = pt_tracee(pid))) return -3;
            pt_get_regs(t, &u); memcpy(&u, &in, n);
            int e = pt_set_regs(t, &u); if (e) return e;
        } else {
            if (n != size) return type == 2 ? -22 : -14;   /* whole areas only (Linux) */
            uint8_t* area = (void*)page_alloc(); if (!area) return -12;
            if (pt_in(area, base, n)) { page_free((uint64_t)area); return -14; }
            if (pt_fpu_bad(area)) { page_free((uint64_t)area); return -22; }
            if (type == 0x202) {   /* the XSAVE header must describe the standard format of this CPU's features */
                uint64_t bv = *(uint64_t*)(area + 512), comp = *(uint64_t*)(area + 520);
                bool reserved = false; for (unsigned i = 528; i < 576; i++) if (area[i]) reserved = true;
                if ((bv & ~xsave_mask) || comp || reserved) { page_free((uint64_t)area); return -22; }
                if (!(bv & 1)) { memset(area, 0, 24); area[0] = 0x7F; area[1] = 3; memset(area + 32, 0, 128); }   /* a clear bit: that part in its initial state */
                if (!(bv & 2)) memset(area + 160, 0, 256);
            }
            if (!(t = pt_tracee(pid))) { page_free((uint64_t)area); return -3; }
            memcpy(t->fpu, area, size); page_free((uint64_t)area); pt_fpu_fixup(t);
        }
    } else {
        if (!(t = pt_tracee(pid))) return -3;
        if (type == 1) {
            struct pt_user_regs u; pt_get_regs(t, &u);
            if (n && pt_out(base, &u, n)) return -14;
        } else {
            uint8_t* area = (void*)page_alloc(); if (!area) return -12;
            memcpy(area, t->fpu, size);
            if (type == 0x202) { memset(area + 464, 0, 48); *(uint64_t*)(area + 464) = xsave_mask; }   /* xstate_fx_sw[0] = XCR0 (gdb reads it) */
            else memset(area + 464, 0, 48);
            int bad = n && pt_out(base, area, n); page_free((uint64_t)area);
            if (bad) return -14;
        }
    }
    return pt_out(iov + 8, &n, 8);
}

/* Yama LSM (ptrace_scope >= 1): a tracer may PTRACE_ATTACH only to its own descendant, or with CAP_SYS_PTRACE over
 * the tracee's namespace, or when the tracee allowed it with prctl(PR_SET_PTRACER) (a pid or PR_SET_PTRACER_ANY). */
static bool yama_attach_allowed(struct task* tracer, struct task* tracee) {
    if (yama_ptrace_scope <= 0) return true;
    if (yama_ptrace_scope >= 3) return false;   /* no attach at all */
    if (credentials_capable(tracer->credentials, credentials_namespace(tracee->credentials), 19)) return true;
    if (yama_ptrace_scope == 2) return false;   /* admin-only attach */
    struct process* cp = tracee->process;
    for (struct process* a = find_process(cp->parent); a; a = find_process(a->parent))
        if (a == tracer->process) return true;                   /* tracer is an ancestor of the tracee */
    if (cp->ptracer_any) return true;
    if (cp->ptracer)
        for (struct process* a = tracer->process; a; a = find_process(a->parent))
            if (a->pid == cp->ptracer) return true;              /* the declared ptracer or its descendants */
    return false;
}
/* ATTACH/SEIZE of a thread in a group stop: it re-traps into the ptrace stop before the request returns. */
static void pt_wait_trapped(uint32_t tid) {
    uint64_t until = native_clock_ns() + 2000000000ULL;   /* 2 s at most (it only has to leave its job-control wait) */
    for (struct task* t; (t = find(tid)) && t->state != ZOMBIE && t->tracer == current && t->pt && !pt_stopped(t) && t->process->stopped && native_clock_ns() < until;)
        if (task_wait_until(t->pt, native_clock_ns() + 10000000ULL) == -4) task_yield();   /* a pending signal of ours must not spin it */
}

/* TRACEME's tracer: the thread that forked this process while it lives (Linux real_parent; Go's debugger forks from a
 * locked thread and traces from it), else the leader, else another thread of that process. */
static struct task* pt_parent_thread(struct process* p) {
    struct process* up = find_process(p->parent); if (!up) return NULL;
    struct task* t = p->forker ? find(p->forker) : NULL; if (t && t->process == up && t->state != ZOMBIE) return t;
    if ((t = find(p->parent)) && t->state != ZOMBIE) return t;
    for (t = tasks; t; t = t->next) if (t->process == up && t->state != ZOMBIE && !t->io_worker) return t;
    return NULL;
}
int64_t task_ptrace(uint64_t request, int64_t pid, uint64_t address, uint64_t data) {
    if (!current) return -3;
    if (request == PT_TRACEME) {   /* the parent traces this thread */
        struct task* parent = pt_parent_thread(current->process);
        if (!parent || current->tracer) return -1;
        if (!credentials_traceme_allowed(parent->credentials, current->credentials)) return -1;
        if (!pt_get(current)) return -12;
        int error = ptrace_link(current, parent); if (error) return error;
        current->traced_resume = -1; return 0;
    }
    struct task* t = pid > 0 ? find(task_internal_pid((uint32_t)pid)) : NULL;
    if (!t || t->state == ZOMBIE) return -3;
    if (request == 16 || request == 0x4206) {   /* PTRACE_ATTACH, PTRACE_SEIZE */
        bool seize = request == 0x4206;
        if (seize && (address || (data & ~(uint64_t)PT_O_MASK))) return address ? -5 : -22;
        if (t->process == current->process || t->tracer) return -1;
        if (t->io_worker) return -1;   /* io-wq workers are kernel threads of their process (Linux PF_IO_WORKER) */
        if (!credentials_inspect_allowed(t->credentials, space_dumpable(t->space))) return -1;
        if (!yama_attach_allowed(current, t)) return -1;   /* Yama ptrace_scope: ancestor / CAP_SYS_PTRACE / PR_SET_PTRACER */
        if (!landlock_ptrace_allowed(current->credentials, t->credentials)) return -1;   /* Landlock: the same or a nested domain */
        struct ptrace_state* pt = pt_get(t); if (!pt) return -12;
        pt->seized = seize; pt->options = seize ? (uint32_t)data : 0;
        int error = ptrace_link(t, current); if (error) { memset(pt, 0, sizeof(*pt)); return error; }
        /* A tracee still inside its previous stop (resumed by that tracer's DETACH, not yet run) leaves it by itself
         * (traced_resume >= 0) and clears traced_stop: re-arming it here would park it there for good, unreported. */
        if (!t->traced_stop) t->traced_resume = -1;
        else ptrace_note(t->state == WAITING ? "attach during the previous stop (asleep), us since its resume" : t->on_cpu ? "attach during the previous stop (on a cpu), us since its resume" : "attach during the previous stop (runnable), us since its resume", t->pid, (unsigned)((native_clock_ns() - t->traced_resumed) / 1000));
        if (!seize) {   /* a thread-directed SIGSTOP brings it into a ptrace stop */
            error = signals_enqueue(t->signals, 19, 0, pid_number(current->process->identity, t->identity->space), task_kernel_uid(), 0, false);
            if (error) { ptrace_unlink(t); return error; }
            t->attach_stop = true;
        }
        if (t->process->stopped) pt->trap_pending = true;   /* already in a group stop: re-trap for the tracer */
        sched_lock(); if (t->state == WAITING) task_ready(t); else if (t->on_cpu && t != current) kick(t); sched_unlock();
        if (t->process->stopped) pt_wait_trapped(t->pid);
        return 0;
    }
    if (t->tracer != current || !t->pt) return -3;
    struct ptrace_state* pt = t->pt;
    bool stopped = pt_stopped(t);
    if (request == 8) { signal_kernel(t->process, 9); return 0; }   /* PTRACE_KILL: works on a running tracee too (Linux) */
    if (request == 0x4207) {   /* PTRACE_INTERRUPT (SEIZE only): EVENT_STOP at its next return to user mode, in a stop: after that one */
        if (!pt->seized) return -5;
        pt->trap_pending = true;
        if (!stopped) {   /* a disk wait goes on: the trap is taken at its end */
            sched_lock(); if (t->state == WAITING && !t->uninterruptible) task_ready(t); else if (t->on_cpu && t != current) kick(t); sched_unlock();
        }
        return 0;
    }
    /* Linux refuses to detach from a tracee that is not stopped. While the attach's own SIGSTOP is still on its way the
     * detach is taken back with it: Wine's server gives a slow thread up after 3 s and takes ESRCH for a dead thread. */
    if (!stopped && request == 17 && t->attach_stop && !pt->forced_tf) { ptrace_note("detach before the stop", t->pid, 0); ptrace_unlink(t); return 0; }
    if (!stopped) return -3;   /* everything else needs the tracee in a ptrace stop (Linux ptrace_check_attach) */
    /* Linux ptrace_access_vm: the memory of a non-dumpable image (an unreadable or set-ID exec, also one made after
     * the attach) is closed to a tracer without CAP_SYS_PTRACE over the tracee's namespace */
    bool memory = space_dumpable(t->space) || credentials_capable(current->credentials, credentials_namespace(t->credentials), 19);
    switch (request) {
    case 1: case 2: {   /* PEEKTEXT, PEEKDATA: the word is stored at data */
        uint64_t word; if (!memory || space_access(t->space, address, &word, 8, false) != 8) return -5;
        return pt_out(data, &word, 8);
    }
    case 4: case 5: return memory && space_access(t->space, address, &data, 8, true) == 8 ? 0 : -5;   /* POKETEXT, POKEDATA */
    case 3: {   /* PEEKUSER: struct user (928 bytes): user_regs_struct at 0, u_debugreg[8] at 848, the rest reads 0 */
        if ((address & 7) || address >= 928) return -5;
        uint64_t word = pt_peek_user(t, address); return pt_out(data, &word, 8);
    }
    case 6:   /* POKEUSER */
        if ((address & 7) || address >= 928) return -5;
        if (address < 216) return pt_put_reg(t, address, data);
        if (address >= 848 && address < 912) return pt_put_dr(t, (unsigned)(address - 848) / 8, data);
        return -5;
    case 12: {   /* GETREGS */
        struct pt_user_regs u; pt_get_regs(t, &u); return pt_out(data, &u, sizeof(u));
    }
    case 13: {   /* SETREGS */
        struct pt_user_regs u; if (pt_in(&u, data, sizeof(u))) return -14;
        return (t = pt_tracee(pid)) ? pt_set_regs(t, &u) : -3;
    }
    case 14: {   /* GETFPREGS: user_fxsr_struct (512 bytes) */
        uint8_t fx[512]; memcpy(fx, t->fpu, 512); memset(fx + 464, 0, 48); return pt_out(data, fx, 512);
    }
    case 15: {   /* SETFPREGS */
        uint8_t fx[512]; if (pt_in(fx, data, 512)) return -14;
        if (pt_fpu_bad(fx)) return -22;
        if (!(t = pt_tracee(pid))) return -3;
        memcpy(t->fpu, fx, 512); pt_fpu_fixup(t); return 0;
    }
    case 0x4204: case 0x4205: return pt_regset(pid, (unsigned)address, data, request == 0x4205);   /* GETREGSET, SETREGSET */
    case 7: case 24: case 9: case 17: {   /* CONT, SYSCALL, SINGLESTEP, DETACH (with an optional signal to deliver) */
        if (data > 64) return -5;
        t->traced_sender = (uint64_t)task_kernel_uid() << 32 | pid_number(current->identity, t->identity->space);
        if (request == 17) {
            if (dr7_enabled(pt->dr7)) { pt->dr7 = 0; if (ptrace_dr_tasks) ptrace_dr_tasks--; }
            ptrace_unlink(t); ptrace_resume(t, (int)data); return 0;
        }
        pt->mode = request == 24 ? PTM_SYSCALL : request == 9 ? PTM_STEP : PTM_CONT;
        pt->listening = false;
        ptrace_resume(t, (int)data); return 0;
    }
    case 0x4208:   /* PTRACE_LISTEN: a SEIZE'd tracee in a group stop stays stopped; the tracer hears of its end */
        if (!pt->seized || (pt->kind != PTS_GROUP && pt->kind != PTS_TRAP)) return -5;   /* an EVENT_STOP (Linux: also when the group stop already ended - it re-traps at once) */
        pt->listening = true; ptrace_resume(t, 0); return 0;
    case 0x4200:   /* PTRACE_SETOPTIONS */
        if (data & ~(uint64_t)PT_O_MASK) return -22;
        pt->options = (uint32_t)data; return 0;
    case 0x4201:   /* PTRACE_GETEVENTMSG */
    { uint64_t message = pt->message; return pt_out(data, &message, 8); }
    case 0x4202: {   /* PTRACE_GETSIGINFO */
        if (!pt->info_set) return -22;   /* a group stop has no siginfo (how strace tells it from a signal-delivery stop) */
        struct pt_siginfo info = pt->info; return pt_out(data, &info, sizeof(info));
    }
    case 0x4203: {   /* PTRACE_SETSIGINFO */
        if (!pt->info_set) return -22;
        struct pt_siginfo info; if (pt_in(&info, data, sizeof(info))) return -14;
        if (!(t = pt_tracee(pid))) return -3;
        t->pt->info = info; return 0;
    }
    case 0x420E: {   /* PTRACE_GET_SYSCALL_INFO: op, arch, ip, sp, then entry/exit/seccomp data */
        struct registers* r = t->traced_regs; uint8_t out[88]; memset(out, 0, sizeof(out)); uint64_t size = 24;
        out[0] = pt->kind == PTS_SYSENTER ? 1 : pt->kind == PTS_SYSEXIT ? 2 : pt->kind == PTS_SECCOMP ? 3 : 0;
        *(uint32_t*)(out + 4) = 0xC000003EU;   /* AUDIT_ARCH_X86_64 */
        if (r) { *(uint64_t*)(out + 8) = r->rip; *(uint64_t*)(out + 16) = r->rsp; }
        if (r && (out[0] == 1 || out[0] == 3)) {
            *(uint64_t*)(out + 24) = (uint64_t)pt->orig_rax;
            const uint64_t args[6] = {r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9}; memcpy(out + 32, args, sizeof(args));
            if (out[0] == 3) { *(uint32_t*)(out + 80) = (uint32_t)pt->seccomp_data; size = 84; } else size = 80;
        } else if (r && out[0] == 2) { *(int64_t*)(out + 24) = (int64_t)r->rax; out[32] = (int64_t)r->rax < 0 && (int64_t)r->rax >= -4095; size = 33; }
        uint64_t n = address < size ? address : size;
        return n && pt_out(data, out, n) ? -14 : (int64_t)size;
    }
    case 0x420A: case 0x420B: {   /* PTRACE_GETSIGMASK, PTRACE_SETSIGMASK: address = sizeof(sigset_t) */
        if (address != 8) return -22;
        uint64_t mask = signals_mask_get(t->signals);
        if (request == 0x420A) return pt_out(data, &mask, 8);
        if (pt_in(&mask, data, 8)) return -14;
        if (!(t = pt_tracee(pid))) return -3;
        signals_mask_set(t->signals, mask); return 0;
    }
    case 0x4209: {   /* PTRACE_PEEKSIGINFO: address = {off, flags (SHARED 1), nr}; the queued siginfos to data */
        struct { uint64_t off; uint32_t flags; int32_t nr; } want; if (pt_in(&want, address, 16)) return -14;
        if ((want.flags & ~1U) || want.nr < 0 || want.off > 0x7FFFFFFF) return -22;
        int64_t done = 0; struct pt_siginfo info;
        for (; done < want.nr; done++) {
            if (!(t = pt_tracee(pid))) return done ? done : -3;
            if (!signals_peek(t->signals, want.flags & 1, want.off + (uint64_t)done, &info)) break;
            if (pt_out(data + (uint64_t)done * 128, &info, 128)) return done ? done : -14;
        }
        return done;
    }
    case 30: {   /* PTRACE_ARCH_PRCTL: data = ARCH_SET_GS/SET_FS/GET_FS/GET_GS, address = the value or where to store it */
        if (data == 0x1001 || data == 0x1002) { if (address >= PT_TASK_SIZE_MAX) return -1; if (data == 0x1002) t->fs = address; else t->gs = address; return 0; }
        if (data == 0x1003 || data == 0x1004) { uint64_t base = data == 0x1003 ? t->fs : t->gs; return pt_out(address, &base, 8); }
        return -22;
    }
    }
    return -5;
}
