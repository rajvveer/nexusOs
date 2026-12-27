/* Kernel debugging and reliability aids (stab3, wave 3).
 *
 * Release build (always):
 *   watchdog.c  soft-lockup detector (per-CPU progress counters checked from timer interrupts, lock-spin timeouts in
 *               smp.c) and hung-task detector (kernel thread "watchdogd": uninterruptible sleepers > 120 s); symbolized
 *               stack traces from the embedded kallsyms table (ksym_*).
 *   crashlog.c  persistent crash log: an oops, a panic or a watchdog report is written into a reserved file on the root
 *               volume (/nexus/crash/pstore.bin, mapped to sectors at boot, written with polled I/O at panic time) and
 *               archived at the next boot as /var/log/nexus-crash/crash-*.txt (ext4) or /nexus/crash/crash-*.txt
 *               (FAT32); user-space crash reports (text, every fatal signal) and ELF core files (RLIMIT_CORE > 0).
 * Debug build (`python -I arch/x86_64/build.py build --debug`, -DNEXUS_DEBUG_KERNEL=1, frame pointers):
 *   lockdep.c   lock validator: classes for the big lock, the scheduler lock and every spinlock (static locks by
 *               address/symbol, embedded locks by their acquiring function), lock-order graph with cycle reports,
 *               hard-IRQ safety, sleeping while atomic, held-lock dumps.
 *   memdebug.c  page and slab sanitizer (poison on free, quarantine, use-after-free writes, double/invalid free,
 *               slab redzones), kmemleak-like scanner (/proc/kmemleak), refcount and list-corruption checks.
 * Every report line starts with "[64] KDEBUG " (debug checks), "[64] WATCHDOG " or "[64] CRASHLOG ". */
#ifndef NEXUS_KDEBUG_H
#define NEXUS_KDEBUG_H
#include "../../kernel/types.h"

struct registers;

/* ---- kallsyms + stack traces (watchdog.c, both builds) ---- */
bool ksym_lookup(uint64_t address, uint64_t* start, char* name, unsigned capacity);   /* function containing address */
void ksym_format(uint64_t address, char* out, unsigned capacity);                     /* "name+0x1f" or the hex address */
bool ksym_kernel_text(uint64_t address);
bool kaddr_readable(uint64_t va);                                                     /* mapped kernel page (not a guard page) */
/* Print a backtrace: the frame-pointer chain when the kernel has frame pointers (debug build), else the text addresses
 * found on the stack page(s) above rsp. `prefix` starts every line. emit(NULL) = vga_print. */
void kdebug_backtrace(const char* prefix, uint64_t rbp, uint64_t rsp, uint64_t stack_top, void (*emit)(const char*));
void kdebug_backtrace_here(const char* prefix);

/* ---- soft-lockup / hung-task watchdog (watchdog.c) ---- */
extern volatile uint32_t watchdog_progress[];   /* per CPU, bumped on the way back to user mode and per scheduler pass */
#define WATCHDOG_TOUCH(index) (watchdog_progress[(index)]++)
void watchdog_init(void);                        /* kernel64_main, after reclaim_init: boot options, watchdogd */
extern volatile bool kdebug_clock_ready;
extern volatile bool watchdog_quiet;           /* a deliberate long kernel operation (kmemleak scan): no lockup reports */        /* native_clock_ns() usable (set by watchdog_init, after time_init) */
void watchdog_tick(struct registers* r);         /* trap64: every interrupt (rate-limited inside) */
struct task;
struct hung_view { const void* task; uint64_t switches, kernel_rsp, stack_top; uint32_t pid; char comm[16]; };
unsigned task_hung_view(struct hung_view* out, unsigned capacity);   /* process.c: uninterruptible sleepers (big lock) */
void task_describe(const struct task* t, uint32_t* pid, char* comm);  /* process.c: pid + name (comm[16]) */
bool task_dump_all(char* out, unsigned capacity);   /* process.c: SysRq-t text; true: init gone, tasks left (big lock) */
/* smp.c spin loops: call every few thousand spins; returns after reporting once per episode. */
void watchdog_spin(uint64_t* since_tsc, const volatile void* lock, int holder, const char* what);
extern volatile bool crash_stop_cpus;            /* a CPU is writing a panic record: the others park (crashlog.c) */
void crash_park(void) __attribute__((noreturn));
extern volatile unsigned crash_cpu;             /* the CPU writing it (never parks itself: a fault in the writer) */
#define CRASH_PARK_CHECK() do { if (__builtin_expect(crash_stop_cpus, 0) && cpu_self()->index != crash_cpu) crash_park(); } while (0)

/* ---- persistent crash log (crashlog.c) ---- */
void crashlog_panic(const char* why, uint64_t rip, uint64_t rsp, uint64_t rbp);   /* kernel.c panic(): record + disk */
void crashlog_oops(const char* what, const struct registers* r);                   /* kguard-contained oops / watchdog */
void crashlog_event(const char* kind, const char* text);                           /* a non-fatal report (watchdog) */
void crashlog_boot(void);                                    /* kernel.c, root mounted (before init): map + archive */
/* signal.c deliver(): a default-action fatal signal; returns 0x80 when a core file was written (wait status). */
unsigned crashlog_user_signal(struct registers* r, unsigned number, int code, uint64_t address);
extern volatile uint32_t kernel_taint;           /* Linux taint flags: 128 D (oops), 512 W (warning), 16384 L (soft lockup) */
#define TAINT_DIE 128U
#define TAINT_WARN 512U
#define TAINT_SOFTLOCKUP 16384U
extern volatile bool block_poll_only;            /* blockdev.c/kernel.c: disk waits poll (panic-time writes) */
unsigned kmsg_tail_text(char* out, unsigned capacity);       /* kmsg.c: the newest records, oldest first */

