/* Soft-lockup and hung-task watchdog, symbolized stack traces (stab3, wave 3; see kdebug.h). On by default.
 *
 * Soft lockup (Linux watchdog/softlockup): a CPU that runs kernel code for longer than the threshold (boot option
 * watchdog_thresh=N, default 20 s) without returning to user mode, without a scheduler pass and without being idle.
 *   - Progress: watchdog_progress[cpu] is bumped by trap64 on the way back to user mode and by every scheduler pass.
 *   - Every interrupt (trap64 -> watchdog_tick, rate-limited) checks this CPU: a kernel-mode interrupt on a CPU whose
 *     counter has not moved for the threshold reports "soft lockup" with the interrupted frame's backtrace; it also
 *     checks the other CPUs, so a CPU spinning with interrupts disabled is reported by its neighbours.
 *   - Lock spins (smp.c: the big lock, the scheduler lock, spinlocks) call watchdog_spin every 4096 spins: waiting
 *     longer than the threshold reports the lock, its holder CPU and the waiter's backtrace.
 * Hung task (Linux khungtaskd): the kernel thread watchdogd looks every 10 s at tasks in uninterruptible sleep (disk
 * waits, the block-I/O barrier: /proc state D); one that did not run for hung_task_timeout_secs=N (default 120 s; 0 =
 * off) is reported with its kernel stack. Reports: "[64] WATCHDOG ..." console lines (written straight to COM1 when
 * the reporter spins, so a stuck holder of the console lock cannot block it), the persistent crash log
 * (crashlog_event, archived under /var/log/nexus-crash or /nexus/crash) and, with watchdog.panic, a panic.
 * Boot options: nowatchdog / watchdog=off, watchdog_thresh=N, hung_task_timeout_secs=N, watchdog.panic. */
#include "native.h"
#include "kdebug.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

extern const uint8_t kallsyms_blob[] __attribute__((weak));
extern const uint8_t kallsyms_blob_end[] __attribute__((weak));
extern uint8_t __text_start[], __text_end[], __bss_end[];
extern uint64_t cpu_kstack_top[];
bool boot_option(const char* word);
bool boot_value(const char* key, char* value, unsigned size);
bool pm_freezing(void);
bool pm_snapshotting(void);

