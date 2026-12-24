/* System calls without the big kernel lock (lock3b, wave 3b).
 *
 * trap64 (process.c) runs the calls below before it takes the big lock, the way private futexes already ran
 * (task_futex_fast). They read only the running task's own state, lock-free clocks, or subsystems with their own
 * locks (the CRNG's base_crng/pool spinlocks and per-CPU state, sched_lock), and they reach user memory only through
 * copy_to_user/copy_from_user with no spinlock held: a fault in such a copy is resolved by trap64's unlocked fault path
 * (space_fault_fast under the space's own lock) or, failing that, under the big lock exactly like any kernel-mode user
 * fault (page_resolve, the uaccess fixup for EFAULT). None of them touches the kernel globals that describe the BKL
 * holder's task (active_space, active_descriptors, signals_current, credentials_current, active_filesystem) and none
 * reaches filesystem or block code, so the I/O barrier (blockio.c) does not apply: they are in syscall_io_free's set.
 *
 * Seccomp: a filtered task runs a call here only when its filters return SECCOMP_RET_ALLOW (seccomp.c evaluates them
 * without the lock); any other action takes the locked path, where seccomp_enforce evaluates the same filters again.
 * Landlock checks none of these calls (landlock.c landlock_check). Ptrace has no syscall stops here.
 *
 * A call returns NOBKL_SLOW whenever something needs the lock (an uninitialized CRNG, CPU-time clocks, another
 * thread's affinity); trap64 then dispatches it the old way. After a call trap64 takes the lock only when a signal
 * may be pending or the task is exiting (native_syscall_finish, as for futexes).
 *
 * Boot option nobkl=off: every call below takes the locked path again (private futexes keep their old fast path) -
 * the A/B switch and the escape hatch. */
#include "native.h"
#include "nobkl.h"
#include "uaccess.h"
#include "boot_info.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

static int enabled = -1;
bool nobkl_enabled(void) {
    if (__builtin_expect(enabled < 0, 0)) {
        char value[8]; bool off = boot_value("nobkl", value, sizeof(value)) && (!strcmp(value, "off") || !strcmp(value, "0"));
        if (off) vga_print("[64] NOBKL off: every system call takes the big kernel lock (nobkl=off)\n");
        __atomic_store_n(&enabled, off ? 0 : 1, __ATOMIC_RELEASE);
    }
    return enabled > 0;
}
/* The other lock3b changes, each with its own switch for A/B runs and as an escape hatch: lock3b.nolazytlb (smp.c lazy
 * TLB of halted CPUs), lock3b.nowakedefer (smp.c wake IPIs after the lock section), lock3b.nobreak (kernel.c
 * kernel_lock_break), lock3b.nofutexto (timed private futex waits on the fast path); nobkl=off turns all off. Evaluated
 * once, without printing (callers hold tlb_lock or sched_lock). */
static volatile signed char features[LOCK3B_FEATURES] = {-1, -1, -1, -1};
bool lock3b_on(unsigned feature) {
    static const char* const names[LOCK3B_FEATURES] = {"lock3b.nolazytlb", "lock3b.nowakedefer", "lock3b.nobreak", "lock3b.nofutexto"};
    if (feature >= LOCK3B_FEATURES) return false;
    if (__builtin_expect(features[feature] < 0, 0)) {
        char value[8]; bool all_off = boot_value("nobkl", value, sizeof(value)) && (!strcmp(value, "off") || !strcmp(value, "0"));
        features[feature] = (signed char)(!all_off && !boot_option(names[feature]));
    }
    return features[feature] > 0;
}
static bool nobkl_call(uint64_t nr) {
    switch (nr) {
    case 9: case 10: case 28:   /* anonymous mmap, mprotect, madvise (vm_nobkl.inc) */
    case 24: case 39: case 96: case 186: case 201: case 204: case 228: case 229: case 309: case 318: return true;
    default: return false;
    }
}
bool nobkl_wanted(const struct registers* r, uint8_t seccomp_mode) {
    bool fast = nobkl_enabled();
    if (r->rax != 202 && (!fast || !nobkl_call(r->rax))) return false;
    if (!seccomp_mode) return true;
    return fast && seccomp_allows_unlocked(r);   /* (without nobkl: seccomp tasks' futexes stay on the locked path, as before) */
}

