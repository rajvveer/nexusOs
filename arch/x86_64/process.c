/* Preemption and blocking kernel continuations on every CPU, under the big kernel lock (smp.c). */
#include "native.h"
#include "rust_core.h"
#include "netns.h"
#include "gpu.h"
#include "swap.h"
#include "kdebug.h"   /* watchdog, crash log, debug-kernel checks (stab3) */
#include "perfprof.h"
#include "nobkl.h"    /* system calls without the big kernel lock */
void smp_tlb_idle_exit(void);   /* smp.c: lazy TLB of halted CPUs */
#include "uaccess.h"  /* uaccess_smap_violation (unlocked user-copy faults) */
#include "cgroup.h"
#include "../../kernel/string.h"
#include "../../kernel/fat32.h"
#include "../../kernel/vga.h"

#define STACK_BYTES (17 * 4096ULL)
enum task_state { RUNNABLE, WAITING, ZOMBIE };
struct resource_limit { uint64_t soft, hard; };
/* RLIMIT_DATA, RLIMIT_NOFILE, RLIMIT_AS, RLIMIT_MEMLOCK (8 MiB, the Linux default since 5.16) */
static const struct resource_limit initial_limits[] = {{~0ULL, ~0ULL}, {1024, 1048576}, {~0ULL, ~0ULL}, {8ULL << 20, 8ULL << 20}};
/* Linux defaults of the others: CPU, FSIZE, STACK (fixed 8 MiB stack, reported), CORE (no core dumps are written), RSS and LOCKS
 * (not enforced by Linux either), NPROC (fork/clone), SIGPENDING, MSGQUEUE, NICE, RTPRIO, RTTIME. */
static const struct resource_limit default_limits[16] = {{~0ULL, ~0ULL}, {~0ULL, ~0ULL}, {0, 0}, {NATIVE_STACK_SIZE, ~0ULL}, {0, ~0ULL}, {~0ULL, ~0ULL},
    {63408, 63408}, {0, 0}, {0, 0}, {0, 0}, {~0ULL, ~0ULL}, {63408, 63408}, {819200, 819200}, {0, 0}, {0, 0}, {~0ULL, ~0ULL}};
struct process {
    struct process* next;
    struct pid_identity *identity, *group_id, *session_id;
    uint32_t pid, parent, group, session, threads, uid;
    uint32_t forker;                            /* the parent's thread that made it (PTRACE_TRACEME's tracer) */
    uint64_t cpu_ns;
    struct resource_limit limits[4];
    struct resource_limit other_limits[16];   /* every other RLIMIT_* by number (default_limits) */
    bool executed, exiting, subreaper;
    int status;
    /* Job control (stopped thread group, pending wait reports) and resource usage (getrusage/wait4). */
    bool stopped; uint8_t stop_signal, report; /* report: 1 stopped, 2 continued, not yet waited for */
    struct terminal* terminal;                 /* controlling terminal (NULL: none) */
    uint64_t faults, voluntary, involuntary, maxrss_kb;
    uint64_t child_cpu_ns, child_faults, child_voluntary, child_involuntary, child_maxrss_kb;
    int16_t oom_score_adj;                     /* /proc/pid/oom_score_adj */
    uint64_t alarm_deadline, alarm_interval;   /* ITIMER_REAL (native_clock_ns; 0: disarmed) */
    uint32_t ptracer; bool ptracer_any;        /* Yama PR_SET_PTRACER: the pid (or any) allowed to ptrace this process */
    uint32_t ns_slot[2];                        /* network / IPC namespace (namespaces.c slots; 0 = initial) */
    uint8_t exit_signal;                        /* clone/clone3 exit_signal to the parent (SIGCHLD after reparenting) */
    bool net_shadow;                            /* PR_NEXUS_NET_SHADOW: network configuration changes take no effect (netlink.c) */
    unsigned io_workers;                        /* kabi3: io_uring worker threads among `threads` (task_io_worker) */
    uint8_t prctl_flags;                        /* kabi3: 1 THP_DISABLE, 2 IO_FLUSHER, 16 MEMORY_MERGE */
    char exit_comm[16]; uint32_t exit_gid; uint8_t exit_cpu;   /* kabi3: what /proc/PID/stat|status show of the zombie (task_zombie_info) */
    uint8_t exit_policy, exit_rt_priority; int8_t exit_nice; bool exit_reset_on_fork;   /* kabi3 r3: sched_get* of the zombie */
    uint16_t exit_ioprio; uint32_t exit_cpu_mask;                                          /* kabi3 r3: ioprio_get, sched_getaffinity */
    uint64_t exec_id, parent_exec_id;           /* task_exec_id: new at every execve; that of the parent when it made this process */
    uint64_t user_ticks, system_ticks;          /* abi3b: timer ticks that found it in user / kernel mode (cpu_ns split: system_part) */
    uint64_t child_stime_ns;                    /* abi3b: the system share of child_cpu_ns */
    uint64_t xcpu_sent_s;                       /* abi3b: RLIMIT_CPU - the CPU second of the last SIGXCPU (0: none yet) */
};
struct task {
    struct task* next;
    struct process* process;
    struct task *vfork_parent, *vfork_child;
    struct address_space* space;
    struct address_space* exec_space;   /* cont3: the image execve is building (prepare_image); kept active across sleeps */
    uint32_t net_slot;                  /* net3b: this thread's network namespace (namespaces.c slot; per thread, as Linux) */
    void* net_ctx;                      /* net3b: the namespace its network code entered (netns.c net_enter), NULL: net_slot's */
    struct descriptor_table* descriptors;
    struct filesystem_state* filesystem;
    struct signal_state* signals;
    struct credentials* credentials;
    struct pid_identity* identity;
    struct pid_namespace* children_namespace;
    uint64_t kernel_rsp, allocation, fs, gs, clear_tid;
    uint64_t deadline;
    uint64_t cpu_ns, run_started, quota_charged;   /* (cpu.max: its run is charged up to here) */
    struct futex_key futex;
    uint32_t futex_mask;
    bool futex_waiting, timed_out;
    void* channel;
    uint32_t pid;
    enum task_state state;
    int status;
    struct registers initial;
    uint8_t fpu[FPU_AREA_BYTES] __attribute__((aligned(64)));
    struct kstr* executable;            /* abi3b: kpath.c kstr (PATH_MAX names; fork/clone share it) */
    uint64_t executable_inode;
    bool executable_deleted;
    uint8_t devices_group;
    struct memory_file* exe_memory;     /* exec'd from a memfd (fexecve): /proc/PID/exe reopens it (crun, runc) */
    int8_t nice; uint8_t policy, rt_priority; /* setpriority / sched_setscheduler */
    bool reset_on_fork;                         /* kabi3: SCHED_RESET_ON_FORK */
    uint8_t pdeath;                             /* PR_SET_PDEATHSIG (0: none); not inherited */
    bool notsc;                                 /* abi3b: prctl(PR_SET_TSC, PR_TSC_SIGSEGV) - CR4.TSD while it runs (Linux TIF_NOTSC) */
    uint64_t dl_runtime, dl_deadline, dl_period; /* abi3b: SCHED_DEADLINE parameters (policy 6; task_sched_deadline) */
    uint64_t kret_rip;                          /* abi3b: where the last system call or exception returned to user mode (system-time ticks) */
    struct registers* syscall_frame; int64_t syscall_nr;   /* kabi3: the system call in progress (/proc/PID/syscall) */
    uint64_t restart_deadline, restart_rip, restart_rsp; int64_t restart_call; bool restart_armed;   /* task_restart_note */
    uint32_t cpu_mask;                          /* kabi3: sched_setaffinity (CPU indexes; 0 = every CPU) */
    uint64_t runnable_since;                    /* when it last became ready to run */
    uint64_t vruntime;                          /* weighted CPU time (fair scheduling) */
    struct task *rq_next, *rq_prev;             /* run queue (state == RUNNABLE) */
    struct task *w_next, *w_prev;               /* wait-channel bucket */
    struct task *fx_next, *fx_prev;             /* futex bucket */
    struct task *tw_next, *tw_prev;             /* timed waiters */
    bool on_rq, w_linked, fx_linked, tw_linked;
    bool on_cpu; uint8_t cpu;                   /* running (or switching) on cpus[cpu] */
    unsigned w_bucket, fx_bucket;
    char comm[16];                              /* PR_SET_NAME */
    uint64_t faults, voluntary, involuntary;    /* RUSAGE_THREAD */
    uint64_t started;                           /* native_clock_ns() at creation (/proc stat starttime) */
    struct user_segments seg;                   /* TLS descriptors, DS/ES/FS/GS selectors (segments.c) */
    struct task* tracer;                        /* ptrace: the attached tracer thread */
    struct credentials* tracer_credentials;     /* recorded when the link was made (Linux ptracer_cred) */
    struct ptrace_state* pt;                    /* app3b: ptrace state of a traced thread (ptrace.c) */
    bool traced_stop, traced_reported; uint8_t traced_signal; int8_t traced_resume; struct registers* traced_regs;
    bool traced_exit;                           /* a zombie whose exit its tracer has not collected yet */
    bool attach_stop;                           /* the SIGSTOP of PTRACE_ATTACH is queued and not yet taken */
    uint64_t traced_resumed;                    /* native_clock_ns() of the last ptrace resume (debug.kstack notes) */
    bool io_free;                               /* in a system call that never reaches a filesystem (blockio.c) */
    bool in_call, user_access;                  /* inside a system call's handler; that handler waits for a user page (blockio.c) */
    uint64_t starved;                           /* a handler's user access found no memory: page | write (kernel.c page_resolve_held) */
    uint64_t daemon_patience, daemon_until;     /* it waits for FUSE daemons on everybody's behalf: so long for each answer, until then for all (0: no limit) */
    struct call_files call_files;               /* descriptions the running system call looked up (kernel.c call_keep) */
    bool uninterruptible;                       /* in task_sleep_uninterruptible (disk waits): /proc shows 'D' */
    uint64_t traced_sender;                     /* uid << 32 | pid of the tracer that resumed it (injected signals) */
    uint8_t seccomp_mode;                       /* seccomp.c: 0 disabled, 1 strict, 2 filter */
    struct seccomp_filter* seccomp_filters;     /* newest filter; ->prev chains to older ones (shared, refcounted) */
    uint32_t persona;                           /* personality(2): ADDR_NO_RANDOMIZE etc.; survives fork and execve */
    uint64_t slack, slack_default;              /* timer slack in ns (PR_SET_TIMERSLACK; 0: 50 us); survives execve */
    const struct clone3_request* clone3;        /* clone3 in progress (pidfd.c): the caller's frame, pidfd, extra flags */
    uint16_t mempolicy, ioprio;                 /* set_mempolicy mode|flags, ioprio_set value (kabi.c); inherited */
    uint16_t prof_bucket;                       /* perfprof.c (boot option perf.prof): why it last entered the kernel */
    uint64_t prof_entry;                        /* perfprof.c: when that system call entered (pid 1's slow calls are logged) */
    struct task_rseq rseq;                      /* kabi3: rseq(2) registration (kabi3.c) */
    bool zapped, io_worker;                     /* kabi3: must exit (exec de_thread, io-wq cancel); an io_uring worker */
    struct cgroup* cgroup;                      /* cgroup v2 membership (cgroup.c; NULL: kernel thread = root) */
    struct cgroup_ns* cgns;                     /* cgroup namespace (NULL: the initial one) */
    struct uts_ns* uts;                         /* UTS namespace (uts.c; NULL: the initial one) */
    bool cg_parked;                             /* parked by the freezer at the return to user mode */
    struct open_file* fixed_files[2];           /* iouring.c: the files of the request it runs (IOURING_FIXED_FD) */
};
static void ptrace_resume(struct task* t, int signal);
static bool init_ignores(struct process* p, struct signal_state* state, uint64_t number);
static void ptrace_note(const char* what, uint32_t tid, unsigned number);
static void ptrace_state_free(struct task* t); static uint32_t ptrace_wait_code(struct task* t); static bool ptrace_skips_group_stop(struct task* t);   /* app3b: ptrace.c */
static bool ptrace_trap_wanted(struct task* t);
static void ptrace_exec_event(struct registers* r, uint32_t former); static uint32_t ptrace_visible_tid(struct task* t); static unsigned ptrace_clone_attach(struct task* child, uint64_t flags);
bool signals_kill_pending(void); static void ptrace_clone_event(struct registers* r, unsigned event, uint32_t child_tid); static void ptrace_vfork_done(struct registers* r, uint32_t child_tid, uint32_t number);
static void ptrace_untrace(struct task* t);
static int task_kill_other_threads(void);
void signals_block_all(struct signal_state* state);
static void ptrace_collect(struct task* t);
/* credentials.c (Linux cap_ptrace_traceme, LSM_UNSAFE_PTRACE) */
bool credentials_traceme_allowed(struct credentials* tracer, struct credentials* target);
struct credentials* credentials_exec_traced(struct credentials* source, struct credentials* tracer, struct address_space* space);
_Static_assert(sizeof(struct task) <= 4096, "task allocation size");
static struct task *tasks;
static struct process* processes;
static unsigned population;   /* linked tasks and process records (nproc_exceeded) */
int yama_ptrace_scope = 1;   /* /proc/sys/kernel/yama/ptrace_scope: 1 = restricted (ancestors only) by default */
int native_yama_scope(void) { return yama_ptrace_scope; }
/* Per-CPU state (re-evaluated at every use: a task may continue on another CPU after it blocks). */
#define current (cpu_self()->task)
#define scheduler_rsp (cpu_self()->scheduler_rsp)
#define loaded_fs (cpu_self()->loaded_fs)
#define loaded_gs (cpu_self()->loaded_gs)
uint64_t task_net_namespace(void) { return current ? current->net_slot : 0; }   /* net3b: per thread */
/* The shadow protects the host's stack, the initial namespace: in a namespace of its own a shadow process changes the real thing. */
bool task_net_shadowed(void) { return current && current->process->net_shadow; }
bool task_net_shadow(void) { return task_net_shadowed() && net_cur == &init_net; }
void netlink_shadow_reset(void);
/* A new shadow (the Android container starting) begins from the host's addresses. */
void task_set_net_shadow(void) { if (current && !current->process->net_shadow) { current->process->net_shadow = true; netlink_shadow_reset(); } }
uint32_t* task_nsobj_slot(unsigned kind) { return current ? (kind == NSOBJ_NET ? &current->net_slot : &current->process->ns_slot[kind]) : NULL; }
void** task_net_context(void) { return current ? &current->net_ctx : NULL; }   /* net3b (netns.c) */
int task_set_children_namespace(struct pid_namespace* space) {   /* setns(CLONE_NEWPID) */
    if (!current || !space) return -22;
    pid_namespace_retain(space); pid_namespace_release(current->children_namespace); current->children_namespace = space; return 0;
}
int task_enter_user_namespace(struct user_namespace* space) {   /* setns(CLONE_NEWUSER): Linux userns_install */
    if (!current || !space) return -22;
    if (current->process->threads - current->process->io_workers != 1) return -22;   /* tasks of one thread group share a user namespace */
    if (filesystem_users(current->filesystem) != 1) return -22;   /* nor may a root/cwd shared via CLONE_FS move */
    int error; struct credentials* next = credentials_enter(current->credentials, space, &error); if (!next) return error;
    struct credentials* previous = current->credentials; current->credentials = next;
    credentials_activate(next); credentials_destroy(previous); return 0;
}
void task_set_ptracer(int64_t pid) {
    if (!current) return;
    if (pid == -1) { current->process->ptracer_any = true; current->process->ptracer = 0; }
    else { current->process->ptracer_any = false; current->process->ptracer = (uint32_t)pid; }
}
static uint64_t min_vruntime;
static struct task* runqueue;
#define WAIT_BUCKETS 256
static struct task *wait_buckets[WAIT_BUCKETS], *futex_buckets[WAIT_BUCKETS], *timed_waiters;
static uint64_t next_deadline = ~0ULL;
static bool zombies_pending;
static void rq_add(struct task* t) {
    if (!sched_lock_held()) panic("runqueue change without the scheduler lock");
    if (t->on_rq) return;
    t->rq_prev = NULL; t->rq_next = runqueue; if (runqueue) runqueue->rq_prev = t; runqueue = t; t->on_rq = true;
}
static void rq_remove(struct task* t) {
    if (!sched_lock_held()) panic("runqueue change without the scheduler lock");
    if (!t->on_rq) return;
    KDEBUG_LIST_CHECK("runqueue", t, rq_next, rq_prev);
    if (t->rq_prev) t->rq_prev->rq_next = t->rq_next; else runqueue = t->rq_next;
    if (t->rq_next) t->rq_next->rq_prev = t->rq_prev;
    t->on_rq = false; t->rq_next = t->rq_prev = NULL;
}
static unsigned wait_hash(uint64_t value) { value ^= value >> 17; value *= 0x9E3779B97F4A7C15ULL; return (unsigned)(value >> 56) & (WAIT_BUCKETS - 1); }
static void wait_link(struct task* t) {
    if (!sched_lock_held()) panic("wait queue change without the scheduler lock");
    unsigned b = wait_hash((uint64_t)(uintptr_t)t->channel); t->w_bucket = b;
    t->w_prev = NULL; t->w_next = wait_buckets[b]; if (t->w_next) t->w_next->w_prev = t; wait_buckets[b] = t; t->w_linked = true;
}
static void wait_unlink(struct task* t) {
    if (!t->w_linked) return;
    KDEBUG_LIST_CHECK("wait queue", t, w_next, w_prev);
    if (t->w_prev) t->w_prev->w_next = t->w_next; else wait_buckets[t->w_bucket] = t->w_next;
    if (t->w_next) t->w_next->w_prev = t->w_prev;
    t->w_linked = false; t->w_next = t->w_prev = NULL;
}
static unsigned futex_hash(const struct futex_key* key) { return wait_hash(key->domain * 31 + key->word + key->kind); }
static void futex_link(struct task* t) {
    if (!sched_lock_held()) panic("futex queue change without the scheduler lock");
    unsigned b = futex_hash(&t->futex); t->fx_bucket = b;
    t->fx_prev = NULL; t->fx_next = futex_buckets[b]; if (t->fx_next) t->fx_next->fx_prev = t; futex_buckets[b] = t; t->fx_linked = true;
}
static void futex_unlink(struct task* t) {
    if (!t->fx_linked) return;
    if (t->fx_prev) t->fx_prev->fx_next = t->fx_next; else futex_buckets[t->fx_bucket] = t->fx_next;
    if (t->fx_next) t->fx_next->fx_prev = t->fx_prev;
    t->fx_linked = false; t->fx_next = t->fx_prev = NULL;
}
static void timed_link(struct task* t) {
    if (!sched_lock_held()) panic("timer queue change without the scheduler lock");
    if (!t->deadline) return;
    if (t->deadline < next_deadline) next_deadline = t->deadline;
    if (t->tw_linked) return;   /* (a sleep inside a timed one, task_sleep_uninterruptible: the deadline still counts) */
    t->tw_prev = NULL; t->tw_next = timed_waiters; if (timed_waiters) timed_waiters->tw_prev = t; timed_waiters = t; t->tw_linked = true;
}
static void timed_unlink(struct task* t) {
    if (!t->tw_linked) return;
    KDEBUG_LIST_CHECK("timer queue", t, tw_next, tw_prev);
    if (t->tw_prev) t->tw_prev->tw_next = t->tw_next; else timed_waiters = t->tw_next;
    if (t->tw_next) t->tw_next->tw_prev = t->tw_prev;
    t->tw_linked = false; t->tw_next = t->tw_prev = NULL;
}
#define WAKE_CREDIT_NS 3000000ULL
/* kick, task_ready, task_ready_all: the caller holds sched_lock. */
static void wake_preempt(struct task* t);
/* The CPUs a task may use (0: every CPU): its sched_setaffinity mask within its cgroup's cpuset, the whole cpuset when
 * they have none in common (Linux set_cpus_allowed_ptr) */
static uint32_t task_cpus(const struct task* t) {
    uint32_t set = cgroup_sched_on && t->cgroup ? cgroup_cpuset(t->cgroup) : 0, both = t->cpu_mask & set;
    return !set ? t->cpu_mask : both ? both : set;
}
static bool may_run(const struct task* t, unsigned cpu) { uint32_t mask = task_cpus(t); return !mask || (mask >> cpu & 1); }
static void kick(struct task* t) {
    uint32_t mask = t->on_cpu ? 0 : task_cpus(t);
    if (mask) {   /* kabi3: pinned (sched_setaffinity, a cpuset): its own CPUs re-check */
        unsigned me = cpu_self()->index;
        for (unsigned i = 0; i < cpu_count && i < 32; i++) if ((mask >> i & 1) && cpus[i].online) {
            cpus[i].wake_pending = true; if (i == me) cpus[i].resched = true; else smp_send_ipi(i, VEC_WAKE);
        }
        return;
    }
    if (!t->on_cpu) { if (!smp_wake_idle()) wake_preempt(t); }
    else if (t != current) smp_send_ipi(t->cpu, VEC_WAKE); /* signal or exit must be noticed now */
}
static void task_ready(struct task* t) {
    t->state = RUNNABLE; t->runnable_since = native_clock_ns(); rq_add(t);
    /* Sleepers rejoin near the front, but never with an unbounded backlog of credit (cgroups: their level's clock). */
    uint64_t base = cgroup_sched_on && t->cgroup ? cgroup_sched_floor(t->cgroup) : min_vruntime;
    uint64_t floor = base > WAKE_CREDIT_NS ? base - WAKE_CREDIT_NS : 0;
    if (t->vruntime < floor) t->vruntime = floor;
    kick(t);
}
static uint64_t charged_runtime(const struct task* t, uint64_t elapsed) {
    return nexus_sched_vruntime(t->vruntime, elapsed, t->nice, t->policy, t->process->pid);
}
static bool should_preempt(void);
static void terminate(void) __attribute__((noreturn));
static int futex_wake(uint64_t address, bool private, int count, uint32_t mask);
static void orphan_hangup(uint32_t group);
static uint64_t cpu_busy_ns[MAX_CPUS]; /* /proc/stat, /proc/uptime */
static void job_signal(struct process* p, unsigned number);
extern uint8_t syscall_stack_top[];
extern void switch_context(uint64_t* previous, uint64_t next);
extern void resume_user(struct registers* registers) __attribute__((noreturn));

static uint64_t read_msr(uint32_t msr) {
    uint32_t lo, hi; __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}
bool task_active(void) { return current != NULL; }
unsigned task_count(void) { unsigned n = 0; for (struct task* t = tasks; t; t = t->next) if (t->state != ZOMBIE) n++; return n; }
uint64_t task_cpu_time(bool thread) {
    if (!current) return 0;
    return (thread ? current->cpu_ns : current->process->cpu_ns) + native_clock_ns() - current->run_started;
}
/* abi3b: user and system time (Linux tick-based cputime accounting): each periodic tick (BSP 1 kHz, AP 250 Hz) charges
 * the running process's user or system count by the mode it interrupted; the measured CPU time is split by that ratio
 * (times(), getrusage, wait4; was all user time - LTP times03). */
static uint64_t system_part(uint64_t cpu_ns, uint64_t user, uint64_t system) {
    uint64_t all = user + system; if (!all || !system) return 0;
    uint64_t share = system >= all ? 65536 : all >> 40 ? (system >> 16) * 65536 / (all >> 16) : system * 65536 / all;
    return (cpu_ns >> 16) * share + (((cpu_ns & 0xFFFF) * share) >> 16);
}
bool tick_timer_vector(unsigned vector);   /* tick.c */
static uint64_t process_system_ns(struct process* p, uint64_t cpu_ns) { return system_part(cpu_ns, p->user_ticks, p->system_ticks); }
/* abi3b: RLIMIT_CPU (Linux check_process_timers): past the soft limit SIGXCPU, again every further CPU second, SIGKILL at
 * the hard limit. From a tick in user mode, the big lock held (process.c trap paths; LTP setrlimit06). */
static int signal_kernel(struct process* p, unsigned number);
static void cpu_limit_enforce(void) {
    struct process* p = current->process; const struct resource_limit* l = &p->other_limits[0];
    uint64_t seconds = task_cpu_time(false) / 1000000000ULL;
    if (seconds >= l->hard) { signal_kernel(p, 9); return; }
    if (seconds >= l->soft && seconds > p->xcpu_sent_s) { p->xcpu_sent_s = seconds; signal_kernel(p, 24); }
}
static bool cpu_limit_due(void) {
    const struct resource_limit* l = &current->process->other_limits[0];
    if (l->soft == ~0ULL && l->hard == ~0ULL) return false;
    uint64_t seconds = task_cpu_time(false) / 1000000000ULL;
    return seconds >= l->hard || (seconds >= l->soft && seconds > current->process->xcpu_sent_s);
}
uint32_t task_pid(void) { return current ? current->process->pid : 1; }
uint32_t task_tid(void) { return current ? current->pid : 1; }
unsigned task_pdeath(void) { return current ? current->pdeath : 0; }
void task_set_pdeath(unsigned number) { if (current) current->pdeath = (uint8_t)number; }
int task_subreaper(bool set, uint64_t argument) {
    if (!current) return -3;
    if (set) { current->process->subreaper = argument != 0; return 0; }
    if (!accessible(argument, 4, true)) return -14;
    return uput32(argument, current->process->subreaper) ? -14 : 0;
}
uint32_t task_parent_pid(void) { return current ? current->process->parent : 0; }
struct pid_namespace* task_pid_namespace(void) { return current && current->identity ? current->identity->space : pid_namespace_root(); }   /* (a kernel thread has no identity) */
uint32_t task_visible_pid(uint32_t internal) {
    return current ? pid_number(pid_lookup(internal, pid_namespace_root()), task_pid_namespace()) : internal;
}
uint32_t task_internal_pid(uint32_t visible) {
    return current ? pid_number(pid_lookup(visible, task_pid_namespace()), pid_namespace_root()) : visible;
}
uint32_t task_uid(void) { return credentials_id(credentials_current(), false, 0); }
uint32_t task_gid(void) { return credentials_id(credentials_current(), true, 0); }
uint32_t task_kernel_uid(void) { return credentials_kernel_id(credentials_current(), false, 0); }
static int limit_index(unsigned resource) { return resource == 2 ? 0 : resource == 7 ? 1 : resource == 9 ? 2 : resource == 8 ? 3 : -1; }
uint64_t task_resource_soft(unsigned resource) {
    int index = limit_index(resource);
    if (index < 0 && resource < 16) return current ? current->process->other_limits[resource].soft : default_limits[resource].soft;   /* RLIMIT_CORE ... (crashlog.c) */
    if (index < 0) panic("unsupported resource quota");
    return current ? current->process->limits[index].soft : initial_limits[index].soft;
}
/* abi3b: PR_SET_TSC / PR_GET_TSC (kabi3x.c) - mode 1 PR_TSC_ENABLE, 2 PR_TSC_SIGSEGV; set < 0: read only. Takes effect
 * on this CPU at once (CR4.TSD), elsewhere at the next switch-in. */