/* ---- kallsyms ---- */
bool ksym_kernel_text(uint64_t a) { return a >= (uint64_t)__text_start && a < (uint64_t)__text_end; }
bool ksym_lookup(uint64_t address, uint64_t* start, char* name, unsigned capacity) {
    const uint8_t* p = kallsyms_blob; const uint8_t* end = kallsyms_blob_end;
    if (!p || p + 4 > end || address < (uint64_t)__text_start || address >= (uint64_t)__bss_end) return false;
    uint32_t count; memcpy(&count, p, 4); p += 4;
    const uint8_t* best = NULL; uint64_t best_address = 0;
    uint64_t link = address - kaslr_offset();   /* the table holds link addresses; the kernel runs slid (KASLR, native.h) */
    for (uint32_t i = 0; i < count && p + 10 <= end; i++) {
        uint64_t a; memcpy(&a, p, 8);
        if (a > link) break;
        best = p; best_address = a; p += 10 + p[9];
    }
    if (!best) return false;
    if (start) *start = best_address + kaslr_offset();   /* running address of the symbol */
    if (name && capacity) { unsigned n = best[9] < capacity - 1 ? best[9] : capacity - 1; memcpy(name, best + 10, n); name[n] = 0; }
    return true;
}
static void hex_into(char* out, uint64_t v, bool trim) {
    char digits[17]; for (int i = 0; i < 16; i++) digits[i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15]; digits[16] = 0;
    const char* d = digits; if (trim) while (*d == '0' && d[1]) d++;
    out[0] = '0'; out[1] = 'x'; strcpy(out + 2, d);
}
void ksym_format(uint64_t address, char* out, unsigned capacity) {
    char name[96], offset[24]; uint64_t start;
    if (capacity < 24) { if (capacity) out[0] = 0; return; }
    if (!ksym_lookup(address, &start, name, sizeof(name))) { hex_into(out, address, false); return; }
    hex_into(offset, address - start, true);
    unsigned n = strlen(name); if (n > capacity - 20) n = capacity - 20;
    memcpy(out, name, n); out[n] = 0;
    if (address != start) { strcat(out, "+"); strcat(out, offset); }
}
/* ---- backtraces ---- */
static void say_line(void (*emit)(const char*), const char* a, const char* b) { emit(a); emit(b); emit("\n"); }
static void vga_emit(const char* s) { vga_print(s); }
/* A kernel address whose page is mapped (kernel stacks have a non-present guard page below them). */
bool kaddr_readable(uint64_t va) {
    if (va < 0xFFFF800000000000ULL) return false;
    uint64_t cr3; __asm__ volatile("mov %%cr3,%0" : "=r"(cr3));
    uint64_t* table = phys_to_virt(cr3 & 0x000FFFFFFFFFF000ULL);
    for (unsigned shift = 39; ; shift -= 9) {
        uint64_t e = table[(va >> shift) & 511];
        if (!(e & 1)) return false;
        if (shift == 12 || (e & 0x80)) return true;
        table = phys_to_virt(e & 0x000FFFFFFFFFF000ULL);
    }
}
void kdebug_backtrace(const char* prefix, uint64_t rbp, uint64_t rsp, uint64_t stack_top, void (*emit)(const char*)) {
    if (!emit) emit = vga_emit;
    char line[160], symbol[112]; unsigned shown = 0;
    if (!stack_top || stack_top <= rsp || stack_top - rsp > 128 * 1024) stack_top = (rsp | 4095) + 1;   /* mapped for sure */
    emit(prefix); emit("Call trace:\n");
#ifdef NEXUS_DEBUG_KERNEL
    /* frame pointers (-fno-omit-frame-pointer in the debug build): [rbp] = caller's rbp, [rbp+8] = return address */
    for (uint64_t frame = rbp; shown < 32 && frame >= rsp && frame + 16 <= stack_top && !(frame & 7) && kaddr_readable(frame) && kaddr_readable(frame + 8); shown++) {
        uint64_t next = ((uint64_t*)frame)[0], ret = ((uint64_t*)frame)[1];
        if (!ksym_kernel_text(ret)) break;
        ksym_format(ret, symbol, sizeof(symbol)); strcpy(line, " "); strcat(line, symbol);
        say_line(emit, prefix, line);
        if (next <= frame) break;
        frame = next;
    }
    if (shown) return;
#else
    (void)rbp;
#endif
    /* no frame chain: every word on the stack that is a kernel text address (Linux's "?" entries) */
    for (uint64_t at = rsp & ~7ULL; at + 8 <= stack_top && shown < 24; at += 8) {
        if ((at == (rsp & ~7ULL) || !(at & 4095)) && !kaddr_readable(at)) { at = (at | 4095) - 7; continue; }   /* a guard page */
        uint64_t word = *(volatile uint64_t*)at;
        if (!ksym_kernel_text(word)) continue;
        ksym_format(word, symbol, sizeof(symbol)); strcpy(line, " ? "); strcat(line, symbol);
        say_line(emit, prefix, line); shown++;
    }
}
static uint64_t current_stack_top(uint64_t rsp) {
    uint64_t top = cpu_kstack_top[cpu_self()->index];
    return rsp < top && top - rsp <= 17 * 4096ULL ? top : 0;
}
void kdebug_backtrace_here(const char* prefix) {
    uint64_t rbp, rsp; __asm__ volatile("mov %%rbp,%0; mov %%rsp,%1" : "=r"(rbp), "=r"(rsp));
    kdebug_backtrace(prefix, rbp, rsp, current_stack_top(rsp), NULL);
}

