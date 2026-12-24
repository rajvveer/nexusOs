/* In-kernel sampling profiler for performance work (perf3, wave 3). Off (one predicted branch per hook) unless the
 * boot option `perf.prof` is given; then the table below is allocated once and filled:
 *   - every timer interrupt (the boot CPU's tick, the application processors' LAPIC tick: tick_timer_vector) samples
 *     the interrupted context: user mode (per thread name), the idle halt, or a kernel address (16-byte buckets of
 *     the kernel text);
 *   - every big-kernel-lock acquisition records how long the CPU waited for it and how long it was then held, by the
 *     reason the task entered the kernel (system call number, page fault, device interrupt, other trap, kernel thread).
 * Nothing is printed: the host reads the table with QMP (`xp` of perfprof_table, then `pmemsave`), so reading it
 * does not disturb the guest (tests/perf_vm.py PerfVm.perfprof()). Counters only grow; the host diffs snapshots. */
#include "native.h"
#include "boot_info.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

#define PP_BUCKETS 520            /* 0..511 system calls, 512 page fault, 513 device interrupt, 514 other trap, 515 kernel thread */
#define PP_TEXT_SHIFT 4
#define PP_TEXT_BYTES (4ULL << 20)
#define PP_COMMS 128
#define PP_MAGIC 0x31464F5250505850ULL   /* "PXPPROF1" */
struct pp_comm { char comm[16]; uint32_t pid; uint32_t samples; };
#define PP_SITES 64
struct pp_site { uint64_t caller, acquires, wait_ns, hold_ns, hold_max_ns; };   /* big-lock acquisitions without a user entry, by call site */
struct perfprof {
    uint64_t magic, size, text_base, text_bytes, buckets, comms, cpus, sites;
    uint64_t user[MAX_CPUS], kernel[MAX_CPUS], idle[MAX_CPUS], other_cpu[MAX_CPUS];
    uint64_t wait_ns[PP_BUCKETS], hold_ns[PP_BUCKETS], acquires[PP_BUCKETS], contended[PP_BUCKETS], hold_max_ns[PP_BUCKETS];
    struct pp_comm comm[PP_COMMS];
    struct pp_site site[PP_SITES];
    uint32_t text[PP_TEXT_BYTES >> PP_TEXT_SHIFT];
    uint64_t nobkl[PP_BUCKETS];   /* lock3b: system calls that ran without the big lock (nobkl.c, private futexes), by number */
};
bool perfprof_on;
struct perfprof* perfprof_table;
static uint64_t acquired_at[MAX_CPUS]; static uint16_t acquired_for[MAX_CPUS]; static struct pp_site* acquired_site[MAX_CPUS];
static volatile int site_lock;
static struct pp_site* site_of(uint64_t caller) {
    struct perfprof* p = perfprof_table; unsigned h = (unsigned)(caller >> 2) % PP_SITES; struct pp_site* found = NULL;
    spin_acquire(&site_lock);
    for (unsigned k = 0; k < PP_SITES && !found; k++) {
        struct pp_site* s = &p->site[(h + k) % PP_SITES];
        if (s->caller == caller) found = s; else if (!s->caller) { s->caller = caller; found = s; }
    }
    spin_release(&site_lock);
    return found;
}
static volatile int comm_lock;
bool tick_timer_vector(unsigned vector);   /* tick.c */
uint16_t task_prof_bucket(void);           /* process.c: why the running task is in the kernel */