int task_tsc_mode(int set) {
    if (!current) return 1;
    if (set > 0) {
        current->notsc = set == 2;
        uint64_t cr4; __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
        if (!!(cr4 & 4) != current->notsc) __asm__ volatile("mov %0,%%cr4" :: "r"(cr4 ^ 4) : "memory");
    }
    return current->notsc ? 2 : 1;
}
/* kabi3 prctl state (kabi3x.c kabi3_prctl): PR_*_CHILD_SUBREAPER, PR_GET_TID_ADDRESS, process flags. */
int64_t task_prctl_state(unsigned what, uint64_t value) {
    if (!current) return -3;
    struct process* p = current->process;
    switch (what) {
    case 0: p->subreaper = value != 0; return 0;
    case 1: return p->subreaper;
    case 2: return (int64_t)current->clear_tid;
    case 3: return p->prctl_flags;
    case 4: p->prctl_flags = (uint8_t)value; return 0;
    case 5: current->slack = value ? value : current->slack_default; return 0;   /* PR_SET_TIMERSLACK */
    case 6: return (int64_t)(current->slack ? current->slack : 50000);
    }
    return -22;
}
void task_set_clear_tid(uint64_t address) { if (!current) panic("no task for clear_tid"); current->clear_tid = address; }
static struct task* find(uint32_t pid) {
    for (struct task* t = tasks; t; t = t->next) if (t->pid == pid) return t;
    return NULL;
}
#include "devices_cgroup.h"
/* pm.c: whether a task sleeps at the disk I/O barrier (blockio.c) - waiting for another task's disk request */
bool task_at_channel(uint32_t pid, const void* channel) { struct task* t = find(pid); return t && t->state == WAITING && t->channel == channel; }
int task_nsobj_of(uint32_t tid, unsigned kind) { struct task* t = find(tid); return t ? (int)(kind == NSOBJ_NET ? t->net_slot : t->process->ns_slot[kind]) : -2; }
int task_resource_limit(uint32_t pid, uint32_t resource, uint64_t next, uint64_t previous) {
    if (!current) return -3;
    if (resource >= 16) return -22;
    int index = limit_index(resource);
    struct resource_limit value;
    if (next) {
        if (!accessible(next, sizeof(value), false)) return -14;
        copy_from_user(&value, (void*)next, sizeof(value));
        if (value.soft > value.hard) return -22;
        if (resource == 7 && value.hard > 1048576) return -1;   /* kabi3: above fs.nr_open (1048576, procext.c): EPERM (LTP setrlimit03) */
    }
    struct task* target = pid ? find(task_internal_pid(pid)) : current;
    if (!target || target->state == ZOMBIE) return -3;
    if (target->process != current->process && !credentials_limits_allowed(target->credentials)) return -1;
    struct resource_limit before = index < 0 ? target->process->other_limits[resource] : target->process->limits[index];
    if (next && value.hard > before.hard && !credentials_capable(credentials_current(), NULL, 24)) return -1;
    if (previous && !accessible(previous, sizeof(before), true)) return -14;
    if (next) { if (index < 0) target->process->other_limits[resource] = value; else target->process->limits[index] = value; }
    if (previous) copy_to_user((void*)previous, &before, sizeof(before));
    return 0;
}
struct pid_namespace* task_children_namespace(uint32_t tid) {
    struct task* t = find(tid); return t && t->state != ZOMBIE ? t->children_namespace : NULL;
}
struct credentials* task_credentials(uint32_t tid) {
    struct task* t = find(tid); return t && t->state != ZOMBIE ? t->credentials : NULL;
}
struct signal_state* task_signal_state(uint32_t tid) { struct task* t = find(tid); return t && t->state != ZOMBIE ? t->signals : NULL; }   /* net3b: /proc status */
uint32_t task_process_id(uint32_t tid) {
    struct task* t = find(tid); return t && t->state != ZOMBIE ? t->process->pid : 0;
}
struct descriptor_table* task_files(uint32_t tid) {
    struct task* t = find(tid); return t && t->state != ZOMBIE ? t->descriptors : NULL;
}
struct filesystem_state* task_filesystem(uint32_t tid) {
    struct task* t = find(tid); return t && t->state != ZOMBIE ? t->filesystem : NULL;
}
const char* task_executable(uint32_t tid) {
    struct task* t = find(tid); return t && t->state != ZOMBIE ? kstr_text(t->executable) : NULL;
}
bool task_executable_deleted(uint32_t tid) { struct task* t = find(tid); return t && t->executable_deleted; }
static uint64_t executable_inode(const char* path) {
    fat32_file_t file; return fat32_lookup(path, &file) ? disk_inode_id(&file) : 0;
}
int task_files_moved(const char* from, const char* to, uint64_t inode, bool directory, bool apply) {
    for (struct task* t = tasks; t; t = t->next) {
        if (!t->executable_inode || t->state == ZOMBIE) continue;
        if (!to) { if (apply && t->executable_inode == inode) t->executable_deleted = true; continue; }
        if (!directory && t->executable_inode != inode) continue;
        const char* name = kstr_text(t->executable); unsigned old = strlen(from);   /* abi3b: kstr names are immutable */
        if (strncmp(name, from, old) || (name[old] && name[old] != '/')) continue;
        if (!apply) { int error = path_moved((char*)name, from, to, false); if (error) return error; continue; }   /* (kernel.c file_paths_moved; only looked at) */
        KPATH_TRY(moved); struct kstr* fresh = NULL;
        if (moved) { strcpy(moved, name); path_moved(moved, from, to, true); fresh = kstr_new(moved); }
        if (fresh) { kstr_put(t->executable); t->executable = fresh; } else t->executable_deleted = true;   /* no memory: what has the old name from now on is not its program */
    }
    return 0;
}
bool task_is_dumpable(uint32_t tid) {
    struct task* t = find(tid); return t && t->state != ZOMBIE && space_dumpable(t->space);
}
bool task_inspect_allowed(uint32_t tid) {
    struct task* t = find(tid);
    return t && t->state != ZOMBIE && ((current && current->process == t->process) ||
           (credentials_inspect_allowed(t->credentials, space_dumpable(t->space)) && (!current || landlock_ptrace_allowed(current->credentials, t->credentials))));
}
/* process_vm_readv (310) / process_vm_writev (311): rdi pid, rsi local iovecs, rdx their count, r10 remote iovecs,
 * r8 their count, r9 flags (0). The caller's own process always; another one under the ptrace attach rules
 * (PTRACE_MODE_ATTACH_REALCREDS, Yama). Remote pages are faulted in as for /proc/PID/mem; the copy stops at the first
 * remote byte that cannot be reached, and EFAULT only when nothing was copied (ART's SafeCopy and crash_dump read
 * memory that way, ART to tell a managed frame from garbage in its SIGSEGV handler). */
static bool yama_attach_allowed(struct task* tracer, struct task* tracee);
int64_t task_process_vm(struct registers* r, bool write) {
    if (!current) return -38;
    if (r->r9) return -22;
    uint64_t local_count = r->rdx, remote_count = r->r8;
    if (local_count > 1024 || remote_count > 1024) return -22;
    if (!local_count || !remote_count) return 0;
    if (!accessible(r->rsi, local_count * 16, false) || !accessible(r->r10, remote_count * 16, false)) return -14;
    for (uint64_t i = 0; i < local_count + remote_count; i++) {   /* Linux import_iovec: a negative length is EINVAL before anything moves */
        uint64_t length; if (copy_from_user(&length, (const void*)((i < local_count ? r->rsi + i * 16 : r->r10 + (i - local_count) * 16) + 8), 8)) return -14;
        if ((int64_t)length < 0) return -22;
    }
    struct task* t = (int32_t)r->rdi > 0 ? find(task_internal_pid((uint32_t)r->rdi)) : NULL;
    if (!t || t->state == ZOMBIE || !t->space) return -3;
    if (t->process != current->process) {
        if (!credentials_inspect_allowed(t->credentials, space_dumpable(t->space)) || !yama_attach_allowed(current, t) ||
            !landlock_ptrace_allowed(current->credentials, t->credentials)) return -1;
        space_touch(t->space);
    }
    uint8_t* bounce = (uint8_t*)page_alloc(); if (!bounce) return -12;   /* remote faults may sleep: no shared buffer */
    struct address_space* space = t->space; space_retain(space);         /* ... and the target may exit meanwhile */
    uint64_t total = 0, li = 0, ri = 0, lo = 0, ro = 0; bool stop = false;
    uint64_t local[2], remote[2];
    copy_from_user(local, (const void*)r->rsi, 16); copy_from_user(remote, (const void*)r->r10, 16);
    while (!stop) {
        while (lo == local[1]) { if (++li == local_count) { stop = true; break; } copy_from_user(local, (const void*)(r->rsi + li * 16), 16); lo = 0; }
        while (!stop && ro == remote[1]) { if (++ri == remote_count) { stop = true; break; } copy_from_user(remote, (const void*)(r->r10 + ri * 16), 16); ro = 0; }
        if (stop) break;
        uint64_t part = local[1] - lo; if (part > remote[1] - ro) part = remote[1] - ro; if (part > 4096) part = 4096;
        if (!accessible(local[0] + lo, part, !write)) { if (!total) total = (uint64_t)-14; break; }
        int64_t done;
        if (write) { copy_from_user(bounce, (const void*)(local[0] + lo), part); done = space_access(space, remote[0] + ro, bounce, part, true); }
        else { done = space_access(space, remote[0] + ro, bounce, part, false); if (done > 0) copy_to_user((void*)(local[0] + lo), bounce, (uint64_t)done); }
        if (done <= 0) { if (!total) total = (uint64_t)-14; break; }
        total += (uint64_t)done; lo += (uint64_t)done; ro += (uint64_t)done;
        if ((uint64_t)done < part) break;
    }
    space_release(space); page_free((uint64_t)bounce);
    return (int64_t)total;
}
uint32_t task_next_id(uint32_t group, uint32_t after) {
    uint32_t next = 0;
    if (group) {
        for (struct task* t = tasks; t; t = t->next)
            if (t->state != ZOMBIE && t->process->pid == group && t->pid > after && (!next || t->pid < next)) next = t->pid; /* a zombie's process may be reaped */
    } else for (struct process* p = processes; p; p = p->next)
        if (p->threads && p->pid > after && (!next || p->pid < next)) next = p->pid;
    return next;
}
static struct process* find_process(uint32_t pid) {
    for (struct process* p = processes; p; p = p->next) if (p->pid == pid) return p;
    return NULL;
}
/* Which program of which process (Linux self_exec_id, here never used twice): what one program arranged for itself - the
 * exit signal of its children, a message queue's notification - must not reach the one it or a later process executes. */
static uint64_t exec_id_last;
uint64_t task_exec_id(uint32_t pid) { struct process* p = find_process(pid); return p ? p->exec_id : 0; }
unsigned task_thread_count(uint32_t group) {
    struct process* p = find_process(group); return p ? p->threads : 0;
}
/* RLIMIT_NPROC: threads (io_uring's workers too: each has a kernel stack) and exits nobody has collected yet whose real user
 * is the caller's (Linux: not for root, CAP_SYS_RESOURCE or CAP_SYS_ADMIN). `population` bounds the count, so that the usual
 * thread creation far below the limit walks nothing. */
static bool nproc_exceeded(void) {
    uint64_t limit = current->process->other_limits[6].soft; if (population < limit) return false;
    struct credentials* c = credentials_current(); uint32_t uid = credentials_kernel_id(c, false, 0);
    if (!uid || credentials_capable(c, NULL, 24) || credentials_capable(c, NULL, 21)) return false;
    uint64_t count = 0;
    for (struct task* t = tasks; t; t = t->next)
        if ((t->state != ZOMBIE || t->traced_exit) && t->credentials && credentials_kernel_id(t->credentials, false, 0) == uid) count++;
    for (struct process* p = processes; p; p = p->next) if (!p->threads && p->uid == uid) count++;
    return count >= limit;
}
/* RLIMIT_FSIZE of the caller (kernel.c write path) */
uint64_t task_file_size_limit(void) { return current ? current->process->other_limits[1].soft : ~0ULL; }
static struct process* process_new(struct pid_identity* identity, struct process* parent) {
    struct process* p = (void*)page_alloc(); if (!p) return NULL;
    memcpy(p->limits, parent ? parent->limits : initial_limits, sizeof(p->limits));
    memcpy(p->other_limits, parent ? parent->other_limits : default_limits, sizeof(p->other_limits));
    if (!parent && memory_total_pages() / 64 < default_limits[6].hard)   /* Linux: NPROC and SIGPENDING follow the memory (2 GB: 8192) */
        p->other_limits[6] = p->other_limits[11] = (struct resource_limit){memory_total_pages() / 64, memory_total_pages() / 64};
    uint32_t pid = identity->numbers[0];
    p->identity = identity; pid_retain(identity);
    bool init = identity->numbers[identity->space->depth] == 1;
    /* the init of a new pid namespace keeps its parent's process group and session, as on Linux (getpgrp() and getsid()
     * read 0 inside, setsid() works: a container's init calls it) */
    p->group_id = parent ? parent->group_id : identity; pid_retain(p->group_id);
    p->session_id = parent ? parent->session_id : identity; pid_retain(p->session_id);
    p->subreaper = false; /* preserved on exec, never inherited on fork */
    p->pid = pid; p->threads = 1; p->uid = task_kernel_uid();
    p->parent = parent ? parent->pid : 0; p->forker = parent && current ? current->pid : 0; p->group = p->group_id->numbers[0]; p->session = p->session_id->numbers[0];
    p->terminal = parent && !init ? parent->terminal : NULL;
    for (unsigned kind = 0; kind < 2; kind++) { p->ns_slot[kind] = parent ? parent->ns_slot[kind] : 0; nsobj_retain(kind, p->ns_slot[kind]); }
    p->exit_signal = 17; p->net_shadow = parent && parent->net_shadow;   /* inherited, never cleared */
    if (parent) p->prctl_flags = parent->prctl_flags;   /* kabi3: fork keeps THP_DISABLE, IO_FLUSHER, MERGE */
    p->exec_id = ++exec_id_last; p->parent_exec_id = parent ? parent->exec_id : 0;
    p->next = processes; processes = p; population++; return p;
}
static void process_reap(struct process* p) {
    struct process** link = &processes; while (*link && *link != p) link = &(*link)->next;
    if (!*link || (current && current->process == p)) panic("invalid process wait record");
    *link = p->next; population--;
    pidfd_process_changed(p->identity);   /* pidfds of a reaped process report POLLHUP (pidfd.c) */
    for (unsigned kind = 0; kind < 2; kind++) nsobj_release(kind, p->ns_slot[kind]);
    pid_release(p->group_id); pid_release(p->session_id); pid_release(p->identity); page_free((uint64_t)p);
}
static void wake_process(struct process* p) {
    sched_lock();
    for (struct task* t = tasks; t; t = t->next) if (t->process == p) {
        if (t->state == WAITING) task_ready(t);
        else if (t->state == RUNNABLE && t->on_cpu && t != current) kick(t);
    }
    sched_unlock();
}
bool task_exiting(void) { return current && (current->process->exiting || current->zapped); }
void task_exit_group(int status) {
    if (!task_exiting()) { current->process->exiting = true; current->process->status = (status & 255) << 8; }
    wake_process(current->process);
}
static void task_start(void) {
    kernel_lock_acquire(); /* a scheduler loop switched here without the big lock */
    if (task_exiting()) terminate();
    struct registers* r = signal_dispatch(&current->initial);
    if (r && current->rseq.event) r = rseq_user_return(r);   /* a forked child's inherited rseq area (kabi3.c) */
    if (!r) terminate();
    segments_user_return(current->space);
    kernel_lock_release();
    resume_user(r);
}
/* Kernel stacks are STACK_BYTES of physically contiguous memory, which a system under memory pressure (free memory
 * scattered in single pages) cannot provide: thread creation then failed (pthread_create EAGAIN, zygote fork ENOMEM in
 * Chrome with swapped tabs). A pool sized by RAM (one stack per 8 MiB), filled at boot before the memory baselines
 * (task_stack_pool_init, reclaim.c) and refilled by exiting tasks, keeps guarded stacks ready; only demand beyond it
 * allocates. Big lock held. */
#define STACK_POOL_MAX 512   /* 2 GiB of RAM: 256 stacks (17 MiB, 0.85%); 64 MiB: 8 */
static uint64_t stack_pool[STACK_POOL_MAX]; static unsigned stack_pool_count, stack_pool_capacity;
static uint64_t stack_take(void) {
    if (stack_pool_count) { uint64_t s = stack_pool[--stack_pool_count]; memset((void*)(s + 4096), 0, STACK_BYTES - 4096); return s; }
    uint64_t s = arena_alloc(STACK_BYTES); if (s) kernel_guard_page(s, true);
    return s;
}
static void stack_give(uint64_t s) {
    if (stack_pool_count < stack_pool_capacity) { stack_pool[stack_pool_count++] = s; return; }
    kernel_guard_page(s, false); arena_free(s, STACK_BYTES);
}
void task_stack_pool_init(void) {
    uint64_t want = memory_total_pages() / 2048; stack_pool_capacity = want < 8 ? 8 : want > STACK_POOL_MAX ? STACK_POOL_MAX : (unsigned)want;
    while (stack_pool_count < stack_pool_capacity) {
        uint64_t s = arena_alloc(STACK_BYTES); if (!s) break;
        kernel_guard_page(s, true); stack_pool[stack_pool_count++] = s;
    }
    stack_pool_capacity = stack_pool_count;   /* full at the baselines: exits refill it to exactly this */
}
static struct task* allocate(void) {
    struct task* t = (void*)page_alloc(); if (!t) return NULL;
    t->allocation = stack_take();
    if (!t->allocation) { page_free((uint64_t)t); return NULL; }
    t->kernel_rsp = t->allocation + STACK_BYTES - 64;
    ((uint64_t*)t->kernel_rsp)[6] = (uint64_t)task_start;
    t->started = native_clock_ns(); return t;
}
/* Everything an exited thread no longer uses (Linux do_exit: exit_mm, exit_files, exit_fs). What a wait or
 * ptrace report reads (credentials, identity, status, usage) stays until the zombie is reaped. */
static void release_exit_resources(struct task* t) {
    if (t == current || t->on_cpu) panic("releasing active task stack");
    if (t->descriptors) { fd_table_release(t->descriptors); t->descriptors = NULL; }
    if (t->filesystem) { filesystem_release(t->filesystem); t->filesystem = NULL; }
    if (t->signals) { signals_destroy(t->signals); t->signals = NULL; }
    if (t->seccomp_filters) { seccomp_filter_release(t->seccomp_filters); t->seccomp_filters = NULL; }
    t->seccomp_mode = 0;
    if (t->net_slot) { uint32_t slot = t->net_slot; t->net_slot = 0; nsobj_release(NSOBJ_NET, slot); }   /* net3b (Linux exit_task_namespaces) */
    if (t->space) { space_release(t->space); t->space = NULL; }
    if (t->allocation) { stack_give(t->allocation); t->allocation = 0; }
}
static void release_resources(struct task* t) {
    release_exit_resources(t);
    if (t->credentials) { credentials_destroy(t->credentials); t->credentials = NULL; }
    if (t->tracer_credentials) { credentials_destroy(t->tracer_credentials); t->tracer_credentials = NULL; }
    if (t->pt) ptrace_state_free(t);   /* app3b */
    if (t->children_namespace) { pid_namespace_release(t->children_namespace); t->children_namespace = NULL; }
    if (t->identity) { pid_release(t->identity); t->identity = NULL; }
    if (t->cgroup) { cgroup_task_release(t->cgroup); t->cgroup = NULL; }   /* pids uncharge (cgroup.c) */
    if (t->cgns) { cgroup_ns_put(t->cgns); t->cgns = NULL; }
    if (t->uts) { uts_ns_put(t->uts); t->uts = NULL; }
    if (t->exe_memory) { memory_file_release(t->exe_memory); t->exe_memory = NULL; }
    kstr_put(t->executable); t->executable = NULL;   /* abi3b */
}
static void unlink_task(struct task* t) {
    struct task** link = &tasks; while (*link && *link != t) link = &(*link)->next;
    if (!*link || t->allocation || t == current || t->on_cpu) panic("invalid process reaping");
    *link = t->next; population--; page_free((uint64_t)t);
}
#define LOOPBACK_WAITING (ip_loop_count | netns_backlog_count)   /* loopback, veth packets to deliver (netns.h) */
void native_network_kick(void);   /* network.c */
void task_yield(void) {
    if (!current) return;
    /* a task that exits or sleeps outside inet.c leaves its loopback packets to the boot CPU */
    if (LOOPBACK_WAITING) native_network_kick();
    struct task* t = current;
    LOCKDEP_MIGHT_SLEEP("task_yield");   /* debug kernel: no spinlock (but the own space lock) across a switch */
    uint64_t now = native_clock_ns(), elapsed = now > t->run_started ? now - t->run_started : 0;
    t->cpu_ns += elapsed; t->process->cpu_ns += elapsed;
    t->vruntime = charged_runtime(t, elapsed);
    if (cgroup_tracking && t->cgroup && t->cgroup != cgroup_root()) {   /* cpu.stat, group vruntime, cpu.max (cgroup.c) */
        sched_lock(); cgroup_account(t->cgroup, elapsed);
        uint64_t due = cgroup_cpu_charge(t->cgroup, now > t->quota_charged ? now - t->quota_charged : 0); sched_unlock();
        if (due) task_timer_deadline(due);
    }
    if (t->state == WAITING) { t->voluntary++; t->process->voluntary++; } else if (t->state == RUNNABLE) { t->involuntary++; t->process->involuntary++; }
    cpu_busy_ns[cpu_self()->index % MAX_CPUS] += elapsed;
    fpu_save(t->fpu);
    segments_switch_out(&t->seg, &t->fs, &t->gs); /* selectors, FS/GS bases (this CPU's loaded_fs/gs) */
    if (t->state == RUNNABLE) t->runnable_since = native_clock_ns();
    if (t->rseq.area) t->rseq.event = true;   /* rseq: cpu_id update / critical-section abort before ring 3 (kabi3.c) */
    /* The big lock belongs to the task: release it while switched out, take it back on return
     * (this CPU's scheduler loop runs without it; we may resume on another CPU). */
    bool big = kernel_lock_held();
    if (big) kernel_lock_release();
    switch_context(&t->kernel_rsp, scheduler_rsp);
    if (big) kernel_lock_acquire();
}
/* Sleep on `channel` (big lock held by the caller). WAITING is published before the big lock is
 * released in task_yield, so a waker that needs only sched_lock cannot be missed. */
/* Back in the middle of a system call after a sleep: what follows may be filesystem code (not inside another task's disk
 * wait), and nothing may go on while another handler waits for a user page (blockio.c). */
static void resumed(void) { if (current->io_free) { block_io_test_delay(); block_io_gate(); } else block_io_barrier(); }
static int wait_channel(void* channel, const volatile unsigned* word, unsigned seen) {
    if (!current || !channel) return -38;
    if (task_exiting() || signals_interrupt_pending()) return -4;
    sched_lock();
    if (word && *word != seen) { sched_unlock(); return 0; }
    current->channel = channel; current->state = WAITING; rq_remove(current); wait_link(current);
    sched_unlock();
    task_yield();
    sched_lock(); wait_unlink(current); current->channel = NULL; sched_unlock();
    resumed();
    return task_exiting() || signals_interrupt_pending() ? -4 : 0;
}
int task_wait_channel(void* channel) { return wait_channel(channel, NULL, 0); }
/* Before a sleep for something another running task is about to do (the other end of a pipe in mid-stream): wait a
 * few microseconds with the big lock free, watching `*word`. The caller then decides again, under the lock (a
 * decision made here could miss the other side's wake-up). A sleep costs this side a switch and the other side a
 * wake-up IPI - tens of microseconds in a virtual machine - while the next chunk of a stream is one system call
 * away. After the wait the same rules as after task_wait_channel. */
void task_wait_briefly(const volatile unsigned* word, unsigned seen) {
    if (cpu_count < 2 || !current || task_exiting() || signals_interrupt_pending()) return;
    kernel_lock_release();
    uint64_t end = native_clock_ns() + 5000ULL;
    while (__atomic_load_n(word, __ATOMIC_RELAXED) == seen && native_clock_ns() < end)
        __asm__ volatile("sti; pause; cli" ::: "memory");   /* interrupts open, as in the lock's own spin */
    kernel_lock_acquire();
    resumed();
}
/* A killable sleep (Linux TASK_KILLABLE): only exit or a fatal signal ends it, other signals leave it waiting. */
bool signals_fatal_pending(void);
int task_wait_channel_killable(void* channel) {
    if (!current || !channel) return -38;
    if (task_exiting() || signals_fatal_pending()) return -4;
    sched_lock();
    current->channel = channel; current->state = WAITING; rq_remove(current); wait_link(current);
    sched_unlock();
    task_yield();
    sched_lock(); wait_unlink(current); current->channel = NULL; sched_unlock();
    resumed();
    return task_exiting() || signals_fatal_pending() ? -4 : 0;
}
int task_wait_channel_killable_until(void* channel, uint64_t deadline) {   /* deadline 0: none; -110 when it has passed */
    if (!current || !deadline) return task_wait_channel_killable(channel);
    if (native_clock_ns() >= deadline) return -110;
    sched_lock(); current->deadline = deadline; current->timed_out = false; timed_link(current); sched_unlock();
    int result = task_wait_channel_killable(channel);
    sched_lock(); timed_unlink(current); current->deadline = 0; sched_unlock();
    return current->timed_out && !result ? -110 : result;
}
/* A waker that takes the scheduler lock only (FUTEX_WAKE on another CPU) counts *word up under it: the sleep does not begin
 * when that is no longer `seen`. */
int task_wait_word(void* channel, uint64_t deadline, const volatile unsigned* word, unsigned seen) {
    if (!current) return -38;
    if (deadline && native_clock_ns() >= deadline) return -110;
    sched_lock(); current->deadline = deadline; current->timed_out = false; timed_link(current); sched_unlock();
    int result = wait_channel(channel, word, seen);
    sched_lock(); timed_unlink(current); current->deadline = 0; sched_unlock();
    return current->timed_out ? -110 : result;
}
int task_wait_until(void* channel, uint64_t deadline) { return task_wait_word(channel, deadline, NULL, 0); }
/* A sleep with a timeout that only a stop or a tracer's interrupt ended runs again (native_syscall_finish) and keeps its
 * deadline (Linux restart_block): nanosleep, clock_nanosleep, FUTEX_WAIT, poll. The second run is known by its number,
 * return address and stack. */
void task_restart_note(uint64_t deadline) {   /* it ends with EINTR */
    struct task* t = current; struct registers* f = t ? t->syscall_frame : NULL; if (!f) return;
    t->restart_deadline = deadline; t->restart_rip = f->rip; t->restart_rsp = f->rsp; t->restart_call = t->syscall_nr; t->restart_armed = false;
}
void task_restart_arm(uint64_t call) { if (current) current->restart_armed = current->restart_deadline && current->restart_call == (int64_t)call; }   /* it will run again (~0: it will not) */
bool task_restart_deadline(uint64_t* deadline) {   /* it starts: the deadline of its interrupted run, once */
    struct task* t = current; if (!t || !t->restart_deadline) return false;
    struct registers* f = t->syscall_frame;
    bool again = t->restart_armed && f && f->rip == t->restart_rip && f->rsp == t->restart_rsp && t->syscall_nr == t->restart_call;
    if (again) *deadline = t->restart_deadline;
    t->restart_deadline = 0; t->restart_armed = false; return again;
}
/* kabi3: /proc/PID/syscall (Linux proc_pid_syscall): the call a sleeping task is in - number, six arguments, stack and
 * instruction pointers; "running" for a task on a CPU or runnable, "-1 sp pc" outside a system call. */