static int64_t put(uint64_t address, const void* data, uint64_t size) { return copy_to_user((void*)address, data, size) ? -14 : 0; }

int64_t syscall_nobkl(struct registers* r) {
    switch (r->rax) {
    case 9: return space_map_unlocked(r->rdi, r->rsi, r->rdx, r->r10, r->r9);   /* mmap: anonymous private, not fixed */
    case 10: return space_protect_unlocked(r->rdi, r->rsi, r->rdx);            /* mprotect: anonymous private areas */
    case 28: return space_advise_unlocked(r->rdi, r->rsi, (int64_t)(int32_t)r->rdx);   /* madvise: hints, DONTNEED/FREE (advice: an int) */
    case 39: return task_nobkl_pid(false);   /* getpid */
    case 186: return task_nobkl_pid(true);   /* gettid */
    case 24: task_sched_yield(); return 0;   /* sched_yield: sched_lock + switch, the big lock is not needed */
    case 318: return random_getrandom_unlocked(r->rdi, r->rsi, r->rdx);   /* getrandom */
    case 228: case 229: {   /* clock_gettime, clock_getres */
        uint64_t value; bool resolution = r->rax == 229;
        if (!native_clock_unlocked((uint32_t)r->rdi, &value, resolution)) return NOBKL_SLOW;   /* CPU-time clocks, invalid ids */
        if (resolution && !r->rsi) return 0;
        uint64_t ts[2] = {value / 1000000000, value % 1000000000};
        return user_range(r->rsi, 16) ? put(r->rsi, ts, 16) : -14;
    }
    case 96: {   /* gettimeofday(tv, tz): tz reads as zero (UTC) */
        uint64_t value; if (!native_clock_unlocked(0, &value, false)) return NOBKL_SLOW;
        if ((r->rdi && !user_range(r->rdi, 16)) || (r->rsi && !user_range(r->rsi, 8))) return -14;
        uint64_t tv[2] = {value / 1000000000, value % 1000000000 / 1000}, zero = 0;
        if (r->rdi && put(r->rdi, tv, 16)) return -14;
        if (r->rsi && put(r->rsi, &zero, 8)) return -14;
        return 0;
    }
    case 201: {   /* time */
        uint64_t value; if (!native_clock_unlocked(0, &value, false)) return NOBKL_SLOW;
        uint64_t seconds = value / 1000000000;
        if (r->rdi && (!user_range(r->rdi, 8) || put(r->rdi, &seconds, 8))) return -14;
        return (int64_t)seconds;
    }
    case 204: {   /* sched_getaffinity(0, size, mask): the caller's own mask; other threads take the locked path */
        if ((int32_t)r->rdi != 0) return NOBKL_SLOW;
        if ((uint32_t)r->rsi < 8 || (r->rsi & 7)) return -22;   /* (the length is an unsigned int: kabi_narrow) */
        uint64_t mask = task_nobkl_affinity();
        return user_range(r->rdx, 8) && !put(r->rdx, &mask, 8) ? 8 : -14;
    }
    case 309: {   /* getcpu(cpu, node, cache): this CPU, node 0 */
        uint32_t index = cpu_self()->index, zero = 0;
        if (r->rdi && (!user_range(r->rdi, 4) || put(r->rdi, &index, 4))) return -14;
        if (r->rsi && (!user_range(r->rsi, 4) || put(r->rsi, &zero, 4))) return -14;
        return 0;
    }
    default: return NOBKL_SLOW;
    }
}