void perfprof_init(void) {
    if (!boot_option("perf.prof")) return;
    uint64_t bytes = (sizeof(struct perfprof) + 4095) & ~4095ULL, table = arena_alloc(bytes);
    if (!table) { vga_print("[64] PERFPROF no memory for the table\n"); return; }
    struct perfprof* p = (struct perfprof*)table;   /* arena_alloc returns zeroed pages */
    p->size = sizeof(*p); p->text_base = kaslr_image_va(0x100000);   /* lock3b: the slid text (KASLR); the host unslides */ p->text_bytes = PP_TEXT_BYTES; p->buckets = PP_BUCKETS;
    p->comms = PP_COMMS; p->cpus = MAX_CPUS; p->sites = PP_SITES;
    __atomic_store_n(&p->magic, PP_MAGIC, __ATOMIC_RELEASE);
    perfprof_table = p; __atomic_store_n(&perfprof_on, true, __ATOMIC_RELEASE);
    vga_print("[64] PERFPROF on (timer samples, big-lock wait/hold by system call)\n");
}
uint16_t perfprof_bucket(const struct registers* r) {
    if (r->vector == 128 || r->vector == IA32_SYSCALL_VECTOR) return r->rax < 512 ? (uint16_t)r->rax : 514;
    if (r->vector == 14) return 512;
    return r->vector >= 32 && !tick_timer_vector((unsigned)r->vector) && r->vector != VEC_WAKE ? 513 : 514;
}
static void comm_sample(const char* comm, uint32_t pid) {
    struct perfprof* p = perfprof_table; unsigned h = pid * 2654435761U % PP_COMMS;
    spin_acquire(&comm_lock);
    for (unsigned k = 0; k < PP_COMMS; k++) {
        struct pp_comm* c = &p->comm[(h + k) % PP_COMMS];
        if (c->samples && c->pid == pid) { c->samples++; break; }
        if (!c->samples) { c->pid = pid; for (unsigned i = 0; i < 15 && comm && comm[i]; i++) c->comm[i] = comm[i]; c->samples = 1; break; }
    }
    spin_release(&comm_lock);
}
/* trap64, every interrupt or trap: a timer interrupt is one sample of what this CPU was doing. */
void perfprof_trap(const struct registers* r, const char* comm, uint32_t pid) {
    struct perfprof* p = perfprof_table; unsigned cpu = cpu_self()->index;
    if (!p || cpu >= MAX_CPUS || r->vector < 32 || !tick_timer_vector((unsigned)r->vector)) return;
    if ((r->cs & 3) == 3) { p->user[cpu]++; comm_sample(comm, pid); return; }
    uint64_t offset = r->rip - p->text_base;
    if (offset - 1 < PP_TEXT_BYTES && *(const uint8_t*)(r->rip - 1) == 0xF4) { p->idle[cpu]++; return; }   /* right after a hlt */
    p->kernel[cpu]++;
    if (offset < PP_TEXT_BYTES) __atomic_fetch_add(&p->text[offset >> PP_TEXT_SHIFT], 1, __ATOMIC_RELAXED);
    else p->other_cpu[cpu]++;
}
/* The compositor (pid 1): kernel entries over 8 ms and run-queue waits over 8 ms are logged (rare by design). */
static void say_number(uint64_t v) { char t[24]; number64(v, t); vga_print(t); }
void perfprof_slow(uint16_t bucket, uint64_t ns, uint32_t tid) {
    /* waits that are the call's purpose: poll/select/epoll, nanosleep, futex, pause, wait4, read of a pipe/socket/input */
    if (ns < 8000000ULL || bucket == 7 || bucket == 23 || bucket == 232 || bucket == 270 || bucket == 271 || bucket == 281 || bucket == 35 ||
        bucket == 230 || bucket == 202 || bucket == 34 || bucket == 61 || bucket == 0 || bucket == 45 || bucket == 47) return;
    vga_print("[64] PERFPROF SLOW pid=1 tid="); say_number(tid); vga_print(" entry="); say_number(bucket); vga_print(" us="); say_number(ns / 1000); vga_print("\n");
}
void perfprof_wait(const char* what, uint16_t bucket, uint64_t ns) {
    if (ns < 4000000ULL) return;
    vga_print("[64] PERFPROF WAIT "); vga_print(what); vga_print(" entry="); say_number(bucket); vga_print(" us="); say_number(ns / 1000); vga_print("\n");
}
void perfprof_late(uint64_t ns, uint32_t tid) {
    if (ns < 8000000ULL) return;
    vga_print("[64] PERFPROF LATE pid=1 tid="); say_number(tid); vga_print(" us="); say_number(ns / 1000); vga_print("\n");
}
void perfprof_nobkl(uint16_t call) {   /* lock3b: process.c trap64, a call served without the big lock */
    struct perfprof* p = perfprof_table; if (p && call < 512) __atomic_fetch_add(&p->nobkl[call], 1, __ATOMIC_RELAXED);
}
/* smp.c kernel_lock_acquire / kernel_lock_release. */
void perfprof_lock_acquired(uint64_t started, uint64_t caller) {
    struct perfprof* p = perfprof_table; unsigned cpu = cpu_self()->index;
    if (!p || cpu >= MAX_CPUS) return;
    uint64_t now = native_clock_ns(), wait = now - started; uint16_t b = task_prof_bucket(); if (b >= PP_BUCKETS) b = 515;
    acquired_at[cpu] = now; acquired_for[cpu] = b; acquired_site[cpu] = b >= 514 ? site_of(caller) : NULL;
    __atomic_fetch_add(&p->acquires[b], 1, __ATOMIC_RELAXED);
    if (wait > 2000) { __atomic_fetch_add(&p->contended[b], 1, __ATOMIC_RELAXED); __atomic_fetch_add(&p->wait_ns[b], wait, __ATOMIC_RELAXED); }
    struct pp_site* s = acquired_site[cpu];
    if (s) { __atomic_fetch_add(&s->acquires, 1, __ATOMIC_RELAXED); if (wait > 2000) __atomic_fetch_add(&s->wait_ns, wait, __ATOMIC_RELAXED); }
}
void perfprof_lock_released(void) {
    struct perfprof* p = perfprof_table; unsigned cpu = cpu_self()->index;
    if (!p || cpu >= MAX_CPUS || !acquired_at[cpu]) return;
    uint64_t held = native_clock_ns() - acquired_at[cpu];
    __atomic_fetch_add(&p->hold_ns[acquired_for[cpu]], held, __ATOMIC_RELAXED);
    if (held > p->hold_max_ns[acquired_for[cpu]]) p->hold_max_ns[acquired_for[cpu]] = held;   /* (racy max: diagnostics) */
    if (acquired_site[cpu]) { __atomic_fetch_add(&acquired_site[cpu]->hold_ns, held, __ATOMIC_RELAXED); if (held > acquired_site[cpu]->hold_max_ns) acquired_site[cpu]->hold_max_ns = held; }
    if (held > 20000000ULL) {   /* a 20 ms hold stalls every other CPU's kernel entry: log it (with the acquiring site) */
        vga_print("[64] PERFPROF HOLD entry="); say_number(acquired_for[cpu]); vga_print(" us="); say_number(held / 1000);
        if (acquired_site[cpu]) { vga_print(" site="); say_number(acquired_site[cpu]->caller); }
        vga_print("\n");
    }
    acquired_at[cpu] = 0; acquired_site[cpu] = NULL;
}
