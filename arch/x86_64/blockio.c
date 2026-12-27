/* Disk waits without the big kernel lock.
 *
 * A task whose block request is in flight sleeps (task_sleep_uninterruptible) instead of holding the big lock in a
 * halt/poll loop: other CPUs keep running system calls meanwhile. The storage interrupt (blockdev.c) or the next
 * 1 ms tick wakes it; the driver's completion loop (nvme.c execute, ahci.c port_exec, kernel/ata.c ata_wait_status)
 * then checks its device again under the big lock, exactly as before, so timeouts, ATA recovery and the DMA rules are
 * unchanged.
 *
 * The filesystems, the page cache and the block drivers were written for the big lock alone. So the first task that
 * sleeps in a disk wait becomes the I/O owner: it keeps that role (and its partly done filesystem operation stays
 * consistent) until it next releases the big lock for any other reason -- returning to user mode, a generic sleep,
 * exiting (kernel_lock_release ends it). While another task owns the I/O path, nobody may enter filesystem or block
 * code: block_io_barrier() waits (sleeping) where a task may start such work -- system call entry for every call
 * outside the I/O-free set (syscall_io_free), resuming from a generic sleep (task_wait_channel), page faults that may
 * read a file or swap, reclaim and kswapd, the block layer's own entry points -- and contexts without a task (the
 * BSP's scheduler loop: reaping, write-back, descriptor collection) skip such work until the owner is done.
 * The owner's next system call usually comes before a waiter it woke has run (a package manager reading and writing in
 * a loop), so without an order one busy task could keep the disk for a long time. The task that owned the path last
 * therefore lets those who wait go first: once, for at most GIVE_WAY_NS.
 * A handler that reaches for user memory must not let any other handler run, not even an I/O-free one: it keeps pointers
 * (to a task, a descriptor, a socket, a ring) that only the big lock protects, and an object freed meanwhile was a hole
 * (security review, December 2026). Its accesses (accessible(), a fault inside a user copy, space_access(): kernel.c
 * page_resolve_held) therefore poll the disk with the lock held. When another task owns the I/O path the access closes a
 * gate and waits: only the owner goes on, up to its next consistent point (block_io_barrier, where it gives the path
 * up); everybody else stops at the entry of the next system call or where they come back from a sleep (block_io_gate).
 * This is rare, because a system call brings its user pages in before its handler starts (kernel.c touch_arguments).
 * I/O-free calls (process/time/signal/futex/scheduling queries, pipes, sockets, eventfd, poll/epoll, terminals, input
 * devices, timer descriptors, presenting a frame through KMS, anonymous
 * page faults) run concurrently with the sleeping owner. Request and queue state of every controller is touched only
 * by the owner and by the storage interrupt handlers, both under the big lock. */
#include "native.h"
#include "blockdev.h"
#include "swap.h"
#include "boot_info.h"
#include "../../kernel/vga.h"

void kernel_io_sleep(void* channel, uint64_t deadline);   /* kernel.c: uninterruptible, the kernel globals kept */
void kernel_io_spin(const volatile uint64_t* counter, uint64_t until, bool (*probe)(void*), void* argument);   /* kernel.c */
/* A driver's completion check that reads only memory (nvme.c: the completion queue's phase tag): the unlocked page-in
 * spin ends as soon as the device wrote the entry, without waiting for its interrupt handler to get the big lock. */
static bool (*completion_probe)(void*); static void* completion_argument;
void block_io_probe(bool (*probe)(void*), void* argument) { completion_probe = probe; completion_argument = argument; }
unsigned spin_held_count(void);                           /* smp.c */
bool fd_io_free(uint64_t fd);                                         /* kernel.c: pipe, socket, eventfd, epoll, ... */
bool fd_ioctl_io_free(uint64_t fd, uint32_t command);                 /* kernel.c: a display update */
bool fd_read_io_free(uint64_t fd);                                    /* kernel.c: I/O-free device descriptions */