void task_syscall_mark(struct registers* frame, int64_t number) { if (current) { current->syscall_frame = frame; current->syscall_nr = number; } }
int task_syscall_text(uint32_t tid, char* out, unsigned capacity) {
    struct task* t = find(tid); if (!t || t->state == ZOMBIE) return -3;
    if (t == current || t->state == RUNNABLE) return (int)kfmt(out, capacity, 0, "running\n");
    struct registers* f = t->syscall_frame;
    if (!f) return (int)kfmt(out, capacity, 0, "-1 0x0 0x0\n");
    return (int)kfmt(out, capacity, 0, "%ld 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx\n", t->syscall_nr,
                     f->rdi, f->rsi, f->rdx, f->r10, f->r8, f->r9, f->rsp, f->rip);
}
bool task_channel_waiting(void* channel) {   /* kabi3: event.c EPOLLEXCLUSIVE - does a task sleep on the channel? */
    bool found = false; sched_lock();
    for (struct task* t = wait_buckets[wait_hash((uint64_t)(uintptr_t)channel)]; t && !found; t = t->w_next)
        if (t->state == WAITING && t->channel == channel) found = true;
    sched_unlock(); return found;
}
void task_wake_channel(void* channel) {
    sched_lock();
    for (struct task *t = wait_buckets[wait_hash((uint64_t)(uintptr_t)channel)], *next; t; t = next) {
        next = t->w_next;
        if (t->state == WAITING && t->channel == channel) task_ready(t);
    }
    sched_unlock();
}
static void release_vfork(struct task* child) {
    if (child->vfork_parent) {
        child->vfork_parent->vfork_child = NULL;
        task_wake_channel(child); child->vfork_parent = NULL;
    }
}
static void clear_child_tid(void) {
    if (current->clear_tid && accessible(current->clear_tid, 4, true)) {
        uput32(current->clear_tid, 0);
        futex_wake(current->clear_tid, false, 1, 0xFFFFFFFFU);
    }
    current->clear_tid = 0;
}
static void notify_parent(struct process* p) {
    struct process* parent = find_process(p->parent); struct task* recipient = NULL;
    unsigned number = p->exit_signal <= 64 ? p->exit_signal : 0;   /* clone/clone3 exit_signal; 0: no signal */
    if (parent && p->parent_exec_id != parent->exec_id) number = 17;   /* the parent runs another program now (Linux do_notify_parent) */
    for (struct task* other = tasks; parent && other; other = other->next)
        if (other->process == parent && other->state != ZOMBIE) {
            recipient = other; if (!signals_masked(other->signals, number)) break;
        }
    if (recipient) {
        unsigned signal = p->status & 127;
        if (number) signals_enqueue(recipient->signals, number, signal ? 2 : 1, pid_number(p->identity, recipient->identity->space),
                                    p->uid, signal ? (int)signal : p->status >> 8, true);
        if (number == 17 && signals_reap_children(recipient->signals)) p->parent = 0;   /* autoreap: SIGCHLD only (Linux) */
        wake_process(parent);
    } else p->parent = 0;
}
static void terminate(void) {
    struct task* t = current;
    if (!t) panic("task exit outside user execution");
    if (t->zapped && !t->process->exiting) { user_termination_signal = 0; user_result = 0; }   /* a thread exec or io-wq ended */
    /* The exit status first: what follows may sleep, and the two globals then belong to whoever exits next. */
    bool killed = user_termination_signal != 0;
    t->status = killed ? (int)user_termination_signal : (user_result & 255) << 8;
    /* What follows may run filesystem code (io_uring/AIO file release, exit_mm write-back, orphan inodes): never inside
     * another task's disk wait. A task killed in an I/O-free call (poll, futex, nanosleep) skipped the barrier. */
    t->io_free = t->in_call = false; block_io_barrier();
    fd_call_end(0);   /* killed in the middle of a call (kguard) */
    clear_child_tid();
    {   /* kabi3: io_uring requests and workers of a process left without user threads end too (Linux io_uring_files_cancel) */
        struct process* q = t->process; bool last_user = !t->io_worker && q->threads - q->io_workers == 1;
        iouring_task_exit(t->pid, q->pid, last_user); kabi3_task_exit(t->pid, last_user); if (last_user) aio_exit(q->pid);   /* robust futexes, membarrier, AIO (kabi3x.c, aio.c) */
        if (last_user && q->io_workers) for (struct task* w = tasks; w; w = w->next) if (w->process == q && w->io_worker) task_io_worker_zap(w->pid);
        if (t->io_worker) q->io_workers--;
    }
    struct process* p = t->process;
    if (t->pid == p->pid) p->uid = task_kernel_uid();
    if (killed && !p->exiting) { p->status = t->status; p->exiting = true; wake_process(p); }
    if (!p->exiting && t->pid == p->pid) p->status = t->status;
    /* kabi3 r3: Linux exit_files in do_exit - the last user of the descriptor table closes its descriptors now, under the
     * barrier taken above, not in the reaper pass: when a wait*, waitid, pidfd, SIGCHLD or a tracer's report shows the
     * exit, its pipes, flocks and leases are already released (the reaper could run after the parent's waitpid had
     * returned). The empty table and the system-wide prune stay with the reaper (release_exit_resources), off this path. */
    fd_table_exit_close(t->descriptors);
    for (struct task* other = tasks; other; other = other->next) if (other->tracer == t) ptrace_untrace(other); /* tracer gone: detach */
    /* Linux exit_mm: the last thread drops the mappings (shm_nattch, mapped files) while it can still sleep, before any
     * waitpid can see the exit; the page tables go when the zombie is released */
    if (t->space) { uint64_t peak = space_resident_pages(t->space) * 4; if (peak > p->maxrss_kb) p->maxrss_kb = peak; }   /* kabi3: before the mappings go (LTP getrusage03) */
    if (p->threads == 1) mqueue_process_gone(p->pid);   /* mq_notify registrations, while it can still sleep (mqueue.c) */
    if (p->threads == 1 && t->space == space_current()) space_exit_mappings();
    /* After the mappings: their steps let other CPUs in, and a tracer that heard of the exit before the zombie state below
     * would find nothing to collect and sleep for good. */
    if (t->tracer) {   /* the tracer collects this exit (a leader traced by its parent's group: the process report does) */
        struct task* tracer = t->tracer; unsigned signal;
        if (p->exiting) t->status = p->status;
        signal = t->status & 127;
        t->traced_exit = t->pid != p->pid || tracer->process->pid != p->parent;
        if (t->traced_exit) signals_enqueue(tracer->signals, 17, signal ? 2 : 1, pid_number(t->identity, tracer->identity->space),
                                            credentials_kernel_id(t->credentials, false, 0), signal ? (int)signal : t->status >> 8, true);
        wake_process(tracer->process);
    }
    cgroup_task_exit(t->cgroup, p->threads == 1);   /* no longer populates its cgroup (pids stay charged until reaped) */
    sched_lock(); t->state = ZOMBIE; rq_remove(t); timed_unlink(t); futex_unlink(t); wait_unlink(t); sched_unlock();
    zombies_pending = true;
    release_vfork(t);
    if (!p->threads) panic("thread group lifetime underflow");
    task_wake_channel(&p->threads);   /* an exec waiting for the other threads (task_kill_other_threads) */
    if (!--p->threads) {
        {   /* kabi3: the zombie's name and group for /proc/PID/stat|status until it is reaped (Linux keeps the task_struct) */
            const char* base = kstr_text(t->executable); for (const char* c = base; *c; c++) if (*c == '/') base = c + 1;
            if (t->comm[0]) memcpy(p->exit_comm, t->comm, 15); else strncpy(p->exit_comm, base, 15);
            p->exit_comm[15] = 0; p->exit_gid = credentials_kernel_id(t->credentials, true, 0); p->exit_cpu = t->cpu;
            p->exit_policy = t->policy; p->exit_rt_priority = t->rt_priority; p->exit_nice = t->nice; p->exit_reset_on_fork = t->reset_on_fork;   /* kabi3 r3 */
            p->exit_ioprio = t->ioprio; p->exit_cpu_mask = t->cpu_mask;
        }
        native_exit_trace(NULL, p->status);
        file_locks_exit(p->pid);
        posix_timers_exit(p->pid);   /* POSIX timers and itimers end with the process (posix_timers.c) */
        sysvipc_exit(p->pid);        /* SEM_UNDO, shm_rmid_forced (sysvipc.c) */
        keyring_process_exit(p->pid, p->session);   /* kabi3: its keyrings (keyring.c) */
        struct pid_namespace* space = p->identity->space;
        if (space != pid_namespace_root() && space->init == p->pid) {
            space->dead = true;
            if (space->reboot) p->status = space->reboot;   /* reboot(2) inside (Linux zap_pid_ns_processes) */
            for (struct process* member = processes; member; member = member->next)
                if (member != p && member->threads && pid_namespace_contains(space, member->identity->space)) {
                    member->exiting = true; member->status = 9; wake_process(member);
                }
        }
        struct process* reaper = NULL;
        /* Adopt orphans at the nearest live subreaper in this PID namespace.
         * Orphans cannot cross the namespace boundary while its init lives. */
        for (struct process* a = find_process(p->parent); a && a->identity->space == space; a = find_process(a->parent)) {
            if (a->threads && !a->exiting && a->subreaper) { reaper = a; break; }
        }
        for (struct pid_namespace* ns = space; ns && !reaper; ns = ns->parent) {
            struct process* candidate = find_process(ns->init);
            if (candidate && candidate != p && candidate->threads && !candidate->exiting) reaper = candidate;
        }
        uint64_t resident = space_resident_pages(t->space) * 4; if (resident > p->maxrss_kb) p->maxrss_kb = resident;
        if (p->pid == p->session && p->terminal) terminal_session_exit(p->terminal); /* the session loses its terminal */
        /* Linux kill_orphaned_pgrp: only the exit that cuts a group's last tie to its session (a parent in another group) hangs up
         * its stopped jobs. A group that had no tie before is left alone: any exit in it would end them all while one is stopped. */
        struct process* father = find_process(p->parent);
        p->terminal = NULL; if (father && father->group != p->group && father->session == p->session) orphan_hangup(p->group);
        for (struct process* child = processes; child; child = child->next) if (child->parent == p->pid) {
            child->parent = reaper ? reaper->pid : 0; child->exit_signal = 17;   /* Linux reparent_leader */
            for (struct task* c = tasks; c; c = c->next) {   /* PR_SET_PDEATHSIG (kabi.c): the parent is gone */
                unsigned number = c->process == child && c->state != ZOMBIE ? c->pdeath : 0;
                /* it comes from the parent, who may only signal what kill(2) lets him (Linux group_send_sig_info) */
                if (!number || (!credentials_signal_allowed(c->credentials) && !(number == 18 && child->session == p->session)) ||
                    init_ignores(child, c->signals, number)) continue;
                job_signal(child, number);
                signals_enqueue(c->signals, number, 0, pid_number(p->identity, child->identity->space), task_kernel_uid(), 0, true); wake_process(child);
            }
            if (!child->threads) notify_parent(child); else if (child->group != p->group && child->session == p->session) orphan_hangup(child->group);
        }
        notify_parent(p);
        pidfd_process_changed(p->identity);   /* pidfds of the process become readable (pidfd.c) */
    }
    task_yield(); panic("resumed terminated process");
}
/* ---- kguard: contain a recoverable kernel-mode exception (a Linux-style oops) ----
 * A stray kernel access (e.g. an SMAP violation outside a uaccess window) or a kernel-stack overflow that happens
 * while a task runs a syscall is killed like a SIGKILL, keeping the rest of the system alive, instead of panicking.
 * Containment is only safe when a task is to blame (not an IRQ or early boot) and the CPU holds nothing but the big
 * lock and that task's own address-space lock; any other held lock cannot be unwound, so the caller panics. */
bool task_kguard_containable(void) {
    struct cpu* c = cpu_self();
    if (!c->task || !kernel_lock_held()) return false;   /* no task context (IRQ/boot) or we do not own the kernel */
    space_unlock_held();                                  /* drop the task's own vm_lock (taken with the big lock) */
    return spin_held_count() == 0;                        /* any other leaf lock held: not safe to unwind -> panic */
}
void task_kguard_kill(void) {
    user_termination_signal = 9; user_result = 139;       /* SIGKILL the whole thread group, like a fatal signal */
    terminate();                                          /* noreturn: reaps this thread and switches to the scheduler */
}
/* A fault address or faulting rsp inside the current task's kernel-stack guard page (process.c lays the guard at the
 * base of the STACK_BYTES allocation): a kernel-stack overflow, delivered as #PF or (when the push itself faults) #DF. */
/* The running task's kernel stack [base + guard page, top) (uaccess.c hardened usercopy); false outside a task. */
bool task_kernel_stack(uint64_t* base, uint64_t* top) {
    struct task* t = current; if (!t || !t->allocation) return false;
    *base = t->allocation; *top = t->allocation + STACK_BYTES; return true;
}
bool task_kernel_stack_overflow(uint64_t fault_address, uint64_t rsp) {
    struct task* t = current; if (!t || !t->allocation) return false;
    uint64_t base = t->allocation;
    return (fault_address >= base && fault_address < base + 4096ULL) || (rsp >= base && rsp < base + 2 * 4096ULL);
}
/* Device work that the BSP's scheduler loop normally does, run from a PIC interrupt that arrived
 * while user code ran (that loop may not run for a while when other CPUs take the other tasks). */
static void bsp_device_polls(void) {
    static uint64_t last; uint64_t now = native_clock_ns();
    if (!native_nic_rx_pending() && !ip_loopback_pending() && !virtio_gpu_busy() && now - last < 2000000ULL) return;
    last = now;
    struct task* running = current; current = NULL; task_context_reload();
    native_network_poll(); sound_poll(); virtio_gpu_poll(); native_io_poll(); native_gc_poll();
    current = running; task_context_reload();
}
/* Loopback packets the running task queued are delivered here, on its own CPU, before its system call returns or
 * sleeps: the receiver wakes at once. What is left after a few rounds (a long stream) goes on in the next call or on
 * the boot CPU. */
bool native_loopback_poll(void);
bool task_loopback_deliver(void) {
    struct task* running = current; if (!running || !kernel_lock_held()) return false;
    current = NULL; task_context_reload();
    bool delivered = native_loopback_poll();
    if (LOOPBACK_WAITING) native_network_kick();
    current = running; task_context_reload();
    return delivered;
}
/* ITIMER_REAL: expired timers send SIGALRM to their process and re-arm with their interval, in phase with the
 * first expiry (Linux hrtimer_forward: missed periods are skipped). Times saturate at KTIME_MAX, never wrap. */
