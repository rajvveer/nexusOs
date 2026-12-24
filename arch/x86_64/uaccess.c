/* User-memory access support (uaccess.h): the exception table of user copies, SMAP violation classification and
 * user string copies. The copy loop itself is uaccess.asm. */
#include "native.h"
#include "../../kernel/vga.h"

extern const uint64_t uaccess_ex_table[], uaccess_ex_table_end[];
uint64_t uaccess_fixups;   /* user copies that faulted and were fixed up (reported by hardening_report users) */

/* A kernel-mode #PF/#GP at a registered user-copy instruction: resume at its fixup with RFLAGS.AC clear, so the copy
 * returns the bytes it did not move. False for any other instruction (a real kernel fault). */
bool uaccess_fixup(struct registers* r) {
    if (USER_MODE(r)) return false;
    for (const uint64_t* e = uaccess_ex_table; e + 1 < uaccess_ex_table_end; e += 2) {
        if (r->rip != e[0]) continue;
        r->rip = e[1]; r->flags &= ~(1ULL << 18);
        __atomic_fetch_add(&uaccess_fixups, 1, __ATOMIC_RELAXED);
        return true;
    }
    return false;
}

#ifdef NEXUS_DEBUG_KERNEL
/* A user copy to or from an address outside the program's half: a system call that does not check its arguments first, or
 * kernel code that uses these functions on a buffer of its own. */
__attribute__((noinline)) bool uaccess_refused(uint64_t user) {
    static unsigned told; char text[] = "0000000000000000\n"; uint64_t caller = (uint64_t)__builtin_return_address(0) - kaslr_info.slide;
    for (unsigned i = 16; i--; caller >>= 4) text[i] = "0123456789ABCDEF"[caller & 15];
    if (told++ < 64) { vga_print("[64] KDEBUG user copy refused, not a user address; caller "); vga_print(text); }
    (void)user; return false;
}
#endif
/* Linux fault.c: with SMAP on, a ring-0 access to a user address while RFLAGS.AC is clear is a kernel bug, whatever
 * the page state - it must not be "resolved" (the access would fault again forever on a present page). */
bool uaccess_smap_violation(const struct registers* r, uint64_t address) {
    return smap_enabled && !USER_MODE(r) && !(r->flags & (1ULL << 18)) && user_range(address, 1);
}

/* Hardened usercopy (Linux CONFIG_HARDENED_USERCOPY, the checks that need no allocator metadata), before every
 * copy_to_user/copy_from_user: the kernel side may be no larger than INT_MAX, may not wrap, is never kernel text when
 * copied out, and an object on the running task's kernel stack
 * must lie inside that stack (not its guard page, not beyond its top). A violation copies nothing (the caller sees a
 * fault: EFAULT) and is logged. Boot option `hardened_usercopy=off` disables it (cost: tests/test_x64_audit.py). */
extern uint8_t __text_start[], __text_end[];
#define TASK_STACK_BYTES (17 * 4096ULL)   /* process.c STACK_BYTES: the guard page + 16 pages (the probe's oversize) */
bool hardened_usercopy = true;
uint64_t usercopy_blocked;
bool usercopy_check(const void* kernel, uint64_t n, bool to_user) {
    uint64_t a = (uint64_t)kernel; const char* why = NULL;
    if (!hardened_usercopy) return true;
    if (n > 0x7FFFFFFFULL || a + n < a) why = "size";
    else if (to_user && a < (uint64_t)__text_end && a + n > (uint64_t)__text_start) why = "kernel text";
    else {
        bool task_kernel_stack(uint64_t* base, uint64_t* top);   /* process.c: the running task's allocation (guard page first) */
        uint64_t base, top;
        if (task_kernel_stack(&base, &top) && ((a >= base && a < top && a + n > top) || (a < base + 4096 && a + n > base))) why = "beyond the task stack";
    }
    if (!why) return true;
    if (__atomic_fetch_add(&usercopy_blocked, 1, __ATOMIC_RELAXED) < 32) {
        char text[24]; vga_print("[64] USERCOPY blocked: "); vga_print(why); vga_print(to_user ? " (to user) bytes=" : " (from user) bytes=");
        number64(n, text); vga_print(text); vga_print("\n");   /* no kernel address in the log (kptr hygiene) */
    }
    return false;
}
/* kguard.probe test trigger (syscall 0x6B03, tests/test_x64_audit.py): 0 copy kernel text out, 1 a stack buffer with a
 * length past the stack top, 2 a legitimate stack copy. Returns the bytes NOT copied (0 = copied). */
int64_t usercopy_probe(uint64_t mode, uint64_t user) {
    extern bool kguard_probe_armed;
    if (!kguard_probe_armed || mode > 2 || !accessible(user, 64, true)) return -38;
    uint8_t local[64]; for (unsigned i = 0; i < sizeof(local); i++) local[i] = (uint8_t)i;
    if (mode == 0) return (int64_t)copy_to_user((void*)user, (const void*)__text_start, 64);
    if (mode == 1) return (int64_t)copy_to_user((void*)user, local, 64 + TASK_STACK_BYTES);
    return (int64_t)copy_to_user((void*)user, local, 64);
}
/* Copy a NUL-terminated user string into out[capacity]: page by page, each page validated (and faulted in) before
 * it is read, so a string that ends just before an unmapped page is fine. Returns its length without the NUL, -14
 * (EFAULT) when a byte before the NUL is not readable, -36 (ENAMETOOLONG) when capacity bytes hold no NUL. */
int64_t strncpy_from_user(char* out, uint64_t address, uint64_t capacity) {
    uint64_t done = 0;
    while (done < capacity) {
        if (address > ~0ULL - done) return -14;
        uint64_t at = address + done, part = 4096 - (at & 4095);
        if (part > capacity - done) part = capacity - done;
        if (!accessible(at, part, false)) return -14;
        if (copy_from_user(out + done, (const void*)at, part)) return -14;
        for (uint64_t i = 0; i < part; i++) if (!out[done + i]) return (int64_t)(done + i);
        done += part;
    }
    return -36;
}

/* Random bytes from the kernel CRNG (random.c) generated in a kernel buffer, then copied out (the caller validated the
 * range; getrandom and /dev/[u]random use random.c directly). Returns length or -14. */
int64_t native_random_user(uint64_t address, uint64_t length) {
    uint8_t chunk[256];
    for (uint64_t done = 0; done < length;) {
        uint64_t part = length - done < sizeof(chunk) ? length - done : sizeof(chunk);
        native_random(chunk, part);
        if (copy_to_user((void*)(address + done), chunk, part)) return done ? (int64_t)done : -14;
        done += part;
    }
    __builtin_memset(chunk, 0, sizeof(chunk));
    return (int64_t)length;
}