static void* volatile owner;          /* cpu_self()->task of the I/O sequence in progress, NULL: none */
static volatile bool owner_sleeping;  /* the owner sleeps in a disk wait (its big-lock release keeps the role) */
static int completion_channel, barrier_channel, turn_channel;
static uint64_t sleeps, barrier_waits, skipped, spins, gate_waits;
#define GIVE_WAY_NS 500000ULL
static volatile unsigned gate;        /* handlers that wait for the owner in the middle of a user access */
static void* volatile previous;       /* the task that owned the path last, while it has not given way since */
static volatile unsigned waiting;     /* tasks inside block_io_barrier's wait */
/* Page faults (code page-in, mapped files, swap-in) wait the first millisecond of a request spinning on their CPU (no
 * switch, no wake-up latency): a latency-sensitive task (an audio player resuming playback) must not pay a sleep per
 * read (test_x64_hda pause/resume). They spin with the big lock released (kernel_io_spin) and own the I/O path meanwhile,
 * like a sleeping owner: holding the lock through every page-in serialized all CPUs behind it (Chrome's cold start spent
 * ~0.9 s of big-lock hold in page faults). Requests made by system calls (read, write, fsync, write-back) sleep at once,
 * which is what lets other CPUs run beside heavy I/O (test_x64_blockio). Only one task issues block requests at a time.
 * `blockio.faultlock` keeps the old spin with the lock held (A/B measurements). */
#define SPIN_FIRST_NS 1000000ULL
static volatile uint64_t request_start;
static volatile uint64_t completions;   /* storage interrupts (block_io_completed): ends an unlocked page-in spin */
void block_io_request_start(void) { request_start = native_clock_ns(); }
static void* volatile faulting[64];   /* tasks inside a page fault (block_io_fault), whatever CPU they resume on */
void block_io_fault(bool on) {
    void* t = cpu_self()->task; if (!t) return;
    for (unsigned i = 0; i < 64; i++) {
        if (on && !faulting[i]) { faulting[i] = t; return; }
        if (!on && faulting[i] == t) { faulting[i] = NULL; return; }
    }
}
static bool in_fault(void* t) { for (unsigned i = 0; i < 64; i++) if (faulting[i] == t) return true; return false; }
static bool enabled = true;

static inline void* self(void) { return cpu_self()->task; }
/* Sleeping is allowed with the big lock and at most this task's own address-space lock (it is dropped while the task
 * is switched out); any other spinlock would make CPUs spin, interrupts off, through the whole disk wait. */
static bool may_sleep(void) { return self() && kernel_lock_held() && spin_held_count() == (cpu_self()->vm_held ? 1u : 0u); }
bool block_io_busy(void) { void* o = owner; return o && o != self(); }
bool block_io_gate_shut(void) { return gate != 0; }   /* lockdep.c */
bool block_io_closed(void) { return gate && !task_in_user_access(); }
static bool gives_way(void) { return waiting && !owner && previous == self() && !task_in_user_access(); }
bool block_io_blocked(void) { return block_io_busy() || block_io_closed() || gives_way(); }
bool block_io_owner_self(void) { void* o = owner; return o && o == self(); }
/* Boot option test.sleep-delay=N (microseconds; --cmdline of tests/test_x64_kabi.py and test_x64_kabi3.py). What a system call
 * looked up may be gone after a sleep, but most sleeps are too short or too rare for a test program to run into that. With
 * the option every point where a handler may sleep takes a pseudo-random time of up to N longer, the big lock released: a disk
 * wait (its task stays the I/O owner, so only I/O-free calls run meanwhile, as in any disk wait), the barrier before
 * file-system work (thus the release of a last reference and what follows an explicit wait) and the return from a wait in an
 * I/O-free call. Nothing sleeps that could not sleep without it: not a user access, nobody under a spinlock, and the owner
 * of the I/O path gives it up nowhere else. */