#define KTIME_MAX 0x7FFFFFFFFFFFFFFFULL
static uint64_t timeval_ns(int64_t seconds, int64_t microseconds) {
    return (uint64_t)seconds >= KTIME_MAX / 1000000000ULL ? KTIME_MAX : (uint64_t)seconds * 1000000000ULL + (uint64_t)microseconds * 1000ULL;
}
static uint64_t deadline_after(uint64_t now, uint64_t delay) { return now + delay > KTIME_MAX ? KTIME_MAX : now + delay; }
static void alarms_expire(uint64_t now) {
    for (struct process* p = processes; p; p = p->next) {
        if (!p->alarm_deadline || !p->threads) continue;
        if (now >= p->alarm_deadline) {
            uint64_t next = p->alarm_interval ? p->alarm_deadline + p->alarm_interval : 0;
            if (next && next <= now) next += ((now - next) / p->alarm_interval + 1) * p->alarm_interval;
            p->alarm_deadline = next > KTIME_MAX ? KTIME_MAX : next;
            struct task* recipient = NULL;
            for (struct task* t = tasks; t; t = t->next) if (t->process == p && t->state != ZOMBIE) { recipient = t; if (!signals_masked(t->signals, 14)) break; }
            if (recipient && !signals_enqueue(recipient->signals, 14, 0x80, 0, 0, 0, true)) wake_process(p);
        }
        if (p->alarm_deadline) { sched_lock(); if (p->alarm_deadline < next_deadline) next_deadline = p->alarm_deadline; sched_unlock(); }
    }
}
/* alarm (37), getitimer (36), setitimer (38); only ITIMER_REAL exists here (ITIMER_VIRTUAL/PROF: EINVAL). */
int64_t task_itimer(uint64_t call, uint64_t which, uint64_t value, uint64_t old) {
    if (!current) return -3;
    struct process* p = current->process; uint64_t now = native_clock_ns();
    /* an armed timer never reads as disarmed {0,0}: at least 1 us, also once expired but not yet processed by the
     * tick (Linux itimer_get_remtime) */
    uint64_t remaining = !p->alarm_deadline ? 0 : p->alarm_deadline > now + 1000 ? p->alarm_deadline - now : 1000;
    if (call == 37) {   /* alarm(unsigned seconds): previous remaining time, rounded to the nearest second (at least 1) */
        uint64_t previous = remaining / 1000000000ULL, fraction = remaining % 1000000000ULL;
        if ((!previous && fraction) || fraction >= 500000000ULL) previous++;
        uint32_t seconds = (uint32_t)which;
        p->alarm_interval = 0; p->alarm_deadline = seconds ? now + seconds * 1000000000ULL : 0;
        if (p->alarm_deadline) { sched_lock(); if (p->alarm_deadline < next_deadline) next_deadline = p->alarm_deadline; sched_unlock(); }
        return (int64_t)(uint32_t)previous; /* unsigned int, as on Linux */
    }
    if (which == 1 || which == 2) return posix_itimer_cpu(call, which, value, old);   /* ITIMER_VIRTUAL/PROF (posix_timers.c) */
    if (which != 0) return -22;
    uint64_t out = call == 36 ? value : old;
    if (call == 38 && value) {
        if (!accessible(value, 32, false)) return -14;
        int64_t v[4]; copy_from_user(v, (void*)value, sizeof(v));
        if (v[0] < 0 || v[1] < 0 || v[1] >= 1000000 || v[2] < 0 || v[3] < 0 || v[3] >= 1000000) return -22;
        if (out && !accessible(out, 32, true)) return -14;
        if (out) { int64_t o[4] = {(int64_t)(p->alarm_interval / 1000000000), (int64_t)(p->alarm_interval % 1000000000 / 1000),
                                    (int64_t)(remaining / 1000000000), (int64_t)(remaining % 1000000000 / 1000)}; copy_to_user((void*)out, o, sizeof(o)); }
        uint64_t interval = timeval_ns(v[0], v[1]), delay = timeval_ns(v[2], v[3]);
        p->alarm_interval = delay ? interval : 0; p->alarm_deadline = delay ? deadline_after(now, delay) : 0;
        if (p->alarm_deadline) { sched_lock(); if (p->alarm_deadline < next_deadline) next_deadline = p->alarm_deadline; sched_unlock(); }
        return 0;
    }
    if (call == 38 && !value) return -14;
    if (!out) return call == 36 ? -14 : 0;
    if (!accessible(out, 32, true)) return -14;
    int64_t o[4] = {(int64_t)(p->alarm_interval / 1000000000), (int64_t)(p->alarm_interval % 1000000000 / 1000),
                    (int64_t)(remaining / 1000000000), (int64_t)(remaining % 1000000000 / 1000)};
    copy_to_user((void*)out, o, sizeof(o)); return 0;
}
static bool preempt_due(void) { sched_lock(); bool due = should_preempt(); sched_unlock(); return due; }
#define FUTEX_SLOW ((int64_t)1 << 62)
static int64_t task_futex_fast(struct registers* r);
uint64_t task_next_deadline(void) { return __atomic_load_n(&next_deadline, __ATOMIC_RELAXED); }   /* tick.c: the boot CPU's next timer event */
uint16_t task_prof_bucket(void) { struct task* t = current; return t ? t->prof_bucket : 515; }   /* perfprof.c: 515 = no task */
uint64_t tick_bsp_due(void);   /* tick.c: when the boot CPU's polls need their next pass */
void task_timer_owner(char out[16]) {   /* tick.c (wake-up attribution): the thread whose timer is due first */
    struct task* best = NULL; sched_lock();
    for (struct task* t = timed_waiters; t; t = t->tw_next) if (t->deadline && (!best || t->deadline < best->deadline)) best = t;
    for (unsigned i = 0; i < 16; i++) out[i] = best && i < 15 ? best->comm[i] : 0;
    if (best && !best->comm[0] && best->process) out[0] = '?';
    sched_unlock();
}
struct registers* trap64(struct registers* r) {
    struct registers* entry = r;
    if (smap_enabled) __asm__ volatile("clac" ::: "cc", "memory");   /* SMAP: a ring-3 AC or an interrupted copy window ends here (iretq restores it) */
    CRASH_PARK_CHECK();   /* another CPU is writing a panic record (crashlog.c) */
    extern uint8_t user_read32_fault[], user_read32_fixup[];
    if (r->vector == 14 && !USER_MODE(r) && r->rip == (uint64_t)user_read32_fault) { r->rip = (uint64_t)user_read32_fixup; return r; }
    extern uint8_t hw_rdmsr_fault[], hw_rdmsr_fixup[];   /* hwinfo.c: an MSR the CPU does not have */
    if (r->vector == 13 && !USER_MODE(r) && r->rip == (uint64_t)hw_rdmsr_fault) { r->rip = (uint64_t)hw_rdmsr_fixup; return r; }
    extern uint8_t apic_wrmsr_fault[], apic_wrmsr_fixup[];   /* apic.c: a hypervisor refusing x2APIC mode */
    if (r->vector == 13 && !USER_MODE(r) && r->rip == (uint64_t)apic_wrmsr_fault) { r->rip = (uint64_t)apic_wrmsr_fixup; return r; }
    /* Stale user selector: a kernel segment load retries with null; a faulting iretq becomes a user fault. */
    if ((r->vector == 11 || r->vector == 12 || r->vector == 13) && !USER_MODE(r) && segments_fixup(r)) return r;
    if (r->vector >= 32 && r->vector < 256 && r->vector != 128) { void tick_trap_count(unsigned vector); tick_trap_count((unsigned)r->vector); }   /* /proc/interrupts (tick.c) */
    if (r->vector >= 32 && r->vector < 256 && r->vector != 128) watchdog_tick(r);   /* soft-lockup checks, rate-limited (watchdog.c) */
    if (__builtin_expect(perfprof_on, 0)) {   /* perfprof.c (boot option perf.prof): timer samples, big-lock accounting */
        if (current && USER_MODE(r)) { current->prof_bucket = perfprof_bucket(r); current->prof_entry = native_clock_ns(); }
        perfprof_trap(r, current ? current->comm : NULL, current ? current->pid : 0);
    }
    if (current && r->vector >= 32 && r->vector < 256 && r->vector != 128 && tick_timer_vector((unsigned)r->vector)) {   /* abi3b: user/system split */
        /* System calls run with interrupts off: a tick that came during one is taken on the way out, at the instruction it
         * returns to - that one counts as system time too (once). */
        bool system = !USER_MODE(r) || (current->kret_rip && r->rip == current->kret_rip);
        if (USER_MODE(r) && system) current->kret_rip = 0;
        __atomic_fetch_add(system ? &current->process->system_ticks : &current->process->user_ticks, 1, __ATOMIC_RELAXED);
    }
    if (r->vector == VEC_TLB) { smp_tlb_ipi(); if (USER_MODE(r) && current) segments_user_return(current->space); return r; }
    if (r->vector == VEC_SPURIOUS) return r;
    bool big = false; /* this task holds the big lock while in here */
    if (r->vector == VEC_LAPIC_TIMER || r->vector == VEC_WAKE) {
        if (r->vector == VEC_WAKE) smp_wake_ipi(); else lapic_eoi();
        cpufreq_tick();   /* this CPU's pending performance request (cpufreq.c) */
        if (!USER_MODE(r)) { /* halted, spinning for a lock, or in a syscall: re-checked on the way out */
            if (r->vector == VEC_WAKE) cpu_self()->resched = true;
            return r;
        }
        cpu_self()->resched = false;
        kstat.irqs++;
        if (preempt_due()) task_yield();
        if (cpu_limit_due()) { kernel_lock_acquire(); big = true; cpu_limit_enforce(); }   /* abi3b: RLIMIT_CPU */
        if (big || signals_maybe_pending(current->signals) || task_exiting() || (current->pt && ptrace_trap_wanted(current))) {   /* app3b: PTRACE_INTERRUPT */
            if (!big) kernel_lock_acquire();
            big = true; r = signal_dispatch(r);
        }
        goto leave;
    }
    if (r->vector == 128 && USER_MODE(r) && !current->tracer && nobkl_wanted(r, current->seccomp_mode)) {   /* lock3b: futex + BKL-free calls (nobkl.c); seccomp: ALLOW only; traced tasks: the locked path (ptrace stops) */
        uint64_t call = r->rax;
        int64_t result;
        if (call == 202) { task_syscall_mark(r, 202); result = task_futex_fast(r); task_syscall_mark(NULL, -1); }   /* it may sleep: /proc/PID/syscall */
        else result = syscall_nobkl(r);
        if (result != FUTEX_SLOW) {
            __atomic_fetch_add(&kstat.syscalls, 1, __ATOMIC_RELAXED); r->rax = (uint64_t)result;
            if (__builtin_expect(perfprof_on, 0)) perfprof_nobkl((uint16_t)call);
            if (result == -4 || signals_maybe_pending(current->signals) || task_exiting()) {
                kernel_lock_acquire(); big = true; r = native_syscall_finish(r, call);
            }
            goto leave;
        }
    }
    if (r->vector == 14 && !USER_MODE(r) && !(r->error & 16) && current && !kernel_lock_held() && !spin_held_count()) {   /* lock3b: a user copy of a BKL-free call */
        uint64_t cr2; __asm__ volatile("mov %%cr2,%0" : "=r"(cr2));
        if (user_range(cr2, 1) && !uaccess_smap_violation(r, cr2) && space_fault_fast(current->space, cr2, r->error)) {
            __atomic_fetch_add(&kstat.faults, 1, __ATOMIC_RELAXED); return r;   /* else: resolved under the big lock (page_resolve / uaccess fixup) */
        }
    }
    if (r->vector == 14 && USER_MODE(r)) {
        uint64_t cr2; __asm__ volatile("mov %%cr2,%0" : "=r"(cr2));
        if (space_fault_fast(current->space, cr2, r->error)) { /* counters without the big lock: other threads may fault too */
            __atomic_fetch_add(&kstat.faults, 1, __ATOMIC_RELAXED); current->faults++; __atomic_fetch_add(&current->process->faults, 1, __ATOMIC_RELAXED);
            goto leave;
        }
    }
    bool took = !kernel_lock_held();
    uint64_t prof_wait = __builtin_expect(perfprof_on, 0) && took && current && current->process->pid == 1 ? native_clock_ns() : 0;
    if (took) kernel_lock_acquire();
    if (prof_wait) perfprof_wait("pid1-bkl", (uint16_t)perfprof_bucket(r), native_clock_ns() - prof_wait);   /* pid 1: the big lock's wait */
    big = took;
    if (r->vector == 128 || r->vector == IA32_SYSCALL_VECTOR) kstat.syscalls++; else if (r->vector == 14) { kstat.faults++; if (current && USER_MODE(r)) { current->faults++; current->process->faults++; } } else if (r->vector >= 32) kstat.irqs++;
    if (irq_device_vector((unsigned)r->vector)) {
        { void random_irq(unsigned vector, uint64_t ip); random_irq((unsigned)r->vector, r->rip); }   /* interrupt timing entropy (random.c) */
        LOCKDEP_IRQ_ENTER(); irq_dispatch((unsigned)r->vector); LOCKDEP_IRQ_EXIT(); /* registered handlers: PS/2 input, NIC, MSI devices (irq.c) */
        uint64_t now = native_clock_ns();
        if (now >= next_deadline && !pm_snapshotting()) {   /* hibernation: no wake-ups while memory is saved */
            sched_lock();
            next_deadline = ~0ULL;
            for (struct task* t = timed_waiters; t; t = t->tw_next) {
                if (t->state != WAITING || !t->deadline) continue;
                if (now >= t->deadline) { t->timed_out = true; task_ready(t); }
                else if (t->deadline < next_deadline) next_deadline = t->deadline;
            }
            sched_unlock();
            alarms_expire(now);
            posix_timers_expire(now);   /* POSIX timers, timerfd, CPU-time itimers (posix_timers.c) */
            cgroup_cpu_expire(now);     /* cpu.max periods of throttled cgroups (cgroup.c) */
        }
        irq_eoi((unsigned)r->vector); /* 8259 or local APIC, by interrupt mode */
        if (!USER_MODE(r)) { if (took) kernel_lock_release(); return r; }
        if (cpu_count > 1) bsp_device_polls();
        if (preempt_due()) task_yield();
        if (cpu_limit_due()) cpu_limit_enforce();   /* abi3b: RLIMIT_CPU */
        r = signal_dispatch(r);
    } else {
        r = native_dispatch(r);
        if (LOOPBACK_WAITING && USER_MODE(entry)) task_loopback_deliver();
        if (!USER_MODE(entry)) { if (took) kernel_lock_release(); return r; } /* kernel-mode exception */
    }
leave:
    current->in_call = false;
    for (;;) {
        if (cgroup_return_work && r && current && current->cgroup && !task_exiting()) {   /* freezer, memory.high (cgroup.c) */
            if (!big) { kernel_lock_acquire(); big = true; }
            if (cgroup_user_return() && !task_exiting()) r = signal_dispatch(r);
        }
        if (!r || task_exiting() || !cpu_self()->resched) break;
        /* a wake IPI taken in here, spinning for the big lock: another task is due, or a signal for this one (which may also have come while
         * it was off the CPU). Looked for again, as after an IPI from user mode: the next tick would be late and an idle one's never. */
        cpu_self()->resched = false; if (preempt_due()) task_yield();
        if (signals_maybe_pending(current->signals) || (current->pt && ptrace_trap_wanted(current))) {
            if (!big) { kernel_lock_acquire(); big = true; }
            if (!task_exiting()) r = signal_dispatch(r);
        }
    }
    if (!r || task_exiting()) {
        if (!big) { kernel_lock_acquire(); big = true; }
        if (!r) native_exit_trace(entry, user_termination_signal ? user_termination_signal : (user_result & 255) << 8);
        if (current->pt) task_ptrace_exit_event(entry);   /* app3b: PTRACE_EVENT_EXIT */
        terminate();
    }
    WATCHDOG_TOUCH(cpu_self()->index);   /* back to user mode: this CPU made progress (watchdog.c) */
    if (__builtin_expect(memory_pressure(), 0)) reclaim_wake();   /* an allocation fell below a low watermark: kswapd (no timer) */
    if (__builtin_expect(perfprof_on, 0) && current->process->pid == 1 && current->prof_entry) {   /* the compositor's slow kernel entries */
        perfprof_slow(current->prof_bucket, native_clock_ns() - current->prof_entry, current->pid); current->prof_entry = 0;
    }
    while (current->rseq.event) {   /* rseq (kabi3.c): after a switch, migration or signal; again when a user copy of the update slept (another CPU) */
        if (!big && nobkl_enabled() && rseq_user_return_unlocked(r)) continue;   /* lock3b: unlocked first */
        if (!big) { kernel_lock_acquire(); big = true; }
        r = rseq_user_return(r);
        if (!r || task_exiting()) {
            if (!r) native_exit_trace(entry, user_termination_signal ? user_termination_signal : (user_result & 255) << 8);
            if (current->pt) task_ptrace_exit_event(entry);
            terminate();
        }
    }
    if (__builtin_expect(cpu_self()->resched, 0)) goto leave;   /* (the wait for the lock just above) */
    if (entry->vector == 128 || entry->vector == IA32_SYSCALL_VECTOR || entry->vector < 32) current->kret_rip = r->rip;   /* abi3b: system-time ticks */
    r->flags = (r->flags & ~((3ULL << 12) | (1ULL << 14) | (1ULL << 18))) | 0x202;
    if (big) kernel_lock_release(); /* back to user mode (possibly on another CPU than the one that trapped) */
    serial_drain(); /* console output this syscall queued (its lock spin may acknowledge an LDT shootdown) */
    segments_user_return(current->space); /* last, after any such acknowledgement: this CPU's LDT and DS/ES match the task's */
    return r;
}
int64_t task_clone(struct registers* r) {
    kstat.forks++;
    const uint64_t supported = 0x78000000ULL | 0x01000000ULL | 0x003D0000ULL | 0x4000 | 0x1000 | 0xF00 | 0xFF |  /* +CLONE_NEWNET/NEWIPC, CLONE_PIDFD */
                               0x06020000ULL |                          /* CLONE_NEWCGROUP, CLONE_NEWUTS, CLONE_NEWNS */
                               0x8000 | 0x400000ULL | 0x80000000ULL |   /* kabi3: CLONE_PARENT, CLONE_DETACHED (ignored, Linux), CLONE_IO (hint) */
                               0x2000 | 0x00800000ULL;   /* CLONE_PTRACE, CLONE_UNTRACED (ptrace.c) */
    uint64_t flags = r->rax == 57 ? 17 : r->rax == 58 ? 0x4111 : (uint32_t)r->rdi;   /* Linux: the upper half is ignored */
    uint64_t stack = r->rax == 57 || r->rax == 58 ? 0 : r->rsi;
    bool thread = (flags & 0x10000) != 0;
    if (!current) return -38;
    /* exit signal (low byte): any for a process (none when 0 or not a valid signal), ignored for a thread (Linux) */
    if ((flags & 0x1000) && (thread || (!current->clone3 && (flags & 0x00100000)))) return -22;   /* CLONE_PIDFD */
    /* Go still uses CLONE_DETACHED in legacy clone. It is ignored there,
     * except with CLONE_PIDFD. clone3 rejects it in pidfd.c. */
    if (!current->clone3 && (flags & 0x00400000ULL)) {
        if (flags & 0x1000) return -22;
        flags &= ~0x00400000ULL;
    }
    if (flags & ~supported) {
        char number[24]; uint_to_str((uint32_t)flags, number);
        vga_print("[64] Unsupported clone flags="); vga_print(number); vga_print("\n"); return -38;
    }
    if (((flags & 0x800) && !(flags & 0x100)) || (thread && (!(flags & 0x800) || (flags & 0x4000)))) return -22;
    if ((flags & 0x10000000) && (flags & (0x10000 | 0x200))) return -22;
    if ((flags & 0x10000000) && mntns_chrooted()) return -1;
    if (thread && ((flags & 0x20000000) || current->children_namespace != task_pid_namespace())) return -22;
    if ((flags & 0x08040000) == 0x08040000) return -22;   /* CLONE_NEWIPC | CLONE_SYSVSEM */
    if ((flags & 0x8000) && current->process->identity->space->init == current->process->pid) return -22;   /* kabi3: no CLONE_PARENT from an init (Linux SIGNAL_UNKILLABLE) */
    if (flags & 0x48000000) {   /* CLONE_NEWNET / CLONE_NEWIPC: per-process network / IPC namespaces (namespaces.c) */
        if (thread) return -22;
        /* CAP_SYS_ADMIN is required in the user namespace the netns is created in; when CLONE_NEWUSER is combined
         * the new userns grants it (Linux), so only an unpaired CLONE_NEWNET needs the caller to already hold it. */
        if (!(flags & 0x10000000) && !credentials_capable(current->credentials, credentials_namespace(current->credentials), 21)) return -1;
    }
    if ((flags & 0x80000) && r->r8 && !user_range(r->r8, 1)) return -1;
    if (stack && !user_range(stack, 1)) return -14;
    if ((flags & 0x00100000) && !accessible(r->rdx, 4, true)) return -14;
    if ((flags & 0x01000000) && !user_range(r->r10, 4)) return -14;
    if (nproc_exceeded()) return -11;   /* RLIMIT_NPROC: processes and threads */
    /* CLONE_NEWCGROUP/NEWUTS/NEWNS: CAP_SYS_ADMIN in the child's user namespace (a new one grants it) */
    if ((flags & 0x06020000) && !(flags & 0x10000000) && !credentials_capable(current->credentials, credentials_namespace(current->credentials), 21)) return -1;
    if ((flags & 0x00020200) == 0x00020200) return -22;   /* CLONE_NEWNS with CLONE_FS */
    struct cgroup* child_cgroup = NULL;   /* pids.max is checked here (cgroup.c); CLONE_INTO_CGROUP names the cgroup */
    { int e = cgroup_fork_prepare(current->cgroup, current->clone3 ? current->clone3->cgroup : NULL, thread, &child_cgroup); if (e) return e; }
    reclaim_kernel_room((flags & 0x100) ? 8 : vm_fork_pages());   /* under memory pressure the copy must not fail (swap.h) */
    struct task* child = allocate(); if (!child) { cgroup_fork_cancel(child_cgroup); return -12; }
    child->cgroup = child_cgroup;
    if (flags & 0x02000000) {   /* a new cgroup namespace rooted at the child's cgroup */
        int e; child->cgns = cgroup_ns_new(child_cgroup, &e);
        if (!child->cgns) { release_resources(child); page_free((uint64_t)child); return e; }
    } else child->cgns = current->cgns ? cgroup_ns_get(current->cgns) : NULL;
    if (flags & 0x04000000) {   /* CLONE_NEWUTS: a copy of the names (uts.c) */
        int e; child->uts = uts_ns_new(current->uts, &e);
        if (!child->uts) { release_resources(child); page_free((uint64_t)child); return e; }
    } else child->uts = current->uts ? uts_ns_get(current->uts) : NULL;
    int credential_error;
    child->credentials = credentials_clone(current->credentials, (flags & 0x10000000) != 0, &credential_error);
    if (!child->credentials) { release_resources(child); page_free((uint64_t)child); return credential_error; }
    if (flags & 0x20000000) {
        child->children_namespace = pid_namespace_create(current->children_namespace, child->credentials, &credential_error);
        if (!child->children_namespace) { release_resources(child); page_free((uint64_t)child); return credential_error; }
    } else { child->children_namespace = current->children_namespace; pid_namespace_retain(child->children_namespace); }
    child->identity = pid_allocate(child->children_namespace); if (!child->identity) goto failed;
    child->pid = child->identity->numbers[0];
    child->process = thread ? current->process : process_new(child->identity, current->process); if (!child->process) goto failed;
    if (!thread) child->process->exit_signal = (uint8_t)(flags & 255);
    if (!thread && (flags & 0x8000)) {   /* kabi3: CLONE_PARENT - a sibling: the caller's parent, and the caller's exit signal (Linux copy_process) */
        child->process->parent = current->process->parent; child->process->forker = current->process->forker; child->process->exit_signal = current->process->exit_signal;
        child->process->parent_exec_id = current->process->parent_exec_id;
    }
    child->net_slot = current->net_slot; nsobj_retain(NSOBJ_NET, child->net_slot);   /* net3b: the creating thread's */
    if (!thread) for (unsigned kind = 0; kind < 2; kind++) if (flags & (kind == NSOBJ_NET ? 0x40000000ULL : 0x08000000ULL)) {
        /* owned by the child's user namespace: the new one when CLONE_NEWUSER is combined */
        int slot = nsobj_create(kind, credentials_namespace(child->credentials)); if (slot < 0) goto failed;
        uint32_t* held = kind == NSOBJ_NET ? &child->net_slot : &child->process->ns_slot[kind];
        nsobj_release(kind, *held); *held = (uint32_t)slot;
    }
    if (flags & 0x100) { child->space = current->space; space_retain(child->space); }
    else { child->space = space_clone(current->space); if (!child->space) goto failed; }
    child->descriptors = fd_table_clone(current->descriptors, (flags & 0x400) != 0); if (!child->descriptors) goto failed;
    child->filesystem = filesystem_clone(current->filesystem, (flags & 0x200) != 0); if (!child->filesystem) goto failed;
    if (flags & 0x20000) {   /* CLONE_NEWNS: a copy of the mount namespace, owned by the child's user namespace (mount.c) */
        int e; struct mnt_namespace* ns = mntns_copy(filesystem_mntns(child->filesystem), credentials_namespace(child->credentials), &e);
        if (!ns) goto failed;
        filesystem_set_mntns(child->filesystem, ns);
    }
    child->signals = signals_create(current->signals, (flags & 0x800) != 0); if (!child->signals) goto failed;
    if (thread && !signals_share_pending(child->signals, current->signals)) goto failed;
    if ((flags & 0x100) && !(flags & 0x4000)) signals_disable_altstack(child->signals);
    if (current->clone3 && current->clone3->clear_sighand) signals_reset_handlers(child->signals);   /* CLONE_CLEAR_SIGHAND */
    /* shortcut: SysV semaphore state is immutable until those mutation syscalls exist. */
    if (flags & 0x01000000) {
        space_activate(child->space);
        bool ok = accessible(r->r10, 4, true);
        if (ok) uput32(r->r10, pid_number(child->identity, child->identity->space));
        space_activate(current->space);
        if (!ok) { release_resources(child); if (!thread) process_reap(child->process); page_free((uint64_t)child); return -14; }
    }
    child->initial = current->clone3 ? *current->clone3->frame : *r; child->initial.rax = 0;   /* clone3: the caller's registers */
    if (stack) child->initial.rsp = stack;
    child->initial.flags = (child->initial.flags & ~((3ULL << 12) | (1ULL << 14) | (1ULL << 18))) | 0x202;
    child->fs = flags & 0x80000 ? r->r8 : read_msr(0xC0000100); child->gs = read_msr(0xC0000101);
    segments_clone(&child->seg, &current->seg, (flags & 0x80000) != 0); /* selectors + TLS slots (CLONE_SETTLS: FS 0) */
    fpu_save(child->fpu);
    if (flags & 0x00200000) child->clear_tid = r->r10;
    child->executable = kstr_get(current->executable);
    /* the policy is inherited (SCHED_RESET_ON_FORK is not stored by sched_setscheduler; clone bit 0x40000000 is
     * CLONE_NEWNET, which must not reset it) */
    child->devices_group = current->devices_group;
    child->nice = current->nice; child->policy = current->policy; child->rt_priority = current->rt_priority; child->cpu_mask = current->cpu_mask;
    child->notsc = current->notsc;   /* abi3b: the TSC mode is inherited (Linux copies TIF_NOTSC) */
    if (child->policy == 6) child->policy = 0;   /* abi3b: no deadline bandwidth is inherited (Linux refuses the fork, EAGAIN, unless reset-on-fork) */
    if (current->reset_on_fork) {   /* kabi3: SCHED_RESET_ON_FORK - the child starts as SCHED_NORMAL, nice >= 0, without the flag */
        if (child->policy == 1 || child->policy == 2) { child->policy = 0; child->rt_priority = 0; }
        if (child->nice < 0) child->nice = 0;
        child->reset_on_fork = false;
    }
    uint64_t clock = cgroup_sched_on ? cgroup_sched_floor(child->cgroup) : min_vruntime;   /* the child's scheduling level */
    child->runnable_since = native_clock_ns(); child->vruntime = current->vruntime > clock && child->cgroup == current->cgroup ? current->vruntime : clock;
    child->executable_inode = current->executable_inode; child->executable_deleted = current->executable_deleted;
    child->exe_memory = current->exe_memory; if (child->exe_memory) memory_file_retain(child->exe_memory);
    child->seccomp_mode = current->seccomp_mode; child->seccomp_filters = current->seccomp_filters; /* seccomp survives fork/clone */
    seccomp_filter_retain(child->seccomp_filters);
    child->persona = current->persona;   /* personality(2) is inherited across fork/clone */
    child->mempolicy = current->mempolicy; child->ioprio = current->ioprio;   /* NUMA policy, I/O priority (kabi.c) */
    if (!(flags & 0x100) && current->rseq.area) { child->rseq = current->rseq; child->rseq.event = true; }   /* rseq_fork */
    if (flags & 0x00100000) {
        if (!accessible(r->rdx, 4, true)) { release_resources(child); if (!thread) process_reap(child->process); page_free((uint64_t)child); return -14; }
        uput32(r->rdx, pid_number(child->identity, task_pid_namespace()));
    }
    if (flags & 0x1000) {   /* CLONE_PIDFD: the parent's pidfd exists before the child can run (pidfd.c) */
        int error = pidfd_clone_install(child->identity, current->clone3 ? current->clone3->pidfd : r->rdx);
        if (error) { release_resources(child); if (!thread) process_reap(child->process); page_free((uint64_t)child); return error; }
    }
    if (thread) child->process->threads++;
    child->slack = child->slack_default = current->slack;   /* kabi3: the creator's current one is both (Linux copy_process; LTP prctl08) */
    unsigned traced_event = current->pt ? ptrace_clone_attach(child, flags) : 0;   /* app3b: before the child can run */
    if (flags & 0x4000) { child->vfork_parent = current; current->vfork_child = child; }   /* the child may be through, and gone, before the parent leaves its event stop */
    uint32_t child_tid = child->pid;
    cgroup_fork_commit(child->cgroup, !thread);
    pid_publish(child->identity);
    child->next = tasks; tasks = child; population++;
    sched_lock(); rq_add(child); if (task_cpus(child)) kick(child); else smp_wake_idle(); sched_unlock();   /* (confined: on its own CPUs) */
    uint32_t pid = pid_number(child->identity, task_pid_namespace());
    if (traced_event) ptrace_clone_event(r, traced_event, child_tid);   /* app3b: PTRACE_EVENT_FORK/VFORK/CLONE */
    if (flags & 0x4000) {
        while (current->vfork_child) {
            if (task_exiting() || signals_kill_pending()) { current->vfork_child->vfork_parent = NULL; current->vfork_child = NULL; break; }
            sched_lock(); current->channel = child; current->state = WAITING; rq_remove(current); wait_link(current); sched_unlock();
            task_yield();
            sched_lock(); wait_unlink(current); current->channel = NULL; sched_unlock();
        }
        if (current->pt) ptrace_vfork_done(r, child_tid, pid);   /* app3b (the child may be reaped: looked up by tid) */
    }
    return pid;
failed:
    release_resources(child); if (child->process && !thread) process_reap(child->process); page_free((uint64_t)child); return -12;
}
int task_unshare(uint64_t flags) {
    if (!flags) return 0;
    if (flags & ~0x7E020200ULL) return -38;   /* +CLONE_NEWNET/NEWIPC, CLONE_NEWCGROUP, CLONE_NEWUTS, CLONE_NEWNS */
    /* net3b: CLONE_NEWNET moves only the calling thread (Linux; Go runtimes do it from a locked OS thread) */
    if (!current || ((flags & 0x38000000) && current->process->threads - current->process->io_workers != 1)) return -22;
    if ((flags & 0x06020000) && !(flags & 0x10000000) && !credentials_capable(current->credentials, credentials_namespace(current->credentials), 21)) return -1;
    if (flags == 0x02000000ULL) {   /* CLONE_NEWCGROUP: rooted at the caller's cgroup (CAP_SYS_ADMIN in its user namespace, or a new one) */
        int e; struct cgroup_ns* ns = cgroup_ns_new(current->cgroup, &e); if (!ns) return e;
        if (current->cgns) cgroup_ns_put(current->cgns);
        current->cgns = ns; return 0;
    }
    /* CAP_SYS_ADMIN in the user namespace the new net/IPC namespace is created in (the new one with CLONE_NEWUSER) */
    if ((flags & 0x48000000) && !(flags & 0x10000000) && !credentials_capable(current->credentials, credentials_namespace(current->credentials), 21)) return -1;
    if ((flags & 0x10000000) && mntns_chrooted()) return -1;
    if ((flags & 0x20000000) && current->children_namespace != task_pid_namespace()) return -22;
    int error; struct credentials* next = credentials_clone(current->credentials, (flags & 0x10000000) != 0, &error);
    if (!next) return error;
    struct pid_namespace* space = NULL;
    if (flags & 0x20000000) {
        space = pid_namespace_create(task_pid_namespace(), next, &error);
        if (!space) { credentials_destroy(next); return error; }
    }
    struct filesystem_state* filesystem = NULL;
    if (flags & 0x10020200) {   /* CLONE_FS, CLONE_NEWUSER, CLONE_NEWNS: an own filesystem state */
        filesystem = filesystem_clone(current->filesystem, false);
        if (!filesystem) { if (space) pid_namespace_release(space); credentials_destroy(next); return -12; }
    }
    if (flags & 0x20000) {   /* CLONE_NEWNS: owned by the new user namespace when one is made too */
        struct mnt_namespace* ns = mntns_copy(filesystem_mntns(filesystem), credentials_namespace(next), &error);
        if (!ns) { filesystem_release(filesystem); if (space) pid_namespace_release(space); credentials_destroy(next); return error; }
        filesystem_set_mntns(filesystem, ns);
    }
    struct uts_ns* uts = NULL; struct cgroup_ns* cgns = NULL; int slots[2] = {-1, -1};
    if (flags & 0x06000000) {   /* CLONE_NEWUTS, CLONE_NEWCGROUP: owned by the new user namespace when one is made too */
        struct credentials* saved = credentials_current(); credentials_activate(next);
        bool made = !(flags & 0x04000000) || (uts = uts_ns_new(current->uts, &error));
        if (made && (flags & 0x02000000)) made = (cgns = cgroup_ns_new(current->cgroup, &error)) != NULL;
        credentials_activate(saved); if (!made) goto failed;
    }
    for (unsigned kind = 0; kind < 2; kind++) if (flags & (kind == NSOBJ_NET ? 0x40000000ULL : 0x08000000ULL)) {
        slots[kind] = nsobj_create(kind, credentials_namespace(next));
        if (slots[kind] < 0) { error = slots[kind]; goto failed; }
    }
    /* from here on nothing fails */
    struct credentials* previous = current->credentials; current->credentials = next;
    if (space) { pid_namespace_release(current->children_namespace); current->children_namespace = space; }
    for (unsigned kind = 0; kind < 2; kind++) if (slots[kind] >= 0) {
        uint32_t* held = kind == NSOBJ_NET ? &current->net_slot : &current->process->ns_slot[kind];   /* net3b: per thread */
        nsobj_release(kind, *held); *held = (uint32_t)slots[kind];
        if (kind == NSOBJ_NET) netns_activate(NULL);
    }
    if (filesystem) {
        struct filesystem_state* previous_fs = current->filesystem; current->filesystem = filesystem;
        filesystem_activate(filesystem); filesystem_release(previous_fs);
    }
    credentials_activate(next); credentials_destroy(previous);
    if (uts) { if (current->uts) uts_ns_put(current->uts); current->uts = uts; }
    if (cgns) { if (current->cgns) cgroup_ns_put(current->cgns); current->cgns = cgns; }
    return 0;
failed:
    if (slots[NSOBJ_NET] >= 0) nsobj_release(NSOBJ_NET, (unsigned)slots[NSOBJ_NET]);
    if (cgns) cgroup_ns_put(cgns);
    if (uts) uts_ns_put(uts);
    if (filesystem) filesystem_release(filesystem);
    if (space) pid_namespace_release(space);
    credentials_destroy(next); return error;
}
/* ---- kabi3: unshare(2) as Linux ksys_unshare, around task_unshare (namespaces, CLONE_FS) ----
 * Flags unshare(2) does not know are EINVAL. CLONE_FILES gives the caller a private copy of a shared descriptor table
 * (allocated before anything is committed, so a failure changes nothing); CLONE_THREAD, CLONE_SIGHAND and CLONE_VM
 * succeed only with nothing to unshare - one thread, handlers and memory not shared with another process (Linux
 * check_unshare_flags; CLONE_VM implies CLONE_SIGHAND implies CLONE_THREAD, CLONE_NEWUSER implies CLONE_THREAD);
 * CLONE_SYSVSEM and CLONE_NEWIPC apply and drop the SEM_UNDO adjustments (Linux exit_sem). */
int task_unshare_call(uint64_t flags) {
    if (!current) return -38;
    const uint64_t known = 0x80 | 0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x20000 | 0x40000 | 0x02000000 | 0x04000000 |
                           0x08000000 | 0x10000000 | 0x20000000 | 0x40000000;
    if (flags & ~known) return -22;
    const uint64_t own = 0x100 | 0x400 | 0x800 | 0x10000 | 0x40000;   /* VM, FILES, SIGHAND, THREAD, SYSVSEM */
    uint64_t checks = flags;
    if (checks & 0x10000000) checks |= 0x10000;
    if (checks & 0x100) checks |= 0x800;
    if (checks & 0x800) checks |= 0x10000;
    struct process* p = current->process;
    if ((checks & 0x10000) && p->threads - p->io_workers != 1) return -22;
    if ((checks & 0x800) && signals_handler_references(current->signals) > p->threads) return -22;
    if ((checks & 0x100) && space_reference_count(current->space) > p->threads) return -22;   /* (a vfork child shares it) */
    struct descriptor_table* table = NULL;
    if ((flags & 0x400) && fd_table_shared(current->descriptors) && !(table = fd_table_clone(current->descriptors, false))) return -12;
    int error = task_unshare(flags & ~own);
    if (error) { if (table) fd_table_release(table); return error; }
    if (table) {
        struct descriptor_table* previous = current->descriptors;
        current->descriptors = table; fd_table_activate(table); fd_table_release(previous);   /* (still shared: nothing closes) */
    }
    if (flags & (0x40000 | 0x08000000)) sysvipc_unshare_sem(p->pid);
    return 0;
}
int task_oom_kill(uint32_t pid);
int task_exec(struct registers* r, uint64_t entry, uint64_t stack, struct address_space* space, const char* executable, uint64_t inode, bool deleted, const void* file) {
    if (!current) return -38;
    if (current->process->threads != 1) { int error = task_kill_other_threads(); if (error) return error; }   /* Linux de_thread */
    /* What the old program arranged goes first: the last reference to a ring or a file can sleep here for as long as a FUSE
     * daemon likes. After the barrier nothing sleeps until the new program is in place, so that a tracer which attached
     * meanwhile limits the new credentials, and one that comes later is judged by them. */
    block_io_barrier();   /* (as in terminate: files are released) */
    clear_child_tid();
    iouring_task_exec(current->pid, current->process->pid);   /* io_uring_task_cancel (iouring.c) */
    kabi3_task_exit(current->pid, true); aio_exit(current->process->pid);   /* robust list, membarrier, AIO contexts */
    mqueue_process_gone(current->process->pid);   /* mq_notify registrations (mqueue.c) */
    current->rseq = (struct task_rseq){0};
    block_io_barrier();   /* what other tasks may be looking at (credentials, signals, the address space) goes below */
    /* No way back to the old program: a failure ends the process as SIGKILL would (Linux point_of_no_return) */
    #define EXEC_FAIL(e) do { task_oom_kill(current->process->pid); return (e); } while (0)
    struct descriptor_table* descriptors = fd_table_clone(current->descriptors, false); if (!descriptors) EXEC_FAIL(-12);
    /* The set-ID bits of `file` count for this exec alone: armed after the last sleep, taken back at once. (Armed before the
     * wait for the other threads, they were given to whatever program another task started in between.) */
    native_exec_identity(file, true);
    struct credentials* credentials = credentials_exec_traced(current->credentials, current->tracer ? current->tracer_credentials : NULL, space);
    native_exec_identity(file, false);
    if (!credentials) { fd_table_release(descriptors); EXEC_FAIL(-12); }
    struct signal_state* signals = signals_exec(current->signals);
    if (!signals) { credentials_destroy(credentials); fd_table_release(descriptors); EXEC_FAIL(-12); }
    struct filesystem_state* filesystem = filesystem_clone(current->filesystem, false);
    if (!filesystem) { signals_destroy(signals); credentials_destroy(credentials); fd_table_release(descriptors); EXEC_FAIL(-12); }
    #undef EXEC_FAIL
    struct address_space* previous_space = current->space;
    struct descriptor_table* previous_descriptors = current->descriptors;
    struct signal_state* previous_signals = current->signals;
    struct credentials* previous_credentials = current->credentials;
    struct filesystem_state* previous_filesystem = current->filesystem;
    if (current->tracer) space_touch(space);
    signals_take(signals, previous_signals);
    current->space = space; current->descriptors = descriptors; current->signals = signals;
    current->credentials = credentials;
    /* Another program: signals that were chosen for the one before it do not reach it (Linux begin_new_exec) */
    current->process->exec_id = ++exec_id_last; current->process->exit_signal = 17;
    if (credentials_exec_raised(previous_credentials, credentials)) current->pdeath = 0;
    memset(current->comm, 0, sizeof(current->comm));   /* named after the program again */
    keyring_process_exec(current->process->pid);
    current->filesystem = filesystem; filesystem_activate(filesystem); filesystem_release(previous_filesystem);
    current->clear_tid = current->fs = current->gs = 0; current->process->executed = true;
    uint32_t former_tid = ptrace_visible_tid(current);   /* PTRACE_EVENT_EXEC's message */
    posix_timers_exec(current->process->pid);   /* POSIX timers end at exec, itimers stay (posix_timers.c) */
    pid_retain(current->process->identity); pid_release(current->identity); current->identity = current->process->identity;
    current->pid = current->process->pid;
    kstr_put(current->executable); current->executable = kstr_new(executable);
    current->executable_inode = inode; current->executable_deleted = deleted;
    space_activate(space); fd_table_activate(descriptors); signals_activate(signals);
    credentials_activate(credentials); credentials_destroy(previous_credentials);
    if (credentials_exec_secure(false) && current->process->other_limits[3].soft > NATIVE_STACK_SIZE) current->process->other_limits[3].soft = NATIVE_STACK_SIZE;   /* RLIMIT_STACK, as Linux */
    fd_close_exec(); fd_table_release(previous_descriptors); signals_destroy(previous_signals); space_release(previous_space);
    proc_release_dead_images();   /* /proc/PID/mem etc. bound to the old image stop pinning it */
    segments_exec(&current->seg); reset_user_fpu(); /* null selectors, FS/GS bases 0, TLS slots cleared */
    *r = (struct registers){.rip = entry, .rsp = stack, .cs = USER_CS, .ss = USER_DS, .flags = 0x202, .vector = 128};
    release_vfork(current);
    if (current->pt) ptrace_exec_event(r, former_tid);   /* app3b: PTRACE_EVENT_EXEC / the post-exec SIGTRAP */
    return 0;
}
/* options: WNOHANG 1, WSTOPPED/WUNTRACED 2, WEXITED 4, WCONTINUED 8; *event: 0 exited, 1 stopped, 2 continued. */
static int wait_child(int64_t pid, uint64_t group, uint64_t options, struct process** selected, int* event, struct task** traced) {
    if (!current) return -10;
    int interrupted = 0;
    for (;;) {
        bool found = false;
        for (struct task* t = tasks; t && pid >= -1 && pid != 0 && !group; t = t->next) {   /* ptrace stops are always reported */
            if (!t->tracer || t->tracer->process != current->process || (t->state == ZOMBIE && !t->traced_exit)) continue;
            uint32_t visible = task_visible_pid(t->pid);
            if (!visible || (pid > 0 && visible != (uint64_t)pid)) continue;
            found = true;
            if (t->state == ZOMBIE ? (options & 4) != 0 : t->traced_stop && t->traced_resume < 0 && !t->traced_reported) { *traced = t; return visible; }
        }
        for (struct process* t = processes; t; t = t->next) {
            uint32_t visible = task_visible_pid(t->pid);
            if (t->parent != task_pid() || !visible || (pid > 0 && visible != (uint64_t)pid) ||
                (group && task_visible_pid(t->group) != group)) continue;
            /* __WALL: every child; else __WCLONE selects exactly the "clone" children (exit signal not SIGCHLD) */
            if (!(options & 0x40000000) && (t->exit_signal != 17) != ((options & 0x80000000) != 0)) continue;
            found = true;
            int kind = !t->threads ? ((options & 4) ? 0 : -1) : t->report == 1 && (options & 2) ? 1 : t->report == 2 && (options & 8) ? 2 : -1;
            if (kind >= 0) { *selected = t; *event = kind; return visible; }
        }
        if (!found) return -10;
        if (options & 1) return 0;
        if (interrupted) return interrupted;
        interrupted = task_wait_channel(current);
    }
}
struct rusage64 { int64_t utime[2], stime[2], maxrss, ixrss, idrss, isrss, minflt, majflt, nswap, inblock, oublock, msgsnd, msgrcv, nsignals, nvcsw, nivcsw; };
_Static_assert(sizeof(struct rusage64) == 144, "struct rusage ABI");
/* abi3b: CPU time split into user and system time by the tick samples (system_part). */
static void rusage_copy(uint64_t address, uint64_t cpu_ns, uint64_t system_ns, uint64_t maxrss_kb, uint64_t faults, uint64_t voluntary, uint64_t involuntary) {
    struct rusage64 usage = {0};
    if (system_ns > cpu_ns) system_ns = cpu_ns;
    uint64_t user_ns = cpu_ns - system_ns;
    usage.utime[0] = (int64_t)(user_ns / 1000000000); usage.utime[1] = (int64_t)(user_ns % 1000000000 / 1000);
    usage.stime[0] = (int64_t)(system_ns / 1000000000); usage.stime[1] = (int64_t)(system_ns % 1000000000 / 1000);
    usage.maxrss = (int64_t)maxrss_kb; usage.minflt = (int64_t)faults; usage.nvcsw = (int64_t)voluntary; usage.nivcsw = (int64_t)involuntary;
    copy_to_user((void*)address, &usage, sizeof(usage));
}
static void child_rusage(uint64_t address, struct process* child) {
    rusage_copy(address, child->cpu_ns + child->child_cpu_ns, process_system_ns(child, child->cpu_ns) + child->child_stime_ns, child->maxrss_kb > child->child_maxrss_kb ? child->maxrss_kb : child->child_maxrss_kb,
                child->faults + child->child_faults, child->voluntary + child->child_voluntary, child->involuntary + child->child_involuntary);
}
/* A waited-for child's usage (and that of its waited-for descendants) moves to RUSAGE_CHILDREN. */
static void reap_child(struct process* child) {
    struct process* p = current->process;
    p->child_cpu_ns += child->cpu_ns + child->child_cpu_ns; p->child_faults += child->faults + child->child_faults;
    p->child_stime_ns += process_system_ns(child, child->cpu_ns) + child->child_stime_ns;   /* abi3b */
    p->child_voluntary += child->voluntary + child->child_voluntary; p->child_involuntary += child->involuntary + child->child_involuntary;
    uint64_t rss = child->maxrss_kb > child->child_maxrss_kb ? child->maxrss_kb : child->child_maxrss_kb;
    if (rss > p->child_maxrss_kb) p->child_maxrss_kb = rss;
    process_reap(child);
}
/* A tracee's report for wait4 and waitid: taken before the copies to user memory, which may sleep while another thread
 * of the tracer waits for the same tracee. status: the exit status, or the wait code of the ptrace stop. */