/* ---- console output that never waits for a lock (a stuck CPU may hold the console lock) ---- */
static inline uint8_t in8(uint16_t port) { uint8_t v; __asm__ volatile("inb %1,%0" : "=a"(v) : "Nd"(port)); return v; }
static inline void out8(uint16_t port, uint8_t v) { __asm__ volatile("outb %0,%1" :: "a"(v), "Nd"(port)); }
static void raw_emit(const char* s) {
    for (; *s; s++) { for (unsigned spins = 0; spins < 100000 && !(in8(0x3FD) & 0x20); spins++) {} out8(0x3F8, (uint8_t)*s); }
}
static char report[4096]; static unsigned report_length;   /* the report being built (one at a time: report_lock) */
static volatile int report_lock;
static void report_emit(const char* s) {
    raw_emit(s);
    unsigned n = strlen(s); if (n > sizeof(report) - 1 - report_length) n = sizeof(report) - 1 - report_length;
    memcpy(report + report_length, s, n); report_length += n; report[report_length] = 0;
}
static bool report_begin(void) {
    int free = 0;
    if (!__atomic_compare_exchange_n(&report_lock, &free, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return false;
    report_length = 0; report[0] = 0; return true;
}
static bool panic_on_report;
static void report_end(const char* kind) {
    crashlog_event(kind, report);
    __atomic_store_n(&report_lock, 0, __ATOMIC_RELEASE);
    if (panic_on_report) panic("watchdog: lockup detected (watchdog.panic)");
}

/* ---- soft lockup ---- */
volatile bool kdebug_clock_ready;
volatile bool watchdog_quiet;
volatile uint32_t watchdog_progress[MAX_CPUS];
static uint32_t seen_progress[MAX_CPUS];
static uint64_t seen_since[MAX_CPUS], last_check, threshold_ns = 20000000000ULL, hung_ns = 120000000000ULL;
static bool reported[MAX_CPUS], enabled = true;
static uint32_t interrupt_count[MAX_CPUS];
static volatile int check_lock;
uint64_t watchdog_soft_lockups, watchdog_hung_tasks, watchdog_lock_waits;
static void number_into(char* out, uint64_t v) { number64(v, out); }
static void soft_lockup_report(unsigned cpu, uint64_t stuck_ns, const struct registers* r) {
    if (!report_begin()) return;
    char number[24], line[128];
    report_emit("[64] WATCHDOG: BUG: soft lockup - CPU#"); number_into(number, cpu); report_emit(number);
    report_emit(" stuck for "); number_into(number, stuck_ns / 1000000000ULL); report_emit(number); report_emit("s!");
    struct task* t = cpus[cpu].task;
    if (t) { uint32_t pid; char comm[16]; task_describe(t, &pid, comm); report_emit(" ["); report_emit(comm); report_emit(":"); number_into(number, pid); report_emit(number); report_emit("]"); }
    report_emit("\n");
    if (r) {
        ksym_format(r->rip, line, sizeof(line)); report_emit("[64] WATCHDOG:   RIP "); report_emit(line); report_emit("\n");
        kdebug_backtrace("[64] WATCHDOG:   ", r->rbp, r->rsp, current_stack_top(r->rsp), report_emit);
    } else report_emit("[64] WATCHDOG:   (reported by another CPU: the stuck CPU takes no interrupts)\n");
    watchdog_soft_lockups++;
    report_end("softlockup");
}
void watchdog_tick(struct registers* r) {
    unsigned self = cpu_self()->index;
    if (!enabled || !kdebug_clock_ready || (++interrupt_count[self] & 63)) return;
    if (watchdog_quiet) { last_check = 1; return; }   /* an ancient last check: the next one starts over (a gap) */
    uint64_t now = native_clock_ns();
    int free = 0;
    if (!__atomic_compare_exchange_n(&check_lock, &free, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (now - last_check < 1000000000ULL) { __atomic_store_n(&check_lock, 0, __ATOMIC_RELEASE); return; }
    bool gap = last_check && now - last_check > 10000000000ULL;   /* suspend/resume, a stopped VM: start over */
    last_check = now;
    bool frozen = pm_freezing() || pm_snapshotting();
    int stuck = -1; uint64_t stuck_for = 0;
    for (unsigned i = 0; i < cpu_count && i < MAX_CPUS; i++) {
        uint32_t progress = __atomic_load_n(&watchdog_progress[i], __ATOMIC_RELAXED);
        if (gap || frozen || !cpus[i].online || cpus[i].idle || !progress || progress != seen_progress[i]) {
            seen_progress[i] = progress; seen_since[i] = now; reported[i] = false; continue;
        }
        if (!reported[i] && now - seen_since[i] > threshold_ns && stuck < 0) { stuck = (int)i; stuck_for = now - seen_since[i]; reported[i] = true; }
    }
    __atomic_store_n(&check_lock, 0, __ATOMIC_RELEASE);
    if (stuck >= 0) soft_lockup_report((unsigned)stuck, stuck_for, (unsigned)stuck == self && !USER_MODE(r) ? r : NULL);
}
void watchdog_spin(uint64_t* since, const volatile void* lock, int holder, const char* what) {
    if (!enabled || !kdebug_clock_ready) return;
    uint64_t now = native_clock_ns();
    if (watchdog_quiet) { *since = now | 1; return; }
    if (!*since) { *since = now | 1; return; }
    if (*since == 2 || now - *since < threshold_ns) return;   /* 2: this wait was reported already */
    uint64_t waited = now - *since; *since = 2;
    if (!report_begin()) return;
    char number[24], symbol[96];
    report_emit("[64] WATCHDOG: BUG: CPU#"); number_into(number, cpu_self()->index); report_emit(number);
    report_emit(" waited "); number_into(number, waited / 1000000000ULL); report_emit(number); report_emit("s for ");
    report_emit(what); report_emit(" ");
    ksym_format((uint64_t)lock, symbol, sizeof(symbol)); report_emit(symbol);
    report_emit(" held by CPU#"); number_into(number, holder < 0 ? 999 : (uint64_t)holder); report_emit(holder < 0 ? "?" : number); report_emit("\n");
    kdebug_backtrace("[64] WATCHDOG:   ", (uint64_t)__builtin_frame_address(0), (uint64_t)__builtin_frame_address(0), current_stack_top((uint64_t)__builtin_frame_address(0)), report_emit);
    watchdog_lock_waits++;
    report_end("lockwait");
}

/* ---- hung tasks (process.c task_hung_view: uninterruptible sleepers) ---- */
bool task_kernel_thread(void (*entry)(void), const char* name);
void task_kernel_sleep(void* channel, uint64_t deadline);
#define HUNG_SLOTS 64
static struct { const void* task; uint64_t switches, since; bool reported; } hung[HUNG_SLOTS];
static uint8_t watchdogd_channel;
void crashlog_flush(void);   /* crashlog.c: pending reports to disk (task context) */
#ifdef NEXUS_DEBUG_KERNEL
static uint64_t last_leak_scan;
#endif
static void hung_check(void) {
    static struct hung_view view[HUNG_SLOTS];
    uint64_t now = native_clock_ns();
    kernel_lock_acquire();
    unsigned n = task_hung_view(view, HUNG_SLOTS);
    kernel_lock_release();
    bool alive[HUNG_SLOTS] = {0};
    for (unsigned i = 0; i < n; i++) {
        int slot = -1, empty = -1;
        for (int k = 0; k < HUNG_SLOTS; k++) {
            if (hung[k].task == view[i].task && hung[k].switches == view[i].switches) { slot = k; break; }
            if (!hung[k].task && empty < 0) empty = k;
        }
        if (slot < 0) {
            if (empty < 0) continue;
            for (int k = 0; k < HUNG_SLOTS; k++) if (hung[k].task == view[i].task) hung[k].task = NULL;   /* a newer sleep */
            slot = empty; hung[slot].task = view[i].task; hung[slot].switches = view[i].switches; hung[slot].since = now; hung[slot].reported = false;
        }
        alive[slot] = true;
        if (hung[slot].reported || !hung_ns || now - hung[slot].since < hung_ns || pm_freezing()) continue;
        hung[slot].reported = true;
        if (!report_begin()) continue;
        char number[24];
        report_emit("[64] WATCHDOG: INFO: task "); report_emit(view[i].comm); report_emit(":"); number_into(number, view[i].pid); report_emit(number);
        report_emit(" blocked for more than "); number_into(number, hung_ns / 1000000000ULL); report_emit(number); report_emit(" seconds.\n");
        kdebug_backtrace("[64] WATCHDOG:   ", 0, view[i].kernel_rsp, view[i].stack_top, report_emit);
        watchdog_hung_tasks++;
        report_end("hungtask");
    }
    for (int k = 0; k < HUNG_SLOTS; k++) if (!alive[k]) hung[k].task = NULL;
}
static void orphan_check(void) {   /* init exited but tasks remain: the boot CPU waits for them forever - show them */
    static unsigned seen; static bool dumped; static char text[16384];
    kernel_lock_acquire(); bool orphaned = task_dump_all(NULL, 0); kernel_lock_release();
    if (!orphaned) { seen = 0; return; }
    if (++seen < 3 || dumped) return;
    dumped = true;
    kernel_lock_acquire(); task_dump_all(text, sizeof(text)); kernel_lock_release();
    vga_print("[64] WATCHDOG: INFO: init exited 30 s ago but these tasks never ended:\n"); vga_print(text);
    crashlog_event("leftover", text);
}
static void watchdogd_main(void) {
    for (;;) {
        task_kernel_sleep(&watchdogd_channel, native_clock_ns() + 10000000000ULL);
        if (hung_ns) hung_check();
        orphan_check();
        crashlog_flush();
#ifdef NEXUS_DEBUG_KERNEL
        uint64_t now = native_clock_ns();
        if (now - last_leak_scan >= 600000000000ULL) {   /* kmemleak: every 10 minutes, like Linux */
            last_leak_scan = now;
            kernel_lock_acquire(); memdebug_kmemleak_scan(true); kernel_lock_release();
        }
#endif
    }
}
static uint64_t option_seconds(const char* key, uint64_t fallback) {
    char value[24]; if (!boot_value(key, value, sizeof(value))) return fallback;
    uint64_t n = 0; for (const char* p = value; *p >= '0' && *p <= '9'; p++) n = n * 10 + (uint64_t)(*p - '0');
    return n * 1000000000ULL;
}
void watchdog_init(void) {
    char value[16];
    kdebug_clock_ready = true;
    if (boot_option("nowatchdog") || (boot_value("watchdog", value, sizeof(value)) && !strcmp(value, "off"))) enabled = false;
    threshold_ns = option_seconds("watchdog_thresh", 20000000000ULL);
    if (threshold_ns < 2000000000ULL) threshold_ns = 2000000000ULL;
    hung_ns = option_seconds("hung_task_timeout_secs", 120000000000ULL);
    panic_on_report = boot_option("watchdog.panic");
#ifdef NEXUS_DEBUG_KERNEL
    last_leak_scan = native_clock_ns();
#endif
    if (!enabled) { vga_print("[64] WATCHDOG off (nowatchdog)\n"); return; }
    if (!task_kernel_thread(watchdogd_main, "watchdogd")) vga_print("[64] WATCHDOG no memory for watchdogd\n");
    char number[24]; vga_print("[64] WATCHDOG soft-lockup threshold="); number64(threshold_ns / 1000000000ULL, number); vga_print(number);
    vga_print("s hung-task timeout="); number64(hung_ns / 1000000000ULL, number); vga_print(number); vga_print("s\n");
}