/* ---- test triggers (boot option stab.probe; kernel.c native_dispatch 0x6B10..0x6B1F) ---- */
int64_t stab_probe(uint64_t call, uint64_t a1, uint64_t a2);

#ifdef NEXUS_DEBUG_KERNEL
/* ---- lockdep (lockdep.c) ---- */
enum { LD_SPIN = 0, LD_BKL = 1, LD_SCHED = 2, LD_TRY = 8 };
void lockdep_acquire(const volatile void* lock, unsigned kind, void* ip);
void lockdep_release(const volatile void* lock, unsigned kind);
void lockdep_might_sleep(const char* where, void* ip);
void lockdep_irq_enter(void);
void lockdep_irq_exit(void);
void lockdep_init(void);
void lockdep_dump_held(unsigned cpu);
#define LOCKDEP_ACQUIRE(lock, kind) lockdep_acquire((lock), (kind), __builtin_return_address(0))
#define LOCKDEP_RELEASE(lock, kind) lockdep_release((lock), (kind))
#define LOCKDEP_MIGHT_SLEEP(where) lockdep_might_sleep((where), __builtin_return_address(0))
#define LOCKDEP_IRQ_ENTER() lockdep_irq_enter()
#define LOCKDEP_IRQ_EXIT() lockdep_irq_exit()
/* blockio.c rule: filesystem/orphan code only after block_io_barrier() -- never while another task sleeps in a disk wait
 * as the I/O owner (its filesystem operation is half done). Placed at the ext4 metadata cache and the orphan list. */
void kdebug_io_owned(const char* what, void* ip);
#define KDEBUG_IO_OWNED(what) kdebug_io_owned((what), __builtin_return_address(0))
/* ---- page/slab sanitizer + kmemleak (memdebug.c) ---- */
#define PAGE_QUARANTINED 0xFFFFFFF0U   /* memory.c references[] value of a freed page held in the quarantine */
void memdebug_init(void);                                    /* memory.c, end of memory_init */
void memdebug_pages_alloc(uint64_t physical, uint64_t pages);   /* zone_alloc, before zeroing (pmm_lock dropped) */
void memdebug_track(uint64_t physical, uint64_t bytes, unsigned kind, void* ip, void* frame);   /* 1 kernel VA, 2 frame */
bool memdebug_page_freed(uint64_t physical, void* ip);      /* page_free: refcount 0 (pmm_lock held) -> quarantined */
void memdebug_page_misuse(uint64_t address, uint32_t references, void* ip) __attribute__((noreturn));
void memdebug_unquarantine(uint64_t physical);              /* memory.c (pmm_lock held): give one page back */
unsigned memdebug_quarantine_drain(void);                    /* zone_alloc failure (pmm_lock held): release every quarantined page */
void memdebug_forget_poison(void);                           /* after a hibernation restore (pmm_lock held): free pages' poison unknown */
bool memdebug_claim(uint64_t physical);                     /* memory_page_claim of a quarantined page */
void memdebug_kslab_page(void* page, void* slab);
struct kslab_scan_view { void* page; unsigned slot_bytes, capacity, header; const uint64_t* bitmap; uint64_t* marks; uint64_t* white;
                         const uint64_t* (*ips)(const void* page, unsigned index); };
bool kslab_debug_view(void* page, struct kslab_scan_view* view);   /* kslab.c: geometry + kmemleak marks of a slab page */
void memdebug_kmemleak_scan(bool report);
void memdebug_mark(void);                       /* kernel.c run_file_args checkpoint */
void memdebug_report_since_mark(void);          /* before its ownership-leak panic: still-held pages by site */
void memdebug_refcount(const char* what, uint64_t value, uint64_t limit, void* ip);
#define KDEBUG_REFCOUNT(what, value, limit) memdebug_refcount((what), (value), (limit), __builtin_return_address(0))
#define MEMDEBUG_TRACK(physical, bytes, kind) memdebug_track((physical), (bytes), (kind), __builtin_return_address(0), __builtin_frame_address(0))
void memdebug_list_bad(const char* what, const void* entry, const void* next, const void* prev, void* ip) __attribute__((noreturn));
/* Linux CONFIG_DEBUG_LIST: a doubly linked entry's neighbours must point back at it. */
#define KDEBUG_LIST_CHECK(what, entry, NEXT, PREV) do { \
    if (((entry)->NEXT && (entry)->NEXT->PREV != (entry)) || ((entry)->PREV && (entry)->PREV->NEXT != (entry))) \
        memdebug_list_bad((what), (entry), (entry)->NEXT, (entry)->PREV, __builtin_return_address(0)); } while (0)
#else
#define LOCKDEP_ACQUIRE(lock, kind) ((void)0)
#define LOCKDEP_RELEASE(lock, kind) ((void)0)
#define LOCKDEP_MIGHT_SLEEP(where) ((void)0)
#define LOCKDEP_IRQ_ENTER() ((void)0)
#define LOCKDEP_IRQ_EXIT() ((void)0)
#define KDEBUG_IO_OWNED(what) ((void)0)
#define KDEBUG_REFCOUNT(what, value, limit) ((void)0)
#define MEMDEBUG_TRACK(physical, bytes, kind) ((void)0)
#define KDEBUG_LIST_CHECK(what, entry, NEXT, PREV) ((void)0)
#endif
#endif