struct traced_report { bool exited; int status; uint32_t uid; uint64_t cpu_ns, system_ns, faults, voluntary, involuntary; };
static struct traced_report traced_take(struct task* t, bool keep) {
    bool exited = t->state == ZOMBIE;
    struct traced_report o = {exited, exited ? t->status : (int)ptrace_wait_code(t), exited ? credentials_kernel_id(t->credentials, false, 0) : t->process->uid,
                              t->cpu_ns, exited ? process_system_ns(t->process, t->cpu_ns) : 0, t->faults, t->voluntary, t->involuntary};
    if (!keep) { if (exited) ptrace_collect(t); else t->traced_reported = true; }
    return o;
}
static int traced_usage(uint64_t usage, const struct traced_report* o) {
    if (!accessible(usage, sizeof(struct rusage64), true)) return -14;
    if (o->exited) rusage_copy(usage, o->cpu_ns, o->system_ns, 0, o->faults, o->voluntary, o->involuntary); else clear_user(usage, sizeof(struct rusage64));
    return 0;
}
int64_t task_wait4(int64_t pid, uint64_t status, uint64_t options, uint64_t usage) {
    if (options & ~(11ULL | 0xE0000000ULL)) return -22;   /* __WNOTHREAD, __WALL, __WCLONE accepted */
    if (pid == -2147483648LL) return -3;   /* kabi3: INT_MIN has no process group to negate (Linux ESRCH; LTP waitpid04) */
    options &= 11ULL | 0xC0000000ULL;   /* __WALL/__WCLONE select clone children (wait_child) */
    if ((status && !accessible(status, 4, true)) || (usage && !accessible(usage, sizeof(struct rusage64), true))) return -14;
    uint64_t group = pid == 0 && current ? task_visible_pid(current->process->group) : pid < -1 ? 0ULL - (uint64_t)pid : 0;
    struct process* child = NULL; struct task* traced = NULL; int event = 0; int result = wait_child(pid, group, options | 4, &child, &event, &traced);
    if (result <= 0) return result;
    if (traced) {
        struct traced_report o = traced_take(traced, false);
        if (status && (!accessible(status, 4, true) || uput32(status, (uint32_t)(o.exited ? o.status : o.status << 8 | 0x7F)))) return -14;
        return usage && traced_usage(usage, &o) ? -14 : result;
    }
    if ((status && !accessible(status, 4, true)) || (usage && !accessible(usage, sizeof(struct rusage64), true))) return -14; /* after the sleep */
    if (status) uput32(status, (uint32_t)(event == 1 ? child->stop_signal << 8 | 0x7F : event == 2 ? 0xFFFF : child->status));
    if (usage) child_rusage(usage, child);
    if (event) child->report = 0; else reap_child(child);
    return result;
}
static int waitid_found;
int task_waitid_found(void) { return waitid_found; }
int task_waitid(uint64_t kind, uint64_t id, uint64_t address, uint64_t options, uint64_t usage) {
    if (!kind) id = 0;   /* abi3b: P_ALL ignores the id (io_uring passes -1: liburing waitid.t test_cancel_race) */
    if (kind > 2 || id > 0x7FFFFFFF || (kind == 1 && !id) ||
        (options & ~(0x100000FULL | 0xE0000000ULL)) || !(options & 14)) return -22;
    if ((address && !accessible(address, 128, true)) || (usage && !accessible(usage, sizeof(struct rusage64), true))) return -14;
    int64_t pid = kind == 1 ? (int64_t)id : -1;
    uint64_t group = kind != 2 ? 0 : id ? id : current ? task_visible_pid(current->process->group) : 0;
    struct process* child = NULL; struct task* traced = NULL; int event = 0; int result = wait_child(pid, group, options, &child, &event, &traced);
    if (result < 0) return result;
    waitid_found = result;   /* pidfd.c: waitid(P_PIDFD) on a non-blocking pidfd found nothing -> EAGAIN */
    if (traced) {   /* CLD_TRAPPED, or a tracee's exit (CLD_EXITED/CLD_KILLED; its process may be gone) */
        struct traced_report o = traced_take(traced, (options & 0x1000000) != 0); int s = o.status;
        if (address) {
            uint32_t info[32] = {0}; info[0] = 17; info[2] = o.exited ? ((s & 127) ? ((s & 0x80) ? 3 : 2) : 1) : 4; info[4] = result;   /* abi3b: CLD_DUMPED */
            info[5] = credentials_visible_id(o.uid, false); info[6] = o.exited ? ((s & 127) ? s & 127 : s >> 8) : s;
            if (!accessible(address, 128, true) || copy_to_user((void*)address, info, sizeof(info))) return -14;
        }
        return usage ? traced_usage(usage, &o) : 0;
    }
    if ((address && !accessible(address, 128, true)) || (usage && !accessible(usage, sizeof(struct rusage64), true))) return -14; /* after the sleep */
    if (address) {
        uint32_t info[32] = {0};
        if (child) {
            info[0] = 17; info[4] = result; info[5] = credentials_visible_id(child->uid, false);
            if (event) { info[2] = event == 1 ? 5 : 6; info[6] = event == 1 ? child->stop_signal : 18; }
            else { info[2] = (child->status & 127) ? ((child->status & 0x80) ? 3 : 2) : 1; info[6] = (child->status & 127) ? child->status & 127 : child->status >> 8; }   /* abi3b: CLD_DUMPED with a core (LTP waitid10) */
        }
        copy_to_user((void*)address, info, sizeof(info));
    }
    if (usage) { if (child) child_rusage(usage, child); else clear_user(usage, sizeof(struct rusage64)); }
    if (child && !(options & 0x1000000)) { if (event) child->report = 0; else reap_child(child); }
    return 0;
}
/* task_signal_info (rt_sigqueueinfo, pidfd_send_signal): a caller-built siginfo replaces the SI_USER/SI_TKILL record */
static const void* custom_info;
/* Linux SIGNAL_UNKILLABLE (sig_task_ignored): the init of a pid namespace (the global one included) gets from kill(2),
 * tkill/tgkill, rt_sig(tg)queueinfo and pidfd_send_signal only the signals it handles; SIGKILL/SIGSTOP from an ancestor
 * namespace still reach a namespace's init, never the global init (kill(-1) skips init already). SIGCONT resumes one that
 * is stopped. The kernel's own signals to a process group (terminals, orphan_hangup) follow the same rule. */
static bool init_ignores(struct process* p, struct signal_state* state, uint64_t number) {
    struct pid_namespace* space = p->identity->space;
    if (!number || number == 18 || space->init != p->pid || signals_has_handler(state, (unsigned)number)) return false;
    if (number != 9 && number != 19 && signals_masked(state, (unsigned)number)) return false;   /* blocked: never ignored (sig_ignored) */
    return space == pid_namespace_root() || !((number == 9 || number == 19) && space != task_pid_namespace());
}
bool task_init_ignores(uint64_t number) { return current && init_ignores(current->process, current->signals, number); }
bool task_is_init(void) { struct process* p = current ? current->process : NULL; return p && p->identity && p->identity->space->init == p->pid; }   /* (a kernel thread has no identity) */
static int custom_enqueue(struct signal_state* state, bool group) {
    int result = signals_enqueue_info(state, custom_info, group, NULL); return result == 1 ? 0 : result;
}
/* Linux complete_signal: a process signal goes to the task it names (else the leader), if that one does not block it */
static struct task* signal_recipient(struct process* p, struct task* first, unsigned number) {
    struct task* recipient = NULL;
    if (first && first->process == p && first->state != ZOMBIE && !signals_masked(first->signals, number)) return first;
    for (struct task* t = tasks; t; t = t->next) if (t->process == p && t->state != ZOMBIE) { recipient = t; if (!signals_masked(t->signals, number)) break; }
    return recipient;
}
int task_signal(int64_t pid, uint64_t number, int code) {
    if (number > 64) return -22;
    if (!current) return -3;
    int result = -3;
    /* kabi3: Linux kill_pid_info: the ID names a task - a thread's ID signals its process (kill/rt_sigqueueinfo with a
     * TID), and complete_signal offers the signal to the named task (a process's leader) first if it does not block it. */
    uint32_t named_id = pid > 0 && pid <= 0x7FFFFFFF ? task_internal_pid((uint32_t)pid) : 0;
    struct task* named = named_id ? find(named_id) : NULL;
    if (named && (named->state == ZOMBIE || !named->process)) named = NULL;
    if (named && named->process->pid != named->pid) { uint32_t group = task_visible_pid(named->process->pid); if (group) pid = group; }
    for (struct process* p = processes; p; p = p->next) {
        uint32_t visible = task_visible_pid(p->pid);
        bool matches = visible && (pid > 0 ? (uint64_t)pid == visible : pid == 0 ? p->group == current->process->group :
                       pid == -1 ? p != current->process && visible != 1 : (uint64_t)task_visible_pid(p->group) == 0ULL - (uint64_t)pid);
        if (!matches) continue;
        if (!p->threads) { result = 0; continue; }
        struct task* leader = find(p->pid);
        struct task* recipient = signal_recipient(p, named && named->process == p ? named : leader, (unsigned)number);
        if (!recipient) panic("process without a live thread");
        if (!credentials_signal_allowed(leader && leader->state != ZOMBIE ? leader->credentials : recipient->credentials) &&
            !(number == 18 && p->session == current->process->session)) { /* SIGCONT may reach any process of the session */
            if (result) result = -1; continue;
        }
        struct pid_namespace* space = p->identity->space;
        if (init_ignores(p, recipient->signals, number)) { result = 0; continue; }   /* SIGNAL_UNKILLABLE */
        job_signal(p, (unsigned)number);
        int error = custom_info && number ? custom_enqueue(recipient->signals, true) :
                    signals_enqueue(recipient->signals, number, code, pid_number(current->process->identity, space), task_kernel_uid(), 0, true);
        if (!error) {
            result = 0;
            wake_process(p);
        } else if (result) result = error;
    }
    return result;
}
int task_thread_signal(int32_t group, int32_t tid, uint64_t number) {
    if (tid <= 0 || number > 64) return -22;
    struct task* target = find(task_internal_pid((uint32_t)tid));
    if (!target || target->state == ZOMBIE) {   /* kabi3 r3: an unreaped zombie leader takes the signal and drops it (Linux) */
        uint32_t internal = task_internal_pid((uint32_t)tid);
        return internal && task_zombie_process(internal) && (!group || task_visible_pid(internal) == (uint32_t)group) ? 0 : -3;
    }
    if (group && task_visible_pid(target->process->pid) != (uint32_t)group) return -3;
    if (!credentials_signal_allowed(target->credentials)) return -1;
    struct pid_namespace* space = target->identity->space;
    if (init_ignores(target->process, target->signals, number)) return 0;   /* SIGNAL_UNKILLABLE */
    job_signal(target->process, (unsigned)number);
    int result = custom_info && number ? custom_enqueue(target->signals, false) :
                 signals_enqueue(target->signals, number, -6, pid_number(current->process->identity, space), task_kernel_uid(), 0, false);
    sched_lock();
    if (!result && target->state == WAITING) task_ready(target);
    else if (!result && target->on_cpu && target != current) kick(target);
    sched_unlock();
    return result;
}
/* abi3b: io_uring futex waits (iouring.c futex_arm), queued at submission as Linux io_futex_wait: one node per word, a
 * shared `fired` (-1, then the index of the word woken), the ring as channel; FIFO, sched_lock. FUTEX_WAKE fires them
 * before task waiters (no sleeping task to run: the ring's pump completes the request). */
struct futex_async { struct futex_async* next; struct futex_key key; uint32_t mask, index; volatile int32_t* fired; void* channel; volatile unsigned* counter; };
static struct futex_async *futex_async_head, *futex_async_tail;
static void wake_channel_locked(void* channel) {   /* task_wake_channel with sched_lock held */
    for (struct task *t = wait_buckets[wait_hash((uint64_t)(uintptr_t)channel)], *next; t; t = next) {
        next = t->w_next;
        if (t->state == WAITING && t->channel == channel) task_ready(t);
    }
}
int task_futex_async_arm(unsigned count, const uint64_t* address, const uint32_t* value, const bool* private_word, uint32_t mask,
                         void* channel, volatile unsigned* counter, volatile int32_t* fired, void** handle) {
    if (!count || count > 128 || !mask) return -22;
    struct futex_async* nodes = kalloc(count * sizeof(*nodes)); if (!nodes) return -12;
    for (;;) {
        unsigned i; uint32_t word;
        for (i = 0; i < count; i++) {   /* (memory_futex_key faults the words in) */
            int error = task_exiting() ? -4 : memory_futex_key(address[i], private_word[i], &nodes[i].key);
            if (error) { kfree(nodes, count * sizeof(*nodes)); return error; }
            nodes[i].next = NULL; nodes[i].mask = mask; nodes[i].index = i; nodes[i].fired = fired; nodes[i].channel = channel; nodes[i].counter = counter;
        }
        sched_lock();
        for (i = 0; i < count && !user_read32(address[i], &word); i++) if (word != value[i]) { sched_unlock(); kfree(nodes, count * sizeof(*nodes)); return -11; }
        if (i == count) break;
        sched_unlock();   /* its page is gone again: fetched once more, never under the scheduler lock (as task_futex) */
    }
    *fired = -1;
    for (unsigned i = 0; i < count; i++) { if (futex_async_tail) futex_async_tail->next = &nodes[i]; else futex_async_head = &nodes[i]; futex_async_tail = &nodes[i]; }
    sched_unlock();
    *handle = nodes; return 0;
}
void task_futex_async_disarm(void* handle, unsigned count) {
    struct futex_async* nodes = handle;
    sched_lock();
    struct futex_async** link = &futex_async_head; futex_async_tail = NULL;
    while (*link) {
        if (*link >= nodes && *link < nodes + count) *link = (*link)->next;
        else { futex_async_tail = *link; link = &(*link)->next; }
    }
    sched_unlock();
    kfree(nodes, count * sizeof(*nodes));
}
/* futex_waitv waiters (kabi3): one node per watched word, all for one task; sched_lock. */
struct futex_vwait { struct futex_vwait* next; struct futex_key key; struct task* task; uint32_t index; uint32_t value; uint64_t address; int32_t* woken; };
static struct futex_vwait* futex_vwaits;
static int futex_wake_key(const struct futex_key* key, int count, uint32_t mask) { /* sched_lock held */
    int woke = 0;
    for (struct futex_async* a = futex_async_head; a && woke < count; a = a->next)   /* abi3b: io_uring waits */
        if (*a->fired < 0 && (a->mask & mask) && a->key.kind == key->kind && a->key.domain == key->domain && a->key.word == key->word) {
            *a->fired = (int32_t)a->index; __atomic_fetch_add(a->counter, 1, __ATOMIC_RELEASE); wake_channel_locked(a->channel); woke++;
        }
    for (struct futex_vwait* v = futex_vwaits; v && woke < count; v = v->next)   /* (FUTEX_BITSET_MATCH_ANY) */
        if (*v->woken < 0 && v->key.kind == key->kind && v->key.domain == key->domain && v->key.word == key->word) {
            *v->woken = (int32_t)v->index; if (v->task->state == WAITING) task_ready(v->task); woke++;
        }
    for (struct task *t = futex_buckets[futex_hash(key)], *next; t && woke < count; t = next) {
        next = t->fx_next;
        if (t->state == WAITING && t->futex_waiting && (t->futex_mask & mask) && t->futex.kind == key->kind &&
            t->futex.domain == key->domain && t->futex.word == key->word) {
            t->futex_waiting = false; task_ready(t); woke++;
        }
    }
    return woke;
}
static int futex_wake(uint64_t address, bool private, int count, uint32_t mask) {
    if (count < 0 || !mask) return -22;
    struct futex_key key; int error = memory_futex_key(address, private, &key); if (error) return error;
    sched_lock(); int woke = futex_wake_key(&key, count, mask); sched_unlock();
    return woke;
}
/* FUTEX_REQUEUE (3) / FUTEX_CMP_REQUEUE (4): wake up to rdx waiters of rdi, move up to r10 more to the futex at r8.
 * CMP_REQUEUE first checks *rdi == r9 (else EAGAIN). Returns woken + moved, as Linux does. A moved waiter keeps its
 * channel (&t->futex), so only its futex key and bucket change. */
static int futex_requeue(struct registers* r, unsigned operation, bool private) {
    int32_t wake = (int32_t)r->rdx, requeue = (int32_t)r->r10;
    if (wake < 0 || requeue < 0) return -22;
    struct futex_key from, to;
    for (;;) {
        int error = memory_futex_key(r->r8, private, &to); if (error) return error;
        error = memory_futex_key(r->rdi, private, &from); if (error) return error;
        uint32_t value;
        sched_lock(); if (operation != 4) break;
        if (!user_read32(r->rdi, &value)) { if (value == (uint32_t)r->r9) break; sched_unlock(); return -11; }
        sched_unlock();   /* its page is gone again: bring it in, which must not happen under the scheduler lock */
    }
    int woke = 0, moved = 0;
    for (struct task *t = futex_buckets[futex_hash(&from)], *next; t && (woke < wake || moved < requeue); t = next) {
        next = t->fx_next;
        if (!(t->state == WAITING && t->futex_waiting && t->futex.kind == from.kind &&
              t->futex.domain == from.domain && t->futex.word == from.word)) continue;
        if (woke < wake) { t->futex_waiting = false; task_ready(t); woke++; continue; }
        futex_unlink(t); t->futex = to; futex_link(t); moved++;
    }
    sched_unlock();
    return woke + moved;
}
/* Private FUTEX_WAIT/WAKE(_BITSET) without the big lock. Returns FUTEX_SLOW for the locked path:
 * shared futexes, timeouts, a word not mapped yet, a possibly pending signal, odd arguments. */
static int64_t futex_wait_until(struct registers* r, struct futex_key key, uint32_t mask, uint64_t deadline, uint64_t now);
static int64_t task_futex_fast(struct registers* r) {
    unsigned operation = (unsigned)r->rsi & 127;
    struct task* t = current;
    if (!t || !(r->rsi & 128) || (r->rsi & ~511ULL) || (r->rdi & 3) || !user_range(r->rdi, 4)) return FUTEX_SLOW;
    if ((r->rsi & 256) && operation != 9) return FUTEX_SLOW;   /* FUTEX_CLOCK_REALTIME: WAIT_BITSET only (the locked path: ENOSYS) */
    uint32_t mask = operation == 9 || operation == 10 ? (uint32_t)r->r9 : 0xFFFFFFFFU;
    if (!mask) return FUTEX_SLOW;
    struct futex_key key = {(uint64_t)t->space, r->rdi, 0}; /* = memory_futex_key() for a private futex */
    if (operation == 1 || operation == 10) {
        if ((int32_t)r->rdx < 0) return FUTEX_SLOW;
        sched_lock(); int woke = futex_wake_key(&key, (int32_t)r->rdx, mask); sched_unlock();
        return woke;
    }
    if ((operation != 0 && operation != 9) || task_exiting() || signals_maybe_pending(t->signals) || (r->r10 && !lock3b_on(LOCK3B_FUTEXTO))) return FUTEX_SLOW;
    uint64_t deadline = 0, now = native_clock_ns();
    if (r->r10) {   /* lock3b: timed waits too (as task_futex: WAIT relative, WAIT_BITSET absolute on MONOTONIC or REALTIME) */
        if (t->restart_armed) return FUTEX_SLOW;   /* it runs again after a stop and keeps its deadline (task_restart_deadline) */
        int64_t timeout[2];
        if (!user_range(r->r10, 16) || copy_from_user(timeout, (const void*)r->r10, 16)) return FUTEX_SLOW;   /* EFAULT: locked path */
        if (timeout[0] < 0 || timeout[1] < 0 || timeout[1] >= 1000000000) return FUTEX_SLOW;                 /* EINVAL: locked path */
        uint64_t seconds = (uint64_t)timeout[0], ns = (uint64_t)timeout[1];
        uint64_t value = seconds > (~0ULL - ns) / 1000000000 ? ~0ULL : seconds * 1000000000 + ns;
        if (operation == 9) { uint64_t clock = r->rsi & 256 ? native_realtime_ns() : now; value = value > clock ? value - clock : 0; }
        deadline = value > ~0ULL - now ? ~0ULL : now + value;
    }
    uint32_t value;
    sched_lock();
    if (user_read32(r->rdi, &value)) { sched_unlock(); return FUTEX_SLOW; } /* fault it in under the big lock */
    if (value != (uint32_t)r->rdx) { sched_unlock(); return -11; }
    if (r->r10 && deadline <= now) { sched_unlock(); return -110; }   /* Linux: EAGAIN before ETIMEDOUT */
    t->futex = key; t->futex_mask = mask; t->futex_waiting = true; futex_link(t);
    t->deadline = deadline; t->timed_out = false; timed_link(t);
    t->channel = &t->futex; t->state = WAITING; rq_remove(t); wait_link(t);
    if (task_exiting() || signals_maybe_pending(t->signals) || (t->pt && ptrace_trap_wanted(t))) { /* raced with a signal, an exit or a tracer's INTERRUPT */
        wait_unlink(t); futex_unlink(t); timed_unlink(t); t->channel = NULL; t->futex_waiting = false; t->deadline = 0;
        t->state = RUNNABLE; rq_add(t); sched_unlock(); return FUTEX_SLOW;
    }
    sched_unlock();
    task_yield();
    sched_lock();
    wait_unlink(t); futex_unlink(t); timed_unlink(t); t->channel = NULL;
    bool woken = !t->futex_waiting, expired = t->futex_waiting && t->timed_out; t->futex_waiting = false; t->deadline = 0;
    sched_unlock();
    if (woken) return 0;
    if (expired) return -110;
    kernel_lock_acquire(); /* woken by a signal or exit: decide exactly as the locked path does */
    bool interrupted = task_exiting() || signals_interrupt_pending(); if (interrupted && r->r10) task_restart_note(deadline);
    /* lock3b: a timed wait goes on under the lock with its deadline (re-running the call would restart a relative timeout) */
    int64_t timed = interrupted || !r->r10 ? 0 : !accessible(r->rdi, 4, false) ? -14 : futex_wait_until(r, key, mask, deadline, native_clock_ns());   /* (page present, as memory_futex_key) */
    kernel_lock_release();
    /* kabi3: a wake-up that was neither FUTEX_WAKE nor an interrupting signal (wake_process also wakes for blocked and
     * ignored signals) waits again, as Linux futex_wait retries: the locked path re-checks the word (LTP checkpoints) */
    return interrupted ? -4 : r->r10 ? timed : FUTEX_SLOW;
}
int64_t task_futex(struct registers* r) {
    unsigned operation = (unsigned)r->rsi & 127;
    bool private = (r->rsi & 128) != 0;
    if (r->rsi & ~511ULL) return -22;
    if ((r->rsi & 256) && operation != 9) return -38;
    uint32_t mask = operation == 9 || operation == 10 ? (uint32_t)r->r9 : 0xFFFFFFFFU;
    if (!mask) return -22;
    if (operation == 1 || operation == 10) return futex_wake(r->rdi, private, (int32_t)r->rdx, mask);
    if (operation == 3 || operation == 4) return futex_requeue(r, operation, private);
    if (operation != 0 && operation != 9) return -38;
    if (!current) return -38;
    struct futex_key key; int error = memory_futex_key(r->rdi, private, &key); if (error) return error;
    uint64_t deadline = 0, now = native_clock_ns();
    if (r->r10) {
        if (!accessible(r->r10, 16, false)) return -14;
        int64_t timeout[2]; copy_from_user(timeout, (const void*)r->r10, 16);
        if (timeout[0] < 0 || timeout[1] < 0 || timeout[1] >= 1000000000) return -22;
        uint64_t seconds = timeout[0], ns = timeout[1];
        uint64_t value = seconds > (~0ULL - ns) / 1000000000 ? ~0ULL : seconds * 1000000000 + ns;
        if (operation == 9) {
            uint64_t clock = r->rsi & 256 ? native_realtime_ns() : now;
            value = value > clock ? value - clock : 0;
        }
        deadline = value > ~0ULL - now ? ~0ULL : now + value;
        task_restart_deadline(&deadline);
    }
    return futex_wait_until(r, key, mask, deadline, now);
}
/* lock3b: the locked wait of task_futex (key, mask and deadline decided), also the continuation of a timed fast-path wait
 * after a wake-up that was neither FUTEX_WAKE nor the timeout (the deadline is kept; big lock held). */
static int64_t futex_wait_until(struct registers* r, struct futex_key key, uint32_t mask, uint64_t deadline, uint64_t now) {
  for (;;) {   /* kabi3: spurious wake-ups wait again (Linux futex_wait retry), the deadline kept */
    if (task_exiting() || signals_interrupt_pending()) { if (r->r10) task_restart_note(deadline); return -4; }
    /* The word check and the queueing are one step under sched_lock: lockless wakers cannot slip in.
     * (memory_futex_key made the page present, and the big lock keeps it mapped.) */
    sched_lock(); uint32_t word;
    if (user_read32(r->rdi, &word)) {   /* gone after all (the timeout was read, a wait ended): fetched again, never under that lock */
        sched_unlock(); int gone = memory_futex_key(r->rdi, (r->rsi & 128) != 0, &key); if (gone) return gone;
        continue;
    }
    if (word != (uint32_t)r->rdx) { sched_unlock(); return -11; }
    if (r->r10 && deadline <= now) { sched_unlock(); return -110; }   /* Linux: EAGAIN before ETIMEDOUT */
    current->futex = key; current->futex_mask = mask; current->futex_waiting = true; futex_link(current);
    current->deadline = deadline; current->timed_out = false; timed_link(current);
    current->channel = &current->futex; current->state = WAITING; rq_remove(current); wait_link(current);
    sched_unlock();
    task_yield();
    sched_lock();
    wait_unlink(current); current->channel = NULL;
    int result = !current->futex_waiting ? 0 : current->timed_out ? -110 : 1;
    futex_unlink(current); timed_unlink(current);
    current->futex_waiting = false; current->deadline = 0;
    sched_unlock();
    if (result == 1 && (task_exiting() || signals_interrupt_pending())) { result = -4; if (r->r10) task_restart_note(deadline); }
    if (result != 1) return result;
    now = native_clock_ns();
  }
}
/* futex_waitv(waiters, nr, flags, timeout, clockid) (449): sleep until one of up to 128 32-bit futexes is woken;
 * returns its index. Values are checked and the waiter queued under one sched_lock, as FUTEX_WAIT does. */