static int delay_limit = -1; static int delay_channel; static uint64_t delay_seed = 0x2545F4914F6CDD1DULL;
static void delay(void) {
    if (delay_limit < 0) {
        uint32_t option = boot_option_number("test.sleep-delay="); delay_limit = option > 100000 ? 100000 : (int)option;
        if (delay_limit) vga_print("[64] TEST sleep-delay active\n");
    }
    if (!delay_limit || !task_in_call() || task_in_user_access() || pm_freezing() || !may_sleep()) return;
    delay_seed ^= delay_seed << 13; delay_seed ^= delay_seed >> 7; delay_seed ^= delay_seed << 17;
    kernel_io_sleep(&delay_channel, native_clock_ns() + delay_seed % ((uint64_t)delay_limit * 1000ULL) + 1);
}
void block_io_test_delay(void) { if (delay_limit) delay(); }
void block_io_barrier(void) {
    if (!may_sleep()) return;   /* callers holding other locks did their barrier before taking them (space_access) */
    if (delay_limit && !block_io_owner_self()) delay();
    if (gives_way()) { previous = NULL; kernel_io_sleep(&turn_channel, native_clock_ns() + GIVE_WAY_NS); }
    do { block_io_gate(); block_io_wait_owner(); } while (block_io_closed());
}
/* Wait while a handler is in the middle of a user access. The owner that comes here gives the I/O path up by sleeping. */
void block_io_gate(void) {
    while (block_io_closed() && may_sleep()) { barrier_waits++; kernel_io_sleep(&barrier_channel, native_clock_ns() + 1000000ULL); }
}
/* The wait alone, without giving way. The block layer's entry (blockdev.c) uses it: a filesystem or page-cache operation
 * is half done there and this task does not own the I/O path yet, so a turn given at that point let another task fill
 * the same page-cache slots (a leaked page, and two frames for one page of a shared file mapping). */
void block_io_wait_owner(void) {
    if (!may_sleep() || !block_io_busy()) return;
    bool access = task_in_user_access(); if (access) { gate++; gate_waits++; }
    waiting++;
    do { barrier_waits++; kernel_io_sleep(&barrier_channel, native_clock_ns() + 1000000ULL); } while (block_io_busy());
    if (!--waiting) task_wake_channel(&turn_channel);
    if (access && !--gate) task_wake_channel(&barrier_channel);   /* they run once this handler lets the big lock go */
}
/* A long operation (sync, write-back) is at a point where the filesystem and the page cache are consistent and no
 * pointer into them is kept: end this task's I/O sequence and let those who wait for the lock or the disk go first. */
void block_io_breathe(void) {
    if (!may_sleep()) return;
    kernel_lock_release();
    for (unsigned i = 0; i < 64; i++) __asm__ volatile("sti; pause; cli" ::: "memory");   /* a CPU spinning for the lock sees it free */
    kernel_lock_acquire();
    block_io_barrier();
}
/* One step of a completion wait in task context: sleep until a storage interrupt or the next tick. False: the caller
 * must wait the old way (no task, the big lock not held, or the switch is off). */