int64_t task_futex_waitv(struct registers* r) {
    uint64_t address = r->rdi; uint32_t count = (uint32_t)r->rsi, flags = (uint32_t)r->rdx; int32_t clockid = (int32_t)r->r8;
    if (flags || !count || count > 128 || !address) return -22;
    if (!current) return -38;
    uint64_t deadline = 0;
    if (r->r10) {   /* absolute, on CLOCK_MONOTONIC or CLOCK_REALTIME */
        if (clockid != 0 && clockid != 1) return -22;
        int64_t ts[2]; if (!accessible(r->r10, 16, false) || copy_from_user(ts, (const void*)r->r10, 16)) return -14;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -22;
        uint64_t value = (uint64_t)ts[0] > ~0ULL / 1000000000 - 1 ? ~0ULL : (uint64_t)ts[0] * 1000000000 + (uint64_t)ts[1];
        uint64_t now = native_clock_ns(), clock = clockid == 0 ? native_realtime_ns() : now;
        uint64_t left = value > clock ? value - clock : 0; deadline = left > ~0ULL - now ? ~0ULL : now + left;
    }
    struct futex_vwait* nodes = kalloc((uint64_t)count * sizeof(*nodes)); if (!nodes) return -12;
    int64_t result = 0;
    for (uint32_t i = 0; i < count && !result; i++) {
        struct { uint64_t val, uaddr; uint32_t flags, reserved; } w;
        if (!accessible(address + i * 24ULL, 24, false) || copy_from_user(&w, (const void*)(address + i * 24ULL), 24)) { result = -14; break; }
        if ((w.flags & ~(3u | 128u)) || (w.flags & 3) != 2 || w.reserved || (w.val >> 32) || (w.uaddr & 3)) { result = -22; break; }   /* FUTEX2_SIZE_U32 [| FUTEX2_PRIVATE] */
        int error = memory_futex_key(w.uaddr, (w.flags & 128) != 0, &nodes[i].key); if (error) { result = error; break; }
        nodes[i].task = current; nodes[i].index = i; nodes[i].value = (uint32_t)w.val; nodes[i].address = w.uaddr;
    }
    while (!result) {
        if (task_exiting() || signals_interrupt_pending()) { result = -4; break; }
        int32_t woken = -1;
        uint32_t i, word;
        sched_lock();
        for (i = 0; i < count && !user_read32(nodes[i].address, &word); i++) if (word != nodes[i].value) { result = -11; break; }
        if (result) { sched_unlock(); break; }
        if (i < count) { sched_unlock(); result = memory_futex_key(nodes[i].address, !nodes[i].key.kind, &nodes[i].key); continue; }   /* not present: as in task_futex */
        if (deadline && native_clock_ns() >= deadline) { sched_unlock(); result = -110; break; }
        for (uint32_t i = 0; i < count; i++) { nodes[i].woken = &woken; nodes[i].next = futex_vwaits; futex_vwaits = &nodes[i]; }
        current->deadline = deadline; current->timed_out = false; timed_link(current);
        current->channel = &current->futex; current->state = WAITING; rq_remove(current); wait_link(current);
        sched_unlock();
        task_yield();
        sched_lock();
        wait_unlink(current); current->channel = NULL;
        for (struct futex_vwait** link = &futex_vwaits; *link;) { if ((*link)->task == current && (*link)->woken == &woken) *link = (*link)->next; else link = &(*link)->next; }
        bool timed_out = current->timed_out; timed_unlink(current); current->deadline = 0;
        sched_unlock();
        if (woken >= 0) { result = woken; break; }
        if (timed_out) { result = -110; break; }
        if (task_exiting() || signals_interrupt_pending()) { result = -4; break; }
    }   /* (a wake-up for something else: check the words again) */
    kfree(nodes, (uint64_t)count * sizeof(*nodes));
    return result;
}
int64_t task_session(uint64_t call, int64_t pid, int64_t group) {
    if (!current) return -3;
    struct process* caller = current->process;
    if (call == 111) return task_visible_pid(caller->group);
    if (call == 112) {
        for (struct process* p = processes; p; p = p->next) if (p->group == caller->pid) return -1;
        pid_retain(caller->identity); pid_retain(caller->identity);
        pid_release(caller->group_id); pid_release(caller->session_id);
        caller->group_id = caller->session_id = caller->identity; uint32_t left = caller->session;
        caller->group = caller->session = caller->pid; caller->terminal = NULL; keyring_session_left(left);
        return task_visible_pid(caller->pid);
    }
    struct process* target = !pid ? caller : pid > 0 && pid <= 0x7FFFFFFF ? find_process(task_internal_pid((uint32_t)pid)) : NULL;
    if (!target && pid > 0 && pid <= 0x7FFFFFFF && (call == 121 || call == 124)) {
        struct task* t = find(task_internal_pid((uint32_t)pid)); if (t && t->state != ZOMBIE) target = t->process; /* a zombie's process may be reaped */
    }
    if (call == 121 || call == 124) return !target ? -3 : (int64_t)task_visible_pid(call == 121 ? target->group : target->session);
    if (pid < 0 || group < 0 || group > 0x7FFFFFFF) return -22;
    if (!target || (target != caller && target->parent != caller->pid)) return -3;
    if (target != caller && target->executed) return -13;
    if (target->session != caller->session || target->session == target->pid) return -1;
    if (!group) group = target->pid;
    else { group = task_internal_pid(group); if (!group) return -1; }
    if (group != target->pid) {
        bool exists = false;
        for (struct process* p = processes; p; p = p->next) if (p->group == (uint64_t)group && p->session == caller->session) exists = true;
        if (!exists) return -1;
    }
    struct pid_identity* identity = pid_lookup(group, pid_namespace_root());
    if (!identity) panic("process group without an identity");
    pid_retain(identity); pid_release(target->group_id); target->group_id = identity;
    target->group = group; return 0;
}
/* /proc/PID/task/TID/kstack: a snapshot of where the task is in the kernel (racy by nature: it may run meanwhile). */
bool task_trace(uint32_t tid, struct task_trace* trace) {
    extern uint8_t __text_start[], __text_end[];
    struct task* t = find(tid);
    if (!t || t->state == ZOMBIE) return false;
    memset(trace, 0, sizeof(*trace));
    sched_lock();
    trace->state = t->state == RUNNABLE ? 'R' : t->state == WAITING ? 'W' : '?';
    trace->on_cpu = t->on_cpu; trace->cpu = t->cpu; trace->io_free = t->io_free; trace->uninterruptible = t->uninterruptible;
    trace->stopped = t->process->stopped; trace->futex_waiting = t->futex_waiting; trace->traced_stop = t->traced_stop;
    trace->channel = (uint64_t)(uintptr_t)t->channel; trace->deadline = t->deadline; trace->timed = t->tw_linked;
    trace->futex_word = t->futex.word; trace->now = native_clock_ns();
    trace->switched_ns = t->state == RUNNABLE ? trace->now - t->runnable_since : 0;
    uint64_t top = t->allocation + STACK_BYTES, rsp = t->kernel_rsp;
    if (t->allocation) {
        const struct registers* user = (const struct registers*)(top - sizeof(struct registers));
        trace->user_rax = user->rax; trace->user_rdi = user->rdi; trace->user_rsi = user->rsi; trace->user_rdx = user->rdx;
        trace->user_rip = user->rip; trace->user_vector = user->vector;
    }
    if (!t->on_cpu && t != current && t->allocation && rsp >= t->allocation && rsp < top)
        for (const uint64_t* word = (const uint64_t*)rsp; (uint64_t)(uintptr_t)word < top - sizeof(struct registers) && trace->count < TASK_TRACE_FRAMES; word++)
            if (*word >= (uint64_t)(uintptr_t)__text_start && *word < (uint64_t)(uintptr_t)__text_end) trace->frames[trace->count++] = *word;
    sched_unlock();
    return true;
}
/* /proc/<pid>[/task/<tid>] process information (procext.c); `thread` selects per-thread values. */
/* kabi3: an exited, not yet reaped process (its threads are gone, the parent has not waited): /proc/PID keeps
 * stat/status/statm/cmdline/comm with state Z (Linux; LTP TST_PROCESS_STATE_WAIT(pid, 'Z'): getrusage03, semctl01). */
bool task_zombie_process(uint32_t pid) {
    struct process* p = find_process(pid); if (!p || p->threads || !p->parent) return false;
    struct task* t = find(pid); return !t || t->state == ZOMBIE;
}
bool task_zombie_info(uint32_t pid, struct task_info* info) {   /* (procext.c only: everything else sees ESRCH for a zombie) */
    if (!task_zombie_process(pid)) return false;
    struct process* p = find_process(pid);
    memset(info, 0, sizeof(*info));
    info->pid = info->tid = p->pid; info->ppid = p->parent; info->group = p->group; info->session = p->session;
    info->state = 'Z'; memcpy(info->name, p->exit_comm, 16); info->oom_score_adj = p->oom_score_adj;
    for (unsigned k = 0; k < 4; k++) { info->uid[k] = credentials_visible_id(p->uid, false); info->gid[k] = credentials_visible_id(p->exit_gid, true); }
    info->cpu_ns = p->cpu_ns; info->faults = p->faults; info->child_faults = p->child_faults; info->child_cpu_ns = p->child_cpu_ns;
    info->voluntary = p->voluntary; info->involuntary = p->involuntary; info->processor = p->exit_cpu; return true;
}
bool task_info(uint32_t tid, bool thread, struct task_info* info) {
    struct task* t = find(tid);
    if (!t || t->state == ZOMBIE) return false;
    struct process* p = t->process; struct task* leader = find(p->pid);
    struct task* subject = thread || !leader || leader->state == ZOMBIE ? t : leader;
    memset(info, 0, sizeof(*info));
    info->pid = p->pid; info->tid = t->pid; info->ppid = p->parent; info->group = p->group; info->session = p->session;
    info->threads = p->threads; info->space = t->space; info->terminal = p->terminal; info->oom_score_adj = p->oom_score_adj;
    info->state = subject->traced_stop ? 't' : p->stopped ? 'T' : subject->state == RUNNABLE ? 'R' : subject->uninterruptible ? 'D' : 'S';   /* app3b: 't' tracing stop (Linux) */
    info->tracer = subject->tracer ? subject->tracer->process->pid : 0;   /* app3b: TracerPid */
    if (subject->comm[0]) memcpy(info->name, subject->comm, 15);
    else { const char* base = kstr_text(subject->executable); for (const char* c = base; *c; c++) if (*c == '/') base = c + 1; strncpy(info->name, base, 15); }
    for (unsigned k = 0; k < 4; k++) {
        info->uid[k] = credentials_visible_id(credentials_kernel_id(t->credentials, false, k), false);
        info->gid[k] = credentials_visible_id(credentials_kernel_id(t->credentials, true, k), true);
    }
    uint64_t running = subject->on_cpu && subject->run_started ? native_clock_ns() - subject->run_started : 0;
    info->cpu_ns = (thread ? t->cpu_ns : p->cpu_ns) + running; info->start_ns = (leader ? leader : t)->started;
    info->faults = thread ? t->faults : p->faults; info->child_faults = p->child_faults; info->child_cpu_ns = p->child_cpu_ns;
    info->voluntary = thread ? t->voluntary : p->voluntary; info->involuntary = thread ? t->involuntary : p->involuntary;
    info->nice = t->nice; info->processor = t->cpu; return true;
}
void task_cpu_usage(uint64_t busy[MAX_CPUS], unsigned* running, unsigned* total) {
    for (unsigned c = 0; c < MAX_CPUS; c++) busy[c] = cpu_busy_ns[c];
    *running = *total = 0;
    for (struct task* t = tasks; t; t = t->next) if (t->state != ZOMBIE) { (*total)++; if (t->state == RUNNABLE) (*running)++; }
    for (unsigned c = 0; c < MAX_CPUS; c++) {
        struct task* t = cpus[c].task;
        if (t && t->run_started) busy[c] += native_clock_ns() - t->run_started;
    }
}
int task_set_oom_score(uint32_t tid, int value) {
    struct task* t = find(tid); if (!t || t->state == ZOMBIE) return -3;
    if (value < -1000 || value > 1000) return -22;
    if (value < t->process->oom_score_adj && !credentials_capable(credentials_current(), NULL, 24)) return -13;
    t->process->oom_score_adj = (int16_t)value; return 0;
}
/* The OOM killer (reclaim.c): the whole thread group exits as if killed by SIGKILL (status 9). */
int task_oom_kill(uint32_t pid) {
    struct process* p = find_process(pid); if (!p || !p->threads) return -3;
    if (!p->exiting) { p->exiting = true; p->status = 9; }
    wake_process(p); return 0;
}
bool task_process_alive(uint32_t pid) { struct process* p = find_process(pid); return p && p->threads; }
/* An OOM victim's memory is back only once its tasks were reaped: a zombie keeps its address space until then (and
 * its process record may already be gone, so zombies are matched by the space, never through t->process). */
bool task_space_held(struct address_space* space) {
    for (struct task* t = tasks; t; t = t->next) if (space && t->space == space) return true;
    return false;
}
void task_set_io_free(bool io_free) { if (current) current->io_free = io_free; }
bool task_io_free(void) { return current && current->io_free; }
/* A system call's handler is running (native_dispatch), and it waits for a user page (page_resolve_held): blockio.c. */
bool task_in_call(void) { return current && current->in_call; }
bool task_set_in_call(bool on) { bool was = task_in_call(); if (current) current->in_call = on; return was; }
bool task_in_user_access(void) { return current && current->user_access; }
bool task_set_user_access(bool on) { bool was = task_in_user_access(); if (current) current->user_access = on; return was; }
uint64_t task_starved(void) { return current ? current->starved : 0; }
struct call_files* task_call_files(void) { return current ? &current->call_files : NULL; }
struct open_file** task_fixed_files(void) { return current ? current->fixed_files : NULL; }
void task_set_starved(uint64_t page) { if (current) current->starved = page; }
/* pid 1 is the desktop: one thread for every program, and no signal ends it. A daemon that never answers would stop the whole
 * system through any file of its mount that a program hands to Aurora (the memory of a picture, a descriptor that is only
 * closed again): pid 1 always has a limit. */
#define INIT_PATIENCE 2000000000ULL
uint64_t task_daemon_patience(void) { return !current ? 0 : current->daemon_patience ? current->daemon_patience : current->process->pid == 1 ? INIT_PATIENCE : 0; }
uint64_t task_set_daemon_patience(uint64_t ns) { uint64_t was = task_daemon_patience(); if (current) current->daemon_patience = ns; return was; }
uint64_t task_set_daemon_until(uint64_t time) { uint64_t was = current ? current->daemon_until : 0; if (current) current->daemon_until = time; return was; }
bool task_daemon_over(void) { return current && current->daemon_until && native_clock_ns() >= current->daemon_until; }
uint64_t task_yields(void) { return current ? current->voluntary + current->involuntary : 0; } /* changes when the task slept */
/* Kernel threads (reclaim.c kswapd): scheduled like tasks but never in `tasks` (no PID, signals, reaping or /proc).
 * They start without the big lock and take it around their work (task_kernel_sleep waits without it). */
static struct process kernel_threads;
static void kernel_thread_start(void) {
    ((void (*)(void))current->initial.rip)();
    panic("kernel thread returned");
}
/* Sleep that signals do not end (Linux TASK_UNINTERRUPTIBLE): disk waits, the block I/O barrier. It also comes inside a timed wait
 * that is just ending (resumed()): that one gets its own deadline and outcome back, or a poll that was woken would report a timeout. */
void task_sleep_uninterruptible(void* channel, uint64_t deadline) {
    if (!current) return;
    sched_lock();
    uint64_t outer = current->deadline; bool expired = current->timed_out;
    current->deadline = deadline; current->timed_out = false; timed_link(current);
    current->channel = channel; current->state = WAITING; rq_remove(current); wait_link(current); current->uninterruptible = true;
    sched_unlock();
    task_yield();
    sched_lock(); wait_unlink(current); timed_unlink(current); current->channel = NULL; current->uninterruptible = false;
    current->deadline = outer; current->timed_out = expired; timed_link(current); sched_unlock();
}
/* pending (or NULL) is checked under sched_lock, which task_wake_channel takes after the waker set it: a wake-up between
 * the thread's own check and this sleep is never lost (perf3: kswapd and flush-0 sleep without a timeout). */
void task_kernel_sleep_unless(void* channel, uint64_t deadline, volatile int* pending) {
    if (!current || current->process != &kernel_threads || kernel_lock_held()) panic("kernel thread sleep");
    sched_lock();
    if (pending && __atomic_load_n(pending, __ATOMIC_SEQ_CST)) { sched_unlock(); return; }
    current->deadline = deadline; current->timed_out = false; timed_link(current);
    current->channel = channel; current->state = WAITING; rq_remove(current); wait_link(current);
    sched_unlock();
    task_yield();
    sched_lock(); wait_unlink(current); timed_unlink(current); current->channel = NULL; current->deadline = 0; sched_unlock();
}
void task_kernel_sleep(void* channel, uint64_t deadline) { task_kernel_sleep_unless(channel, deadline, NULL); }
bool task_kernel_thread(void (*entry)(void), const char* name) {
    struct task* t = allocate(); if (!t) return false;
    ((uint64_t*)t->kernel_rsp)[6] = (uint64_t)kernel_thread_start;
    t->process = &kernel_threads; t->initial.rip = (uint64_t)entry; strncpy(t->comm, name, 15); t->prof_bucket = 515;   /* perfprof: kernel thread */
    reset_user_fpu(); fpu_save(t->fpu);
    sched_lock(); t->state = RUNNABLE; t->runnable_since = native_clock_ns(); rq_add(t); smp_wake_idle(); sched_unlock();
    return true;
}
/* watchdog.c (stab3): tasks in uninterruptible sleep for the hung-task detector, and a task's pid/name. Big lock held. */
unsigned task_hung_view(struct hung_view* out, unsigned capacity) {
    unsigned n = 0;
    sched_lock();
    for (struct task* t = tasks; t && n < capacity; t = t->next) {
        if (t->state != WAITING || !t->uninterruptible || !t->allocation) continue;
        out[n] = (struct hung_view){t, t->voluntary + t->involuntary, t->kernel_rsp, t->allocation + STACK_BYTES, t->pid, {0}};
        memcpy(out[n].comm, t->comm, 15); n++;
    }
    sched_unlock();
    return n;
}
void task_describe(const struct task* t, uint32_t* pid, char* comm) { *pid = t ? t->pid : 0; memcpy(comm, t ? t->comm : "-", t ? 15 : 2); comm[15] = 0; }
/* SysRq-t for hangs (watchdog.c): every task and process record. Big lock held; the text is built under sched_lock
 * and printed after it (the console locks are leaves too). True when the root namespace's init is gone but tasks or
 * process records remain (the boot CPU waits for them forever). */
bool task_dump_all(char* out, unsigned capacity) {
    unsigned n = 0; bool init = false;
    if (!out) {   /* only the question: is init gone while tasks remain (cheap, no text) */
        for (struct process* p = processes; p; p = p->next) if (p->pid == 1) return false;
        return tasks || processes;
    }
    #define DUMP(s) do { const char* s_ = (s); while (*s_ && n + 1 < capacity) out[n++] = *s_++; } while (0)
    #define DUMPN(v) do { char b_[24]; number64((uint64_t)(v), b_); DUMP(b_); } while (0)
    sched_lock();
    for (struct task* t = tasks; t; t = t->next) {
        char state = t->state == ZOMBIE ? 'Z' : t->state == RUNNABLE ? 'R' : t->traced_stop ? 't' : t->process->stopped ? 'T' : t->uninterruptible ? 'D' : 'S';
        DUMP("[64] TASK pid="); DUMPN(t->pid); DUMP(" tgid="); DUMPN(t->process->pid); DUMP(" ppid="); DUMPN(t->process->parent);
        DUMP(" comm="); char comm[16]; memcpy(comm, t->comm, 15); comm[15] = 0; DUMP(comm[0] ? comm : "-");
        char st[2] = {state, 0}; DUMP(" state="); DUMP(st); DUMP(t->on_cpu ? " on_cpu" : ""); DUMP(t->process->exiting ? " exiting" : "");
        if (t->tracer) { DUMP(" tracer="); DUMPN(t->tracer->pid); }
        if (t->traced_exit) DUMP(" traced_exit");
        if (t->state == WAITING && t->channel) { char sym[64]; ksym_format((uint64_t)t->channel, sym, sizeof(sym)); DUMP(" wchan="); DUMP(sym); }
        DUMP("\n");
    }
    for (struct process* p = processes; p; p = p->next) {
        if (p->pid == 1) init = true;
        DUMP("[64] PROCESS pid="); DUMPN(p->pid); DUMP(" ppid="); DUMPN(p->parent); DUMP(" threads="); DUMPN(p->threads);
        DUMP(p->exiting ? " exiting" : ""); DUMP(p->stopped ? " stopped" : ""); DUMP(" status="); DUMPN((uint32_t)p->status); DUMP("\n");
    }
    bool orphaned = !init && (tasks || processes);
    sched_unlock();
    out[n] = 0;
    #undef DUMP
    #undef DUMPN
    return orphaned;
}
/* ---- kabi3: io_uring workers, exec's de_thread, rseq state ---- */
/* An io-wq / SQPOLL worker (iouring.c): a thread of the caller's process (its memory, files, filesystem, handlers;
 * a copy of its credentials) that runs entry(argument) in the kernel and never enters ring 3; it ends when entry
 * returns. All signals are blocked; exec and unshare's single-thread rules do not count it (Linux PF_IO_WORKER).
 * `limited`: RLIMIT_NPROC can refuse it, as Linux's create_io_thread. */
static void io_worker_start(void) {
    kernel_lock_acquire();
    ((void (*)(void*))current->initial.rip)((void*)current->initial.rdi);
    user_termination_signal = 0; user_result = 0; terminate();
}
int task_io_worker(void (*entry)(void*), void* argument, const char* name, bool limited) {
    if (!current || task_exiting()) return -4;
    if (limited && nproc_exceeded()) return -11;
    struct cgroup* cg; int error = cgroup_fork_prepare(current->cgroup, NULL, true, &cg); if (error) return error;   /* a thread like the others: pids.max, and the group's limits hold for its work */
    struct task* child = allocate(); if (!child) { cgroup_fork_cancel(cg); return -12; }
    child->cgroup = cg; child->cgns = current->cgns ? cgroup_ns_get(current->cgns) : NULL; child->uts = current->uts ? uts_ns_get(current->uts) : NULL;
    ((uint64_t*)child->kernel_rsp)[6] = (uint64_t)io_worker_start;
    error = -12;
    child->credentials = credentials_clone(current->credentials, false, &error); if (!child->credentials) goto failed;
    child->children_namespace = current->children_namespace; pid_namespace_retain(child->children_namespace);
    child->identity = pid_allocate(child->children_namespace); if (!child->identity) { error = -11; goto failed; }
    child->pid = child->identity->numbers[0]; child->process = current->process;
    child->net_slot = current->net_slot; nsobj_retain(NSOBJ_NET, child->net_slot);   /* its sockets are the submitter's namespace's */
    child->space = current->space; space_retain(child->space);
    error = -12;
    child->descriptors = fd_table_clone(current->descriptors, true); if (!child->descriptors) goto failed;
    child->filesystem = filesystem_clone(current->filesystem, true); if (!child->filesystem) goto failed;
    child->signals = signals_create(current->signals, true); if (!child->signals) goto failed;
    if (!signals_share_pending(child->signals, current->signals)) goto failed;
    signals_block_all(child->signals);
    child->initial = (struct registers){.rip = (uint64_t)entry, .rdi = (uint64_t)argument, .cs = USER_CS, .ss = USER_DS, .flags = 0x202};
    child->fs = read_msr(0xC0000100); child->gs = read_msr(0xC0000101);
    segments_clone(&child->seg, &current->seg, false); fpu_save(child->fpu);
    child->executable = kstr_get(current->executable); child->executable_inode = current->executable_inode;
    strncpy(child->comm, name, 15);
    uint64_t clock = cgroup_sched_on ? cgroup_sched_floor(child->cgroup) : min_vruntime;
    child->nice = current->nice; child->runnable_since = native_clock_ns(); child->vruntime = current->vruntime > clock ? current->vruntime : clock;
    child->io_worker = true; child->process->threads++; child->process->io_workers++;
    cgroup_fork_commit(child->cgroup, false);
    pid_publish(child->identity);
    child->next = tasks; tasks = child; population++;
    sched_lock(); rq_add(child); if (task_cpus(child)) kick(child); else smp_wake_idle(); sched_unlock();   /* (confined: on its own CPUs) */
    return (int)child->pid;
failed:
    release_resources(child); page_free((uint64_t)child); return error;
}
void task_io_worker_zap(uint32_t tid) {
    struct task* t = find(tid); if (!t || t->state == ZOMBIE || !t->io_worker) return;
    t->zapped = true;
    sched_lock(); if (t->state == WAITING && !t->uninterruptible) task_ready(t); sched_unlock();
}
/* exec of a multithreaded process (Linux de_thread): every other thread is told to exit, the caller waits for them. */
static int task_kill_other_threads(void) {
    struct process* p = current->process;
    for (struct task* t = tasks; t; t = t->next) if (t->process == p && t != current && t->state != ZOMBIE) t->zapped = true;
    wake_process(p);
    while (p->threads > 1) {
        if (current->zapped || p->exiting) return -4;
        sched_lock(); current->channel = &p->threads; current->state = WAITING; rq_remove(current); wait_link(current); sched_unlock();
        task_yield();
        sched_lock(); wait_unlink(current); current->channel = NULL; sched_unlock();
        resumed();
    }
    return 0;
}
struct credentials* task_credentials_exchange(struct credentials* credentials) {   /* io_uring personality (iouring.c) */
    struct credentials* old = current->credentials; current->credentials = credentials; credentials_activate(credentials); return old;
}
struct task_rseq* task_rseq_state(void) { return current ? &current->rseq : NULL; }
/* lock3b (nobkl.c): getpid/gettid as the caller's pid namespace numbers them (= task_visible_pid of task_pid/task_tid, without
 * pid_lookup's walk of every identity: a task's identities and namespaces do not change while it runs) and its affinity. */
uint32_t task_nobkl_pid(bool thread) { struct task* t = current; return pid_number(thread ? t->identity : t->process->identity, t->identity->space); }
struct address_space* task_nobkl_space(void) { return current ? current->space : NULL; }   /* lock3b: vm_nobkl.inc (not exec_space: no user call runs during the own exec) */
uint64_t task_nobkl_affinity(void) {
    uint64_t online = cpu_count >= 32 ? 0xFFFFFFFFULL : (1ULL << cpu_count) - 1; uint32_t m = current->cpu_mask;
    if (cgroup_sched_on) { sched_lock(); m = task_cpus(current); sched_unlock(); }   /* its cgroup's cpuset */
    return m ? (m & online) : online;
}
void task_rseq_mark_process(void) {   /* membarrier RSEQ: every thread of the caller's process restarts its critical section */
    for (struct task* t = tasks; t; t = t->next) if (t->process == current->process && t->rseq.area) t->rseq.event = true;
}
/* ---- Job control: stopped thread groups, orphaned process groups, controlling terminals (pty.c) ---- */
static bool group_orphaned(uint32_t group) {
    /* POSIX: orphaned when no member has a live parent in another group of the same session. */
    for (struct process* p = processes; p; p = p->next) {
        if (!p->threads || p->group != group) continue;
        struct process* parent = find_process(p->parent);
        if (parent && parent->threads && parent->group != group && parent->session == p->session) return false;
    }
    return true;
}
static void job_notify_parent(struct process* p, int code, unsigned number) {
    struct process* parent = find_process(p->parent); struct task* recipient = NULL;
    if (!parent || !parent->threads) return;
    for (struct task* t = tasks; t; t = t->next) if (t->process == parent && t->state != ZOMBIE) {
        recipient = t; if (!signals_masked(t->signals, 17)) break;
    }
    if (recipient && !signals_nocldstop(recipient->signals))
        signals_enqueue(recipient->signals, 17, code, pid_number(p->identity, recipient->identity->space), p->uid, (int)number, true);
    wake_process(parent);
}
/* Side effects at generation (Linux prepare_signal): stop and continue signals cancel each other. */
static void job_signal(struct process* p, unsigned number) {
    if (number >= 19 && number <= 22) {
        for (struct task* t = tasks; t; t = t->next) if (t->process == p && t->state != ZOMBIE) signals_discard(t->signals, 1ULL << 17);
    } else if (number == 18) {
        for (struct task* t = tasks; t; t = t->next) if (t->process == p && t->state != ZOMBIE) signals_discard(t->signals, 0xFULL << 18);
        if (p->stopped) { p->stopped = false; p->report = 2; job_notify_parent(p, 6, 18); task_wake_channel(&p->stopped); }
    } else if (number == 9 && p->stopped) { p->stopped = false; p->report = 0; task_wake_channel(&p->stopped); }
    if (number == 9) for (struct task* t = tasks; t; t = t->next) if (t->process == p && t->traced_stop) ptrace_resume(t, 0);
}
/* A dequeued stop signal with the default action stops the whole thread group until SIGCONT/SIGKILL. */
void task_stop(unsigned number) {
    struct process* p = current->process;
    if (number != 19 && group_orphaned(p->group)) return; /* terminal stops of orphaned groups are discarded */
    if (!p->stopped && !p->exiting) {
        ptrace_note("job-control stop of the group", current->pid, number);
        p->stopped = true; p->stop_signal = (uint8_t)number; p->report = 1; job_notify_parent(p, 5, number);
        sched_lock(); /* kick: other threads of the group must notice the stop now */
        for (struct task* t = tasks; t; t = t->next) if (t->process == p && t != current && t->state == RUNNABLE && t->on_cpu) kick(t);
        sched_unlock();
    }
    task_stop_point();
}
/* Every return to user mode passes here: threads of a stopped group wait (ignoring other signals). */
void task_stop_point(void) {
    struct process* p = current ? current->process : NULL;
    while (p && p->stopped && !p->exiting && !ptrace_skips_group_stop(current)) {   /* app3b: a tracer runs a traced thread */
        /* As task_wait_channel, but other signals do not end the stop (SIGCONT/SIGKILL clear it). */
        sched_lock(); current->channel = &p->stopped; current->state = WAITING; rq_remove(current); wait_link(current); sched_unlock();
        task_yield();
        sched_lock(); wait_unlink(current); current->channel = NULL; sched_unlock();
    }
}
struct terminal* task_terminal(void) { return current ? current->process->terminal : NULL; }
void task_set_terminal(struct terminal* terminal) { if (current) current->process->terminal = terminal; }
void task_terminal_forget(struct terminal* terminal, uint32_t session) {
    for (struct process* p = processes; p; p = p->next) if (p->terminal == terminal && (!session || p->session == session)) p->terminal = NULL;
}
bool task_session_leader(void) { return current && current->process->pid == current->process->session; }
uint32_t task_session_id(void) { return current ? current->process->session : 0; }
uint32_t task_group_id(void) { return current ? current->process->group : 0; }
bool task_group_exists(uint32_t group, uint32_t session) {
    for (struct process* p = processes; p; p = p->next) if (p->threads && p->group == group && p->session == session) return true;
    return false;
}
bool task_group_orphaned(uint32_t group) { return group_orphaned(group); }
/* Kernel-generated (SI_KERNEL) signals from the terminal driver. */
static int signal_from_kernel(struct process* p, unsigned number, bool force) {   /* force: an init gets what it does not handle too */
    struct task* recipient = signal_recipient(p, find(p->pid), number);
    if (!recipient) return -3;
    if (!force && init_ignores(p, recipient->signals, number)) return 0;   /* SIGNAL_UNKILLABLE */
    job_signal(p, number);
    int error = signals_enqueue(recipient->signals, number, 0x80, 0, 0, 0, true);
    if (!error) wake_process(p);
    return error;
}
static int signal_kernel(struct process* p, unsigned number) { return signal_from_kernel(p, number, true); }   /* one process: also to end an init (the reboot of a PID namespace, the orderly shutdown) */
int task_signal_group(uint32_t group, unsigned number) {
    int result = -3;
    for (struct process* p = processes; p; p = p->next) if (p->threads && p->group == group) {
        int error = signal_from_kernel(p, number, false); if (!error || result == -3) result = error;
    }
    return result;
}
/* The signal of a description - O_ASYNC, a lease break - for the thread (type 1), process (2) or process group (3) that
 * F_SETOWN named (kernel.c owner_set), as Linux send_sigio. `number` 0: a plain SIGIO; else F_SETSIG's signal, with
 * si_code `reason` (1 POLL_IN, 2 POLL_OUT, 3 POLL_MSG), si_band and si_fd, or SIGIO when it cannot be queued. Any task and
 * the interrupts come here, so the rights of the one who named the target count, not the caller's (sigio_perm): by[1], his
 * effective user, was root, or one of his two IDs is the target's real or saved one. An init gets only what it handles. */
void task_send_sigio(struct pid_identity* owner, unsigned type, const uint32_t by[2], unsigned number, unsigned reason, int fd) {
    static const int64_t bands[3] = {0x41, 0x304, 0x441};
    const uint64_t specific = 1ULL << 4 | 1ULL << 5 | 1ULL << 7 | 1ULL << 8 | 1ULL << 11 | 1ULL << 17 | 1ULL << 31;   /* their si_codes mean something else: SI_SIGIO */
    if (reason < 1 || reason > 3) panic("reason of a descriptor signal");
    struct task* named = NULL;
    for (struct task* t = tasks; t && type != 3 && !named; t = t->next) if (t->identity == owner && t->state != ZOMBIE) named = t;
    if (type == 1 && !named) return;
    for (struct process* p = processes; p; p = p->next) {
        if (!p->threads || (type == 3 ? p->group_id != owner : named ? named->process != p : p->identity != owner)) continue;
        struct task* recipient = type == 1 ? named : signal_recipient(p, find(p->pid), number ? number : 29);
        if (!recipient) continue;
        uint32_t real = credentials_kernel_id(recipient->credentials, false, 0), saved = credentials_kernel_id(recipient->credentials, false, 2);
        if (by[1] && by[0] != real && by[0] != saved && by[1] != real && by[1] != saved) continue;
        bool init = p->identity->space->init == p->pid;
        int error = -11;
        if (number && !(init && (number == 9 || number == 19)) && !init_ignores(p, recipient->signals, number)) {
            int32_t info[32] = {0}; info[0] = (int32_t)number; info[2] = number < 32 && (specific >> number & 1) ? -5 : (int32_t)reason;
            memcpy(&info[4], &bands[reason - 1], 8); info[6] = fd;
            job_signal(p, number); error = signals_enqueue_info(recipient->signals, info, type != 1, NULL);
        } else if (number) continue;
        if (error < 0 && !init_ignores(p, recipient->signals, 29)) error = signals_enqueue(recipient->signals, 29, 0x80, 0, 0, 0, type != 1);
        if (!error) wake_process(p);
    }
}
bool task_owner_exists(struct pid_identity* owner, unsigned type) {   /* F_GETOWN; a zombie nobody has waited for is still there */
    for (struct process* p = processes; p; p = p->next) if (type == 3 ? p->group_id == owner : p->identity == owner) return true;
    for (struct task* t = tasks; t && type != 3; t = t->next) if (t->identity == owner && t->state != ZOMBIE) return true;
    return false;
}
bool task_handles_signal(uint32_t pid, unsigned number) {   /* power.c: does the process have a handler for it */
    for (struct task* t = tasks; t; t = t->next) if (t->process->pid == pid && t->state != ZOMBIE) return signals_has_handler(t->signals, number);
    return false;
}
int task_signal_process(uint32_t pid, unsigned number) {
    struct process* p = find_process(pid); return p && p->threads ? signal_kernel(p, number) : -3;
}
static void orphan_hangup(uint32_t group) {
    bool stopped = false;
    for (struct process* p = processes; p; p = p->next) if (p->threads && p->group == group && p->stopped) stopped = true;
    if (stopped && group_orphaned(group)) { task_signal_group(group, 1); task_signal_group(group, 18); }
}
int64_t task_rusage(int64_t who, uint64_t address) {
    if (!current || (who != 0 && who != -1 && who != 1)) return -22;
    if (!accessible(address, sizeof(struct rusage64), true)) return -14;
    struct process* p = current->process;
    if (who == -1) { rusage_copy(address, p->child_cpu_ns, p->child_stime_ns, p->child_maxrss_kb, p->child_faults, p->child_voluntary, p->child_involuntary); return 0; }
    uint64_t resident = space_resident_pages(current->space) * 4; if (resident > p->maxrss_kb) p->maxrss_kb = resident;
    if (who == 1) rusage_copy(address, task_cpu_time(true), process_system_ns(p, task_cpu_time(true)), p->maxrss_kb, current->faults, current->voluntary, current->involuntary);
    else rusage_copy(address, task_cpu_time(false), process_system_ns(p, task_cpu_time(false)), p->maxrss_kb, p->faults, p->voluntary, p->involuntary);
    return 0;
}
/* times(): clock ticks at USER_HZ = 100. */
int64_t task_times(uint64_t address) {
    if (address) {
        if (!accessible(address, 32, true)) return -14;
        uint64_t cpu = current ? task_cpu_time(false) : 0, sys = current ? process_system_ns(current->process, cpu) : 0;   /* abi3b: utime/stime split */
        uint64_t child = current ? current->process->child_cpu_ns : 0, child_sys = current ? current->process->child_stime_ns : 0;
        if (child_sys > child) child_sys = child;
        uint64_t values[4] = {(cpu - sys) / 10000000, sys / 10000000, (child - child_sys) / 10000000, child_sys / 10000000};
        copy_to_user((void*)address, values, sizeof(values));
    }
    return (int64_t)(native_clock_ns() / 10000000);
}
#define PREEMPT_GRANULARITY_NS 1000000ULL
#define SLICE_MAX_NS 6000000ULL
/* How far `running` (whose own time is `mine`, `ran` of it since it started) is ahead of `waiting`. With the cpu
 * controller virtual times compare inside one group only: tasks of different groups by the groups that hold them at the
 * level where their ways part; 0 when `waiting` is throttled, ~0 when `running` is. */
static uint64_t lead(const struct task* running, uint64_t mine, uint64_t ran, const struct task* waiting) {
    uint64_t other = waiting->vruntime;
    if (cgroup_sched_on) for (struct cgroup* level = cgroup_root();;) {
        struct cgroup *a = cgroup_sched_child(running->cgroup, level), *b = cgroup_sched_child(waiting->cgroup, level);
        if (a == CGROUP_SKIP || b == CGROUP_SKIP) return b == CGROUP_SKIP ? 0 : ~0ULL;
        if (a && a == b) { level = a; continue; }
        if (a) mine = cgroup_sched_vruntime(a, ran);
        if (b) other = cgroup_sched_vruntime(b, 0);
        break;
    }
    return mine > other ? mine - other : 0;
}
static bool should_preempt(void) {
    unsigned me = cpu_self()->index;
    if (!current || pm_freezing()) return true;   /* system sleep: every task leaves its CPU (pm.c) */
    uint64_t now = native_clock_ns(), ran = now > current->run_started ? now - current->run_started : 0;
    if (cgroup_sched_on && current->cgroup) {   /* cpu.max used up */
        uint64_t since = now > current->quota_charged ? now - current->quota_charged : 0; current->quota_charged = now;
        if (cgroup_cpu_charge(current->cgroup, since)) return true;
    }
    if (!may_run(current, me)) return true;   /* outside its affinity mask or cpuset */
    uint64_t mine = charged_runtime(current, ran);
    for (struct task* t = runqueue; t; t = t->rq_next) {
        if (t == current || t->state != RUNNABLE || t->on_cpu || !may_run(t, me)) continue;
        if (lead(current, mine, ran, t) > PREEMPT_GRANULARITY_NS) return true;
        if (ran >= SLICE_MAX_NS && !(cgroup_sched_on && cgroup_sched_child(t->cgroup, cgroup_root()) == CGROUP_SKIP)) return true;
    }
    return false;
}
/* No CPU is idle for the woken task `t`: reschedule the CPU whose task is furthest ahead in virtual
 * time if `t` would preempt it (sched_lock held, so each CPU's task stays put). */
static void wake_preempt(struct task* t) {
    struct cpu* me = cpu_self(); uint64_t now = native_clock_ns(), furthest = PREEMPT_GRANULARITY_NS; int victim = -1;
    for (unsigned i = 0; i < MAX_CPUS; i++) {
        struct cpu* c = &cpus[i]; struct task* u = c->task;
        if (!c->online || !u || u == t || u->state != RUNNABLE) continue;
        uint64_t ran = now > u->run_started ? now - u->run_started : 0;
        uint64_t ahead = lead(u, charged_runtime(u, ran), ran, t);
        if (ahead > furthest) { furthest = ahead; victim = (int)i; }
    }
    if (victim < 0) return;
    /* The return-to-user path rechecks eligibility after releasing sched_lock. */
    if (&cpus[victim] == me) me->resched = true;
    else smp_send_ipi((unsigned)victim, VEC_WAKE);
}
/* cgroup.c (sched_lock held): a quota came back, a cpuset or controller changed: tasks that waited may run now */
void task_kick_waiting(void) {
    for (struct task* t = runqueue; t; t = t->rq_next)
        if (t->state == RUNNABLE && !t->on_cpu && !(cgroup_sched_on && cgroup_sched_child(t->cgroup, cgroup_root()) == CGROUP_SKIP)) kick(t);
}
/* sched_yield: queue behind every runnable task. */
void task_sched_yield(void) {
    if (!current) return;
    sched_lock();
    uint64_t latest = current->vruntime;
    for (struct task* t = runqueue; t; t = t->rq_next) if (t != current && t->state == RUNNABLE && t->vruntime > latest) latest = t->vruntime;
    current->vruntime = latest == ~0ULL ? latest : latest + 1;
    sched_unlock();
    task_yield();
}
static struct task* find_task(int64_t visible) {
    if (!visible) return current;
    uint32_t internal = task_internal_pid((uint32_t)visible);
    for (struct task* t = tasks; t; t = t->next) if (t->pid == internal && t->state != ZOMBIE) return t;
    return NULL;
}
/* abi3b: SCHED_DEADLINE (kabi3x.c sched_setattr / sched_getattr; v = runtime, deadline, period in ns, checked there).
 * set: Linux __sched_setscheduler's deadline rules - CAP_SYS_NICE (EPERM), an affinity that spans every online CPU
 * (EPERM), then admission control (sched_dl_overflow): the runtime/period shares of all deadline tasks stay within 95 %
 * of each CPU (EBUSY). The task then runs at the real-time weight (task_weight); this scheduler has no EDF class. */
int64_t task_sched_deadline(int32_t pid, bool set, uint64_t v[3], bool reset_on_fork) {
    struct task* target = find_task(pid); if (!target) return -3;
    if (!set) { if (target->policy != 6) return -22; v[0] = target->dl_runtime; v[1] = target->dl_deadline; v[2] = target->dl_period; return 0; }
    if (!current->credentials || !credentials_capable(current->credentials, target->credentials ? credentials_namespace(target->credentials) : NULL, 23)) return -1;
    uint64_t online = cpu_count >= 32 ? 0xFFFFFFFFULL : (1ULL << cpu_count) - 1;
    if (target->cpu_mask && (target->cpu_mask & online) != online) return -1;
    if (!v[2] || v[0] > v[2]) return -22;
    uint64_t total = 0, limit = (uint64_t)cpu_count * ((950000ULL << 20) / 1000000ULL);   /* BW_SHIFT 20, sched_rt_runtime/period */
    for (struct task* t = tasks; t; t = t->next)
        if (t != target && t->state != ZOMBIE && t->policy == 6 && t->dl_period) total += (t->dl_runtime << 20) / t->dl_period;
    if (total + (v[0] << 20) / v[2] > limit) return -16;
    target->policy = 6; target->rt_priority = 0; target->reset_on_fork = reset_on_fork;
    target->dl_runtime = v[0]; target->dl_deadline = v[1]; target->dl_period = v[2];
    return 0;
}
/* kabi3 (keyring.c): does a live user process still belong to the session / run as the (effective) UID? */
bool task_session_alive(uint32_t session) {
    for (struct process* p = processes; p; p = p->next) if (p != &kernel_threads && p->threads && p->session == session) return true;
    return false;
}
bool task_uid_alive(uint32_t uid) {
    for (struct task* t = tasks; t; t = t->next)
        if (t->state != ZOMBIE && t->process != &kernel_threads && t->process->threads && t->credentials && credentials_kernel_id(t->credentials, false, 1) == uid) return true;
    return false;
}
int64_t task_sched_call(struct registers* r) {
    uint64_t call = r->rax;
    if (call == 146 || call == 147) {
        int policy = (int)r->rdi;
        if (policy == 1 || policy == 2) return call == 146 ? 99 : 1;
        return policy == 0 || policy == 3 || policy == 5 || policy == 6 ? 0 : -22;   /* kabi3: SCHED_DEADLINE has priority 0 */
    }
    int64_t who = (int32_t)(call == 140 || call == 141 ? r->rsi : r->rdi);
    if ((call == 142 || call == 143) && !r->rsi) return -22;   /* kabi3: sched_[gs]etparam(pid, NULL): EINVAL (LTP sched_getparam03) */
    if (call == 144 && !r->rdx) return -22;
    if (who < 0) return call == 140 || call == 141 ? -3 : -22;   /* kabi3: get/setpriority: no such process (ESRCH) */
    if ((call == 140 || call == 141) && (uint32_t)r->rdi > 2) return -22;   /* kabi3: which = PRIO_PROCESS/PGRP/USER (LTP getpriority02) */
    struct task* target = (call == 140 || call == 141) && r->rdi ? current : find_task(who);
    if (!target && who > 0) {   /* kabi3 r3: an unreaped zombie's pid stays valid (Linux find_process_by_pid finds its
        task_struct until the wait; LTP sched_setscheduler04 asks right after fork, when the child may be gone): the getters
        answer from what the exit kept, and the setters Linux lets through (no PF_EXITING check there) succeed with no effect */
        uint32_t internal = task_internal_pid((uint32_t)who);
        struct process* z = task_zombie_process(internal) ? find_process(internal) : NULL;
        if (z) switch (call) {
        case 140: return 20 - z->exit_nice;                                                     /* getpriority */
        case 141: return 0;                                                                     /* setpriority */
        case 143: if (!accessible(r->rsi, 4, true)) return -14; return uput32(r->rsi, z->exit_rt_priority);   /* sched_getparam */
        case 145: return z->exit_policy | (z->exit_reset_on_fork ? 0x40000000 : 0);            /* sched_getscheduler */
        case 142: case 144: {                                                                   /* sched_setparam/setscheduler */
            int policy = call == 144 ? (int)(r->rsi & ~0x40000000ULL) : z->exit_policy;
            uint64_t parameter = call == 144 ? r->rdx : r->rsi;
            if (!accessible(parameter, 4, false)) return -14;
            int32_t priority = (int32_t)uget32(parameter);
            if (policy == 1 || policy == 2) return priority < 1 || priority > 99 ? -22 : 0;
            return (policy == 0 || policy == 3 || policy == 5) && !priority ? 0 : -22;
        }
        case 203: {                                                                             /* sched_setaffinity */
            uint64_t online = cpu_count >= 32 ? 0xFFFFFFFFULL : (1ULL << cpu_count) - 1, mask = 0, length = r->rsi > 8 ? 8 : r->rsi;
            if (length && (!accessible(r->rdx, length, false) || copy_from_user(&mask, (const void*)r->rdx, length))) return -14;
            return mask & online ? 0 : -22;
        }
        case 204: {                                                                             /* sched_getaffinity */
            if (r->rsi < 8 || (r->rsi & 7)) return -22;
            if (!accessible(r->rdx, 8, true)) return -14;
            uint64_t online = cpu_count >= 32 ? 0xFFFFFFFFULL : (1ULL << cpu_count) - 1, mask = z->exit_cpu_mask ? z->exit_cpu_mask & online : online;
            uput64(r->rdx, mask); return 8;
        }
        }
    }
    if (!target) return -3;
    /* Linux set_one_prio / check_same_owner (sec3 audit: were unchecked): changing another thread needs the caller's euid
     * to be its real or effective uid, or CAP_SYS_NICE over it; raising priority (lower nice, or a real-time policy)
     * needs RLIMIT_NICE / RLIMIT_RTPRIO room or CAP_SYS_NICE. */
    bool owner = target == current || (target->credentials && current->credentials &&
                 (credentials_kernel_id(current->credentials, false, 1) == credentials_kernel_id(target->credentials, false, 0) ||
                  credentials_kernel_id(current->credentials, false, 1) == credentials_kernel_id(target->credentials, false, 1)));
    bool nice_cap = current->credentials && credentials_capable(current->credentials, target->credentials ? credentials_namespace(target->credentials) : NULL, 23);
    if ((call == 141 || call == 142 || call == 144 || call == 203) && !owner && !nice_cap) return -1;
    switch (call) {
    case 140: return 20 - target->nice;
    case 141: {
        int64_t value = (int32_t)r->rdx; value = value < -20 ? -20 : value > 19 ? 19 : value;
        uint64_t rlim = task_rlimit_soft(13);   /* RLIMIT_NICE: lowest nice = 20 - limit */
        if (value < target->nice && !nice_cap && !(rlim >= 40 || 20 - (int64_t)rlim <= value)) return -13;
        target->nice = (int8_t)value; return 0;
    }
    case 142: case 144: {
        int policy = call == 144 ? (int)(r->rsi & ~0x40000000ULL) : target->policy;
        uint64_t parameter = call == 144 ? r->rdx : r->rsi;
        if (!accessible(parameter, 4, false)) return -14;
        int32_t priority = (int32_t)uget32(parameter);
        if (policy == 1 || policy == 2) { if (priority < 1 || priority > 99) return -22; }
        else if (policy == 0 || policy == 3 || policy == 5) { if (priority) return -22; }
        else return -22;
        /* kabi3: Linux __sched_setscheduler without CAP_SYS_NICE - only the caller's own tasks, real-time policies only
         * within RLIMIT_RTPRIO, no leaving SCHED_IDLE, no dropping SCHED_RESET_ON_FORK (LTP sched_setparam05,
         * sched_setscheduler02) */
        if (!nice_cap) {   /* CAP_SYS_NICE over the target's user namespace */
            uint32_t euid = credentials_kernel_id(credentials_current(), false, 1);
            if (target->process != current->process && euid != credentials_kernel_id(target->credentials, false, 0) &&
                euid != credentials_kernel_id(target->credentials, false, 1)) return -1;
            uint64_t rtprio = target->process->other_limits[14].soft, nice_limit = target->process->other_limits[13].soft;
            if ((policy == 1 || policy == 2) && policy != target->policy && !rtprio) return -1;
            if ((policy == 1 || policy == 2) && (uint64_t)priority > target->rt_priority && (uint64_t)priority > rtprio) return -1;
            if (target->policy == 5 && policy != 5 && (uint64_t)(20 - target->nice) > nice_limit) return -1;
            if (call == 144 && target->reset_on_fork && !(r->rsi & 0x40000000ULL)) return -1;
        }
        if (call == 144) target->reset_on_fork = (r->rsi & 0x40000000ULL) != 0;
        target->policy = (uint8_t)policy; target->rt_priority = (uint8_t)priority; return 0;
    }
    case 143: if (!accessible(r->rsi, 4, true)) return -14; return uput32(r->rsi, target->rt_priority);
    case 145: return target->policy | (target->reset_on_fork ? 0x40000000 : 0);   /* kabi3: SCHED_RESET_ON_FORK reads back */
    case 203: {   /* sched_setaffinity: CPUs by index; a mask with no online CPU is EINVAL (kabi3: was ignored) */
        uint64_t online = cpu_count >= 32 ? 0xFFFFFFFFULL : (1ULL << cpu_count) - 1, mask = 0;
        uint64_t length = r->rsi > 8 ? 8 : r->rsi;
        if (length && (!accessible(r->rdx, length, false) || copy_from_user(&mask, (const void*)r->rdx, length))) return -14;
        mask &= online; if (!mask) return -22;
        if (target != current && !credentials_capable(credentials_current(), NULL, 23) &&   /* CAP_SYS_NICE or the same user */
            credentials_kernel_id(credentials_current(), false, 1) != credentials_kernel_id(target->credentials, false, 0) &&
            credentials_kernel_id(credentials_current(), false, 1) != credentials_kernel_id(target->credentials, false, 1)) return -1;
        uint32_t set = target->cgroup ? cgroup_cpuset(target->cgroup) : 0; if (set && !(mask & set)) return -22;   /* none in its cpuset */
        target->cpu_mask = mask == online ? 0 : (uint32_t)mask;
        if (target != current && target->on_cpu && !may_run(target, target->cpu))
            smp_send_ipi(target->cpu, VEC_WAKE);   /* running on an excluded CPU: it leaves it now */
        if (target == current && !may_run(current, cpu_self()->index)) task_yield();   /* move now */
        return 0;
    }
    case 204: {   /* sched_getaffinity: the online CPUs it may use (kabi3: was CPU 0 only) */
        if (r->rsi < 8 || (r->rsi & 7)) return -22;
        if (!accessible(r->rdx, 8, true)) return -14;
        uint64_t online = cpu_count >= 32 ? 0xFFFFFFFFULL : (1ULL << cpu_count) - 1;
        uint32_t allowed = task_cpus(target); uput64(r->rdx, allowed ? allowed & online : online); return 8;
    }
    }
    return -38;
}
struct user_segments* task_segments(void) { return current ? &current->seg : NULL; }
void task_set_name(const char* name) { if (current) { memset(current->comm, 0, sizeof(current->comm)); strncpy(current->comm, name, 15); } }
/* /proc/PID/task/TID/comm: a thread group may rename its own threads (Linux comm_write). */
int task_set_name_tid(uint32_t tid, const char* name) {
    struct task* t = find(tid); if (!t || t->state == ZOMBIE) return -3;
    if (!current || t->process != current->process) return -22;
    memset(t->comm, 0, sizeof(t->comm)); strncpy(t->comm, name, 15); return 0;
}
struct address_space* task_space(uint32_t tid) { struct task* t = find(tid); return t && t->state != ZOMBIE ? t->space : NULL; }
#include "ptrace.c"   /* ptrace(2) */
void task_get_name(char* name) {
    memset(name, 0, 16);
    if (!current) return;
    if (current->comm[0]) { memcpy(name, current->comm, 15); return; }
    const char* base = kstr_text(current->executable);
    for (const char* p = base; *p; p++) if (*p == '/') base = p + 1;
    strncpy(name, base, 15);
}
/* Kernel globals (address space, descriptors, signals, credentials, filesystem) describe the task
 * that the lock-holding CPU runs, or no task in a scheduler loop. Called whenever a CPU takes the lock
 * and whenever a scheduler switches. */
/* ---- cont3 exec space BEGIN: execve builds the new image in its own address space and reads the file meanwhile; a read
 * that sleeps (a FUSE request waits for its daemon) gives up the kernel lock, and taking it back reloads the task's
 * context - so the space under construction is part of that context until exec commits or fails (Linux keeps it in
 * bprm->mm, apart from the running mm) ---- */
void task_exec_space(struct address_space* space) { if (current) current->exec_space = space; }
/* ---- cont3 exec space END ---- */
void task_context_reload(void) {
    struct task* t = current;
    if (t) {
        space_activate(t->exec_space ? t->exec_space : t->space); fd_table_activate(t->descriptors); signals_activate(t->signals);
        credentials_activate(t->credentials); filesystem_activate(t->filesystem); netns_activate(t->net_ctx);   /* net3b */
    } else {
        space_activate_lazy(); fd_table_activate(NULL); signals_activate(NULL);
        credentials_activate(NULL); filesystem_activate(NULL); netns_activate(NULL);   /* net3b: the initial namespace */
    }
}
/* Under a hypervisor a wake-up from HLT costs an IPI and several exits, more than most waits of a thread hand-over
 * last. An idle application processor watches wake_pending for a moment first (Linux cpuidle-haltpoll): the time
 * doubles while wake-ups come early enough to have been caught by it, and halves, down to none, while they do not. */
#define IDLE_POLL_MAX_NS 50000U
#define IDLE_POLL_MIN_NS 5000U
static bool hypervisor_present(void) {
    static int present = -1;
    if (present < 0) { uint32_t a = 1, b, c = 0, d; __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d)); bool boot_option(const char* word); present = (c >> 31) && !boot_option("idle.nopoll"); }
    return present;
}
bool memory_warm_step(void);   /* memory.c */
static bool idle_poll(struct cpu* c) {   /* true: woken, no halt needed */
    __atomic_store_n(&c->polling, true, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&c->wake_pending, __ATOMIC_RELAXED) && memory_warm_step()) __asm__ volatile("sti; pause; cli" ::: "memory");
    uint64_t end = native_clock_ns() + c->poll_ns;
    do for (unsigned i = 0; i < 16 && !__atomic_load_n(&c->wake_pending, __ATOMIC_RELAXED); i++) __asm__ volatile("sti; pause; cli" ::: "memory");
    while (!__atomic_load_n(&c->wake_pending, __ATOMIC_RELAXED) && native_clock_ns() < end);
    __atomic_store_n(&c->polling, false, __ATOMIC_SEQ_CST);
    return __atomic_load_n(&c->wake_pending, __ATOMIC_SEQ_CST);
}
static void idle_poll_adapt(struct cpu* c, uint64_t idle_ns) {
    if (idle_ns <= IDLE_POLL_MAX_NS) { uint32_t next = c->poll_ns ? c->poll_ns * 2 : IDLE_POLL_MIN_NS; c->poll_ns = next < IDLE_POLL_MAX_NS ? next : IDLE_POLL_MAX_NS; }
    else c->poll_ns = c->poll_ns / 2 >= IDLE_POLL_MIN_NS ? c->poll_ns / 2 : 0;
}
/* cgroup group scheduling (sched_lock held): descend from the root cgroup, at each level taking the entity with the
 * least virtual time among the runnable tasks of that level's scheduling domain and its child groups (cpu.weight,
 * throttled groups and CPUs outside a cpuset excluded); a group whose tasks all run elsewhere is passed over. */