bool block_io_sleep(void) {
    void* t = self();
    static int mode = -1;   /* kernel option blockio.spin: the old waits with the big lock (A/B measurements) */
    if (mode < 0) { mode = !boot_option("blockio.spin"); if (!mode) vga_print("[64] BLOCKIO disk waits keep the big lock (blockio.spin)\n"); }
    if (!enabled || !mode || !may_sleep() || pm_freezing()) return false;   /* system sleep: no new sleeping owner (pm.c) */
    if (owner && owner != t) return false;   /* a missing barrier: keep the old serialized wait (never two sequences) */
    if (task_in_user_access()) return false;   /* a handler's user access: nobody else may run */
    if (in_fault(t) && native_clock_ns() - request_start < SPIN_FIRST_NS) {   /* page-in: short waits spin */
        static int unlocked = -1;
        if (unlocked < 0) unlocked = !boot_option("blockio.faultlock");
        /* A fault inside a user copy holds its address-space lock: another task of the process may take the big lock
         * for an I/O-free call and then wait for that lock (order: big lock -> vm_lock), so it spins the old way. */
        if (!unlocked || cpu_self()->vm_held) return false;
        owner = t; owner_sleeping = true; spins++;
        /* slices of at most 200 us: a polled controller (no interrupt, no completion count) is checked again soon */
        uint64_t until = native_clock_ns() + 200000ULL;
        kernel_io_spin(&completions, until < request_start + SPIN_FIRST_NS ? until : request_start + SPIN_FIRST_NS, completion_probe, completion_argument);
        owner_sleeping = false;
        return true;
    }
    owner = t; owner_sleeping = true; sleeps++;
    kernel_io_sleep(&completion_channel, native_clock_ns() + 1000000ULL);
    block_io_test_delay();
    owner_sleeping = false;
    return true;
}
void block_io_completed(void) { __atomic_fetch_add(&completions, 1, __ATOMIC_RELEASE); task_wake_channel(&completion_channel); }   /* storage interrupt handlers */
/* kernel_lock_release: a big-lock release outside a disk wait ends the owner's I/O sequence. */
void block_io_unlocking(void) {
    if (owner && owner == self() && !owner_sleeping) { previous = owner; owner = NULL; task_wake_channel(&barrier_channel); }
}
/* Contexts without a task (BSP loop polls) must not start filesystem or block work while an owner sleeps. */
bool block_io_defer(void) { if (!block_io_busy() && !gate) return false; skipped++; return true; }
void block_io_stats(uint64_t out[3]) { out[0] = sleeps; out[1] = barrier_waits; out[2] = skipped; }
const void* block_io_barrier_channel(void) { return &barrier_channel; }   /* pm.c: is pid 1 held at the barrier */
void block_io_enable(bool on) { enabled = on; }

/* System calls that never touch a filesystem, the page cache or a block device (Linux numbers). */
bool syscall_io_free(const struct registers* r) {
    switch (r->rax) {
    case 13: case 14: case 15: case 24: case 35: case 39: case 62: case 63: case 96: case 97: case 98: case 99: case 100:
    case 102: case 104: case 107: case 108: case 110: case 111: case 115: case 118: case 120: case 121: case 124:
    case 127: case 131: case 140: case 141: case 143: case 144: case 145: case 146: case 147: case 148: case 158: case 160:
    case 186: case 200: case 201: case 202: case 203: case 204: case 218: case 228: case 229: case 230: case 234: case 273:
    case 274: case 302: case 309: case 318:
        return true;   /* signals, ids, time, sleeps, scheduling, futex, limits, uname/sysinfo, getrandom, arch_prctl */
    case 61: return true;             /* wait4: what an ended child still held is released by the boot CPU, not here */
    case 247: return r->rdi != 3;     /* waitid, as wait4 (P_PIDFD looks a descriptor up: not needed here) */
    case 7: case 23: case 213: case 232: case 233: case 270: case 271: case 281: case 284: case 290: case 291:
        return true;   /* poll/select/epoll/eventfd: readiness only (regular files are always ready) */
    case 41: case 44: case 45: case 46: case 47: case 48: case 51: case 52: case 53: case 54: case 55: case 299: case 307:
        return true;   /* sockets without names (Unix-domain bind/connect resolve paths: not here) */
    case 0: case 1: case 17: case 19: case 20:
    case 286: case 287:
        return fd_io_free(r->rdi);   /* read/write/pread/readv/writev on a pipe, socket, eventfd, input/DRM/sound node, ...; timerfd_settime/gettime */
    case 16: return fd_ioctl_io_free(r->rdi, (uint32_t)r->rsi);
    case 5:
        return fd_read_io_free(r->rdi);   /* fstat of an I/O-free device description (close is not: fd_release collects
                                           * orphaned disk files, disk_orphan_collect) */
    case 72:   /* fcntl: F_DUPFD, F_GETFD/SETFD, F_GETFL/SETFL, F_DUPFD_CLOEXEC, pipe size, seals (not locks, leases, F_NOTIFY) */
        return r->rsi <= 4 || (r->rsi >= 1030 && r->rsi <= 1034);
    case 9:   /* anonymous mmap, not MAP_FIXED (that may drop a file's last mapping); reclaim takes its own barrier */
        return (r->r10 & 0x20) && !(r->r10 & 0x10) && (int64_t)r->r8 == -1;
    default:
        return false;
    }
}