static struct task* group_pick(uint32_t cursor) {
    struct cgroup* level = cgroup_root(); struct cgroup* exhausted[8]; unsigned excluded = 0, me = cpu_self()->index;
    for (unsigned steps = 0; steps < 64; steps++) {
        struct task* best_task = NULL; struct cgroup* best_group = NULL; uint64_t best = ~0ULL;
        for (struct task* t = runqueue; t; t = t->rq_next) {
            if (t->state != RUNNABLE || t->on_cpu || !may_run(t, me)) continue;   /* (sched_setaffinity, cpuset) */
            struct cgroup* e = cgroup_sched_child(t->cgroup, level);
            if (e == CGROUP_SKIP) continue;
            if (!e) {
                bool first = !best_task && !best_group;
                bool earlier = t->vruntime < best || (t->vruntime == best && best_task && nexus_sched_prefer(t->pid, best_task->pid, cursor));
                if (first || earlier) { best = t->vruntime; best_task = t; best_group = NULL; }
                continue;
            }
            bool skip = false; for (unsigned i = 0; i < excluded; i++) if (exhausted[i] == e) skip = true;
            if (skip) continue;
            uint64_t v = cgroup_sched_vruntime(e, 0);
            if ((!best_task && !best_group) || v < best) { best = v; best_group = e; best_task = NULL; }
        }
        if (best_task) { cgroup_sched_picked(NULL, level, best_task->vruntime); return best_task; }
        if (!best_group) {   /* nothing at this level: back to the root with the level excluded */
            if (level == cgroup_root() || excluded == 8) return NULL;
            exhausted[excluded++] = level; level = cgroup_root(); continue;
        }
        cgroup_sched_picked(best_group, level, 0);
        level = best_group;
    }
    return NULL;
}
/* This CPU's scheduler. Runs without the big lock; picks under sched_lock. The BSP's loop also takes
 * the big lock for device polls, write-back and reaping, and returns once no task is left;
 * application processors never return. */
bool sound_active(void);   /* sound.c */
static int scheduler(bool bsp) {
    uint32_t cursor = 0; int result = -1;
    struct cpu* c = cpu_self();
    uint64_t last_pass = 0; bool idle_pass = false;
    for (;;) {
        bool any_runnable = false, no_tasks = false;
        WATCHDOG_TOUCH(c->index);   /* a scheduler pass (watchdog.c) */
        /* The device/housekeeping pass takes the big lock: while tasks keep switching on this CPU it runs when one of
         * its polls is due (tick_bsp_pass), a device flagged work, a zombie waits, or at least once a millisecond (the
         * busy 1 kHz tick's cadence) - not at every context switch (thousands per second under Chrome) - and always
         * before the boot CPU halts (the halt's timer comes from that pass's poll deadlines: tick_bsp_pass). */
        uint64_t passing = bsp ? native_clock_ns() : 0;
        bool device_pass = bsp && (idle_pass || !(passing - last_pass < 1000000ULL && passing < tick_bsp_due() && !zombies_pending &&
                                   !native_nic_rx_pending() && !ip_loopback_pending() && !virtio_gpu_busy() && !sound_active() && tasks));
        idle_pass = false;
        if (device_pass) {
            last_pass = passing;
            kernel_lock_acquire();
            if (!tasks && !processes && !native_writeback_active()) { kernel_lock_release(); break; }
            uint64_t pass = native_clock_ns();
            native_network_poll(); sound_poll(); /* both return at once when idle */
            virtio_gpu_poll();
            native_io_poll();
            power_poll(); /* ACPI worker, power events, pending system sleep (power.c) */
            native_gc_poll();
            if (memory_pressure()) reclaim_wake();   /* kernel allocations of interrupt and poll work (kswapd has no timer) */
            static uint64_t last_process_scan;
            bool reap = (zombies_pending || pass - last_process_scan >= 10000000ULL) && !block_io_defer();   /* releases may write */
            if (reap) { zombies_pending = false; last_process_scan = pass; }
            bool released = false;
            bool reap_more = false;   /* a release budget per pass: the big lock is let go between passes (perf3) */
            if (reap) for (struct task* t = tasks; t;) {
                struct task* next = t->next;
                sched_lock(); bool idle_zombie = t->state == ZOMBIE && !t->on_cpu; sched_unlock();
                if (idle_zombie && (!t->traced_exit || t->allocation)) {
                    /* Tearing down a large address space (a Chrome renderer) takes milliseconds under the big lock; after
                     * 2 ms the rest waits for the next pass (zombies_pending makes it come at once) */
                    if (released && native_clock_ns() - pass > 2000000ULL) { zombies_pending = reap_more = true; break; }
                    space_activate(NULL); /* its space may still be the loaded one */
                    uint64_t released_at = __builtin_expect(perfprof_on, 0) ? native_clock_ns() : 0;
                    if (!t->traced_exit) { release_resources(t); unlink_task(t); }
                    else release_exit_resources(t); /* only the zombie waits for its tracer to collect it */
                    if (released_at) perfprof_wait("reap", 515, native_clock_ns() - released_at);   /* (logged over 4 ms) */
                    released = true;
                }
                t = next;
            }
            if (released) proc_release_dead_images();
            if (reap && !reap_more) for (struct process* p = processes; p;) {   /* (after every idle zombie task is gone) */
                struct process* next = p->next;
                if (!p->threads && !p->parent) {
                    if (p->pid == 1) result = (p->status & 127) ? 128 + (p->status & 127) : p->status >> 8;
                    process_reap(p);
                }
                p = next;
            }
            if (!tasks && !processes && !native_writeback_active()) { kernel_lock_release(); break; }
            no_tasks = !tasks && !native_writeback_active();
            sched_lock();
            for (struct task* t = runqueue; t && !any_runnable; t = t->rq_next) any_runnable = t->state == RUNNABLE && !t->on_cpu;
            sched_unlock();
            if (tasks || native_writeback_active()) native_writeback_poll(!any_runnable);
            { void tick_bsp_pass(bool work_pending); tick_bsp_pass(zombies_pending); }   /* tick.c: when these polls need this CPU next */
            kernel_lock_release();
        }
        sched_lock();
        struct task *chosen = NULL;
        if (cgroup_sched_on) chosen = group_pick(cursor);   /* cpu/cpuset controllers: hierarchical pick (cgroup.c) */
        else for (struct task* t = runqueue; t; t = t->rq_next) if (t->state == RUNNABLE && !t->on_cpu && (!t->cpu_mask || (t->cpu_mask >> c->index & 1))) {
            if (!chosen || t->vruntime < chosen->vruntime ||
                (t->vruntime == chosen->vruntime && nexus_sched_prefer(t->pid, chosen->pid, cursor))) chosen = t;
        }
        if (pm_freezing()) chosen = NULL;   /* system sleep: tasks stay frozen (pm.c) */
        if (!chosen && bsp && no_tasks) { sched_unlock(); break; }
        if (!chosen && bsp && ip_loopback_pending()) { sched_unlock(); continue; } /* deliver queued loopback packets first */
        if (!chosen && !bsp && pm_freezing()) { sched_unlock(); pm_cpu_park(); continue; }
        if (!chosen && bsp && !device_pass) { sched_unlock(); idle_pass = true; continue; }   /* (perf3) the pass first */
        if (!chosen) {
            /* Halt until there may be work: any interrupt for the BSP (its loop polls devices), a
             * wake-up for application processors. Wakers set wake_pending under sched_lock. */
            c->idle = true; c->wake_pending = false;
            sched_unlock();
            bool adapt = !bsp && hypervisor_present(); uint64_t idle_since = adapt ? native_clock_ns() : 0;
            if (!adapt || !idle_poll(c)) {
                do cpu_idle_enter(); while (!bsp && !__atomic_load_n(&c->wake_pending, __ATOMIC_ACQUIRE));   /* HLT/MWAIT/C-states (cpufreq.c) */
                void tick_idle_leave(void); tick_idle_leave();   /* tick.c */
            }
            if (adapt) idle_poll_adapt(c, native_clock_ns() - idle_since);
            sched_lock(); __atomic_store_n(&c->idle, false, __ATOMIC_SEQ_CST); c->wake_pending = false; sched_unlock();
            smp_tlb_idle_exit();   /* shootdowns skipped while this CPU was idle (smp.c lazy TLB) */
            continue;
        }
        /* (the clock of the root level: a group's tasks run on their group's, cgroup.c) */
        if (chosen->vruntime > min_vruntime && !(cgroup_sched_on && cgroup_sched_child(chosen->cgroup, cgroup_root()))) min_vruntime = chosen->vruntime;
        current = chosen; cursor = chosen->pid; chosen->on_cpu = true; chosen->cpu = (uint8_t)c->index;
        sched_unlock();
        space_load_cr3(chosen->space);
        cpu_task_stack(chosen->allocation + STACK_BYTES);
        segments_switch_in(&chosen->seg, chosen->space, chosen->fs, chosen->gs); /* TLS slots, LDT, selectors, bases */
        fpu_restore(chosen->fpu);
        if (ptrace_dr_tasks || ptrace_dr_loaded[c->index % MAX_CPUS]) ptrace_debug_switch(chosen, c->index);   /* app3b: hardware breakpoints */
        {   /* abi3b: CR4.TSD (bit 2) - user RDTSC/RDTSCP raise #GP (SIGSEGV) for a PR_TSC_SIGSEGV task (Linux switch_to_bitmap/cr4_toggle_bits) */
            uint64_t cr4; __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
            if (!!(cr4 & 4) != chosen->notsc) __asm__ volatile("mov %0,%%cr4" :: "r"(cr4 ^ 4) : "memory");
        }
        chosen->run_started = chosen->quota_charged = native_clock_ns();
        if (__builtin_expect(perfprof_on, 0) && chosen->process->pid == 1 && chosen->runnable_since)   /* perfprof.c: run-queue delay */
            perfprof_late(chosen->run_started - chosen->runnable_since, chosen->pid);
        kstat.switches++; c->switches++;
        switch_context(&scheduler_rsp, chosen->kernel_rsp);
        /* The task that ran here yielded back; its kernel stack is free to run elsewhere. */
        sched_lock(); current->on_cpu = false;
        if (current->state == RUNNABLE && !may_run(current, c->index)) kick(current);   /* kabi3: pinned elsewhere */
        current = NULL; sched_unlock();
        cpu_task_stack(c->fallback_top);
    }
    return result;
}
void task_scheduler_ap(void) {
    scheduler(false);
    panic("application processor scheduler returned");
}
int task_run(uint64_t entry, uint64_t stack, struct address_space* space,
             struct descriptor_table* descriptors, struct signal_state* signals, const char* executable) {
    if (tasks || processes || current) panic("nested boot process runner");
    { bool boot_option(const char* word); if (boot_option("yama.ptrace_scope=0")) yama_ptrace_scope = 0; }   /* diagnosis: see yama_attach_allowed */
    pid_reset();
    struct task* root = allocate();
    if (!root) { space_release(space); fd_table_release(descriptors); signals_destroy(signals); return -1; }
    root->space = space; root->descriptors = descriptors; root->signals = signals;
    root->filesystem = filesystem_clone(NULL, false);
    if (!root->filesystem) { release_resources(root); page_free((uint64_t)root); return -1; }
    int credential_error; root->credentials = credentials_clone(NULL, false, &credential_error);
    if (!root->credentials) { release_resources(root); page_free((uint64_t)root); return -1; }
    { void credentials_boot_task(struct credentials* c); credentials_boot_task(root->credentials); }   /* a privilege-separating init starts as root */
    root->children_namespace = pid_namespace_root();
    root->identity = pid_allocate(root->children_namespace);
    if (!root->identity) { release_resources(root); page_free((uint64_t)root); return -1; }
    root->pid = root->identity->numbers[0];
    root->process = process_new(root->identity, NULL);
    if (!root->process) { release_resources(root); page_free((uint64_t)root); return -1; }
    kstr_put(root->executable); root->executable = kstr_new(executable);
    root->executable_inode = executable_inode(executable);
    root->initial = (struct registers){.rip = entry, .rsp = stack, .cs = USER_CS, .ss = USER_DS, .flags = 0x202};
    reset_user_fpu(); fpu_save(root->fpu);
    { struct cgroup* cg; if (!cgroup_fork_prepare(NULL, NULL, false, &cg)) { root->cgroup = cg; cgroup_fork_commit(cg, true); } }   /* init: the root cgroup */
    pid_publish(root->identity); tasks = root; population++;
    sched_lock(); rq_add(root); smp_wake_idle(); sched_unlock();
    kernel_lock_release(); /* the scheduler loops run without the big lock */
    int result = scheduler(true);
    kernel_lock_acquire();
    space_activate(NULL);
    pid_reset(); return result;
}
/* ---- seccomp per-task state (seccomp.c owns the filters; these reach struct task) ---- */
uint8_t task_seccomp_mode(void) { return current ? current->seccomp_mode : 0; }
struct seccomp_filter* task_seccomp_head(void) { return current ? current->seccomp_filters : NULL; }
void task_seccomp_set(uint8_t mode, struct seccomp_filter* head) {
    if (current) { current->seccomp_mode = mode; current->seccomp_filters = head; }
}
bool task_alive(uint32_t tid) { struct task* t = find(tid); return t && t->state != ZOMBIE; }
uint32_t task_personality(void) { return current ? current->persona : 0; }
/* personality(2): set the persona and return the previous one; 0xFFFFFFFF only queries (Linux). The ASLR-relevant
 * ADDR_NO_RANDOMIZE bit is honoured by the ELF loader at the next execve; the value persists across exec. */
int64_t task_personality_call(uint64_t persona) {
    if (!current) return -1;
    uint32_t previous = current->persona;
    if (persona != 0xFFFFFFFFULL) current->persona = (uint32_t)persona;
    return previous;
}
void task_seccomp_info(uint32_t tid, int* mode, unsigned* filters) {
    struct task* t = find(tid);
    *mode = t ? t->seccomp_mode : 0;
    *filters = t ? seccomp_filter_count(t->seccomp_filters) : 0;
}
/* A seccomp KILL action / strict violation: fatal `signal` to the whole thread group, or (thread-only, for a
 * multithreaded process) just this thread. A single-threaded process is always killed as a group, as on Linux. */
void task_seccomp_kill(int signal, bool group) {
    bool last = current && current->process->threads == 1;
    user_termination_signal = (group || last) ? (unsigned)signal : 0;
    user_result = (group || last) ? (128 + signal) : 0;
}
/* SECCOMP_FILTER_FLAG_TSYNC: add `added` to every thread of this group. Every sibling must be unfiltered-strict-free
 * and share the caller's current chain head (the condition libseccomp/Chrome rely on); otherwise the first offender's
 * thread id is returned (positive), nothing is changed. Runs under the big kernel lock, so it is atomic against other
 * threads' syscall entries. */
int task_seccomp_tsync(struct seccomp_filter* added) {
    if (!current) return -1;
    struct process* p = current->process;
    struct seccomp_filter* base = current->seccomp_filters;
    for (struct task* t = tasks; t; t = t->next) {
        if (t->process != p || t->state == ZOMBIE || t == current || t->io_worker) continue;
        if (t->seccomp_mode == 1 /* strict */ || !seccomp_filter_is_ancestor(t->seccomp_filters, base)) {   /* Linux is_ancestor */
            uint32_t v = task_visible_pid(t->pid); return v ? (int)v : -1;
        }
    }
    seccomp_filter_chain(added, base);   /* the caller's head ref becomes added->prev's ref (no retain/release) */
    current->seccomp_filters = added; current->seccomp_mode = 2 /* filter */;
    for (struct task* t = tasks; t; t = t->next) {
        if (t->process != p || t->state == ZOMBIE || t == current || t->io_worker) continue;
        struct seccomp_filter* old = t->seccomp_filters;   /* an ancestor of the caller's chain (or none) */
        seccomp_filter_retain(added);
        t->seccomp_filters = added; t->seccomp_mode = 2;
        if (old) seccomp_filter_release(old);   /* drop this sibling's former head ref */
        if (t->credentials && credentials_no_new_privs()) credentials_mark_no_new_privs(t->credentials);   /* Linux: only if the caller has NNP */
    }
    return 0;
}
/* ---- Linux ABI helpers (kabi: posix_timers.c, signalfd.c, pidfd.c); big lock held by every caller ---- */
void task_timer_deadline(uint64_t deadline) { sched_lock(); if (deadline < next_deadline) next_deadline = deadline; sched_unlock(); }
uint64_t task_rlimit_soft(unsigned resource) {   /* any RLIMIT_* soft limit of the caller */
    if (resource >= 16) return 0;
    int index = limit_index(resource);
    if (!current) return index >= 0 ? initial_limits[index].soft : default_limits[resource].soft;
    return index >= 0 ? current->process->limits[index].soft : current->process->other_limits[resource].soft;
}
static struct task* live_thread(uint32_t pid) {   /* a live thread of process `pid` (its leader may have exited) */
    struct task* leader = find(pid);
    if (leader && leader->state != ZOMBIE && leader->process->pid == pid) return leader;
    for (struct task* t = tasks; t; t = t->next) if (t->state != ZOMBIE && t->process->pid == pid) return t;
    return NULL;
}
uint32_t task_live_thread(uint32_t pid) { struct task* t = live_thread(pid); return t ? t->pid : 0; }
/* The signal state whose queues hold a signal for thread `tid` of `pid` (0: the process queue), NULL once exiting. */
struct signal_state* task_signal_target(uint32_t pid, uint32_t tid) {
    if (!tid) { struct task* t = live_thread(pid); return t ? t->signals : NULL; }
    struct task* t = find(tid); return t && t->state != ZOMBIE && t->process->pid == pid ? t->signals : NULL;
}
/* Queue a kernel-built siginfo (POSIX timers) to process `pid`, or to its thread `tid`: 0 queued, 1 ignored, -3 gone. */
int task_queue_info(uint32_t pid, uint32_t tid, const void* siginfo, void* cookie) {
    struct process* p = find_process(pid); if (!p || !p->threads) return -3;
    unsigned number = (unsigned)*(const int32_t*)siginfo; if (!number || number > 64) return -22;
    struct task* recipient = NULL;
    if (tid) { recipient = find(tid); if (!recipient || recipient->state == ZOMBIE || recipient->process != p) return -3; }
    else for (struct task* t = tasks; t; t = t->next) if (t->state != ZOMBIE && t->process == p) { recipient = t; if (!signals_masked(t->signals, number)) break; }
    if (!recipient) return -3;
    job_signal(p, number);
    int result = signals_enqueue_info(recipient->signals, siginfo, !tid, cookie);
    if (result) return result;
    if (!tid) wake_process(p);
    else { sched_lock(); if (recipient->state == WAITING) task_ready(recipient); else if (recipient->on_cpu && recipient != current) kick(recipient); sched_unlock(); }
    return 0;
}
/* CPU time (ns) of thread `id` or of process `id` (all its threads, the exited ones included); false: no such
 * live thread / no such process (a zombie process still has its final time until it is reaped). */
bool task_cpu_clock(uint32_t id, bool thread, uint64_t* ns) {
    uint64_t now = native_clock_ns(), total = 0;
    if (thread) {
        struct task* t = find(id); if (!t || t->state == ZOMBIE) return false;
        sched_lock(); total = t->cpu_ns + (t->on_cpu && t->run_started && now > t->run_started ? now - t->run_started : 0); sched_unlock();
        *ns = total; return true;
    }
    struct process* p = find_process(id); if (!p) return false;
    sched_lock();
    total = p->cpu_ns;
    for (struct task* t = tasks; t; t = t->next)
        if (t->state != ZOMBIE && t->process == p && t->on_cpu && t->run_started && now > t->run_started) total += now - t->run_started;
    sched_unlock();
    *ns = total; return true;
}
int task_pidfd_state(uint32_t pid) { struct process* p = find_process(pid); return !p ? 2 : p->threads ? 0 : 1; }   /* running, exited, reaped */
/* PTRACE_MODE_ATTACH_REALCREDS (pidfd_getfd): credentials, dumpability and Yama's ptrace_scope. */
bool task_attach_allowed(uint32_t tid) {
    struct task* t = find(tid);
    bool allowed = t && current && t->state != ZOMBIE && (t->process == current->process ||
           (credentials_inspect_allowed(t->credentials, space_dumpable(t->space)) && yama_attach_allowed(current, t) &&
            landlock_ptrace_allowed(current->credentials, t->credentials)));
    if (allowed && t->process != current->process) space_touch(t->space);
    return allowed;
}
int64_t task_clone3(const struct clone3_request* request, struct registers* arguments) {   /* pidfd.c: clone3 */
    if (!current) return -38;
    current->clone3 = request; int64_t result = task_clone(arguments); current->clone3 = NULL; return result;
}
/* rt_sigqueueinfo / rt_tgsigqueueinfo / pidfd_send_signal with a siginfo: the usual permission and namespace rules */
int task_signal_info(int64_t pid, int32_t tid, const void* siginfo) {
    uint64_t number = (uint32_t)*(const int32_t*)siginfo;
    custom_info = siginfo;
    int result = tid ? task_thread_signal((int32_t)pid, tid, number) : task_signal(pid, number, 0);
    custom_info = NULL; return result;
}
/* kabi.c: set_mempolicy/get_mempolicy (the calling thread), ioprio_set/ioprio_get (any thread, by internal tid) */
uint16_t* task_mempolicy(void) { return current ? &current->mempolicy : NULL; }
int task_ioprio(uint32_t tid, int set, uint16_t* value, int* nice, uint32_t* uid) {   /* 0, -3 no such live thread */
    struct task* t = tid ? find(tid) : current;
    if ((!t || t->state == ZOMBIE) && !set && tid && task_zombie_process(tid)) {   /* kabi3 r3: ioprio_get of an unreaped zombie */
        struct process* z = find_process(tid); *value = z->exit_ioprio;
        if (nice) *nice = z->exit_nice;
        if (uid) *uid = z->uid;
        return 0;
    }
    if (!t || t->state == ZOMBIE) return -3;
    if (set) t->ioprio = *value; else *value = t->ioprio;
    if (nice) *nice = t->nice;
    if (uid) *uid = t->credentials ? credentials_kernel_id(t->credentials, false, 0) : 0;
    return 0;
}
uint32_t task_next_thread(uint32_t after) {   /* live thread ids in order (ioprio PGRP/USER walks) */
    uint32_t next = 0;
    for (struct task* t = tasks; t; t = t->next) if (t->state != ZOMBIE && t->process != &kernel_threads && t->pid > after && (!next || t->pid < next)) next = t->pid;
    return next;
}
uint32_t task_thread_group(uint32_t tid) { struct task* t = find(tid); return t && t->state != ZOMBIE ? t->process->group : 0; }
/* kabi.c RLIMIT_SIGPENDING: the real uid and the soft limit of the thread a signal state belongs to */
bool task_signal_owner(struct signal_state* state, uint32_t* uid, uint64_t* limit) {
    struct task* t = current && current->signals == state ? current : NULL;
    for (struct task* c = tasks; !t && c; c = c->next) if (c->signals == state) t = c;
    if (!t) return false;
    *uid = t->credentials ? credentials_kernel_id(t->credentials, false, 0) : 0; *limit = t->process->other_limits[11].soft;
    return true;
}
/* ---- cgroup v2 (cgroup.c): membership, namespaces, freezer (big lock held) ---- */
struct cgroup* task_cgroup(uint32_t tid) { struct task* t = find(tid); return t && t->state != ZOMBIE ? t->cgroup : NULL; }
void task_cgroup_assign(uint32_t tid, struct cgroup* cg) {   /* cgroup.c moved the counts */
    struct task* t = find(tid); if (!t) return;
    sched_lock();
    if (cgroup_sched_on) {   /* its virtual time counts from the clock of the new scheduling level (at most 100 ms behind) */
        uint64_t old = cgroup_sched_floor(t->cgroup), lag = t->vruntime > old ? t->vruntime - old : 0;
        t->vruntime = cgroup_sched_floor(cg) + (lag < 100000000ULL ? lag : 100000000ULL);
    }
    t->cgroup = cg;
    if (cgroup_sched_on && t->state == RUNNABLE) { if (t == current) cpu_self()->resched = true; else kick(t); }   /* another quota or cpuset */
    sched_unlock();
}
void task_cgroup_clocks(void) {   /* the cpu controller went off for some groups: their tasks join the clock of the level they are in now */
    sched_lock();
    for (struct task* t = tasks; t; t = t->next) if (t->cgroup && t->cgroup != cgroup_root()) t->vruntime = cgroup_sched_on ? cgroup_sched_floor(t->cgroup) : min_vruntime;
    sched_unlock();
}
struct cgroup* task_cgroup_running(void) { struct task* t = cpu_self()->task; return t ? t->cgroup : NULL; }   /* lockless: the running task's own */
struct cgroup_ns* task_cgroup_ns(uint32_t tid) { struct task* t = find(tid); return t ? t->cgns : NULL; }
void task_cgroup_ns_assign(struct cgroup_ns* ns) {   /* setns(CLONE_NEWCGROUP) */
    if (!current) return;
    struct cgroup_ns* old = current->cgns; current->cgns = ns == cgroup_ns_root() ? NULL : cgroup_ns_get(ns);
    if (old) cgroup_ns_put(old);
}
void task_cgroup_set_parked(bool parked) { if (current) current->cg_parked = parked; }
bool task_cgroup_parked(uint32_t tid) { struct task* t = find(tid); return t && t->cg_parked; }
void task_cgroup_kick(struct cgroup* cg) {   /* running tasks of cg come back through the kernel (freezer, cpuset) */
    sched_lock();
    for (struct task* t = tasks; t; t = t->next) if (t->cgroup == cg && t->state == RUNNABLE && t->on_cpu) { if (t == current) cpu_self()->resched = true; else kick(t); }
    sched_unlock();
}
uint64_t task_min_vruntime(void) { sched_lock(); uint64_t v = min_vruntime; sched_unlock(); return v; }   /* cgroup.c: the root level clock */
/* ---- UTS and mount namespaces (uts.c, mount.c) ---- */
struct uts_ns* task_uts_ns(uint32_t tid) { struct task* t = find(tid); return t ? t->uts : NULL; }
struct uts_ns* task_uts_current(void) { struct task* t = cpu_self()->task; return t ? t->uts : NULL; }
void task_uts_ns_assign(struct uts_ns* ns) {   /* setns(CLONE_NEWUTS) */
    if (!current) return;
    struct uts_ns* old = current->uts; current->uts = ns ? uts_ns_get(ns) : NULL;
    if (old) uts_ns_put(old);
}
struct mnt_namespace* task_mnt_ns(uint32_t tid) { struct task* t = find(tid); return t && t->filesystem ? filesystem_mntns(t->filesystem) : NULL; }
/* kernel.c native_exec: the image of the current task came from a memfd (a retained reference), or not (NULL) */
void task_exe_memory_set(struct memory_file* memory) {
    struct memory_file* old = current->exe_memory; current->exe_memory = memory;
    if (old) memory_file_release(old);
}
struct memory_file* task_exe_memory(uint32_t tid) { struct task* t = find(tid); return t && t->state != ZOMBIE ? t->exe_memory : NULL; }
/* cgroup.c cpu.stat: run time of tasks of `cg` (or below it) running right now, not yet accounted (they account when
 * they leave the CPU: a lone spinner on a tickless CPU would otherwise show no usage until then) */
uint64_t task_cgroup_unaccounted(bool (*inside)(const struct cgroup* task_cg, const struct cgroup* cg), struct cgroup* cg) {
    uint64_t total = 0, now = native_clock_ns();
    for (unsigned c = 0; c < MAX_CPUS; c++) {
        struct task* t = cpus[c].online ? cpus[c].task : NULL;
        if (t && t->state == RUNNABLE && t->on_cpu && t->cgroup && t->run_started && t->run_started <= now && inside(t->cgroup, cg)) total += now - t->run_started;
    }
    return total;
}