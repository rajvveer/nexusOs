/* Lock validator of the debug kernel (stab3, wave 3; Linux lockdep in spirit, see kdebug.h).
 *
 * Every acquisition through smp.c (the big lock, the scheduler lock, spin_acquire/spin_try_acquire) is recorded in a
 * per-CPU held-lock stack (locks belong to CPUs here: everything but the big lock is released before a task switches,
 * and kernel_lock_release runs before switch_context). A lock's CLASS is
 *   - a lock inside the kernel image (every static lock: pmm_lock, cache_lock, swap_lock, serial_lock, dm_lock, ...):
 *     its own address, named after its kallsyms symbol;
 *   - a lock embedded in allocated memory (an address space's vm_lock, uACPI spinlocks): the function that acquires
 *     it ("vm@space_lock_task"), so the own-space lock (space_lock_task), another space's lock (space_lock_other) and
 *     the fault-path lock (space_fault_fast) are separate classes, like Linux subclasses.
 * Taking class B while holding class A records the edge A -> B; a new edge closing a cycle (B ->* A already known) is
 * reported as a possible circular locking dependency with the chain. Two instances of one embedded class nested are
 * allowed (another space's lock under the own one). Classes taken inside a device interrupt handler and also with
 * interrupts enabled outside one are reported (inconsistent IRQ state). lockdep_might_sleep (task_yield) reports a
 * switch away while a spinlock other than the own space lock, the scheduler lock, or interrupt context is held.
 * Reports go to the console as "[64] KDEBUG ..." lines with the held locks and a backtrace; the kernel continues. */
#include "native.h"
#include "kdebug.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

#ifdef NEXUS_DEBUG_KERNEL
#define CLASSES 512U
#define WORDS (CLASSES / 64U)
#define HELD 24U
enum { USED_IN_IRQ = 1, USED_IRQ_ON = 2, REPORTED_IRQ = 4 };
struct ld_class { uint64_t key; uint32_t acquisitions; uint8_t kind, usage, embedded, own_space; char name[48]; };
struct ld_held { const volatile void* lock; void* ip; uint16_t cls; uint8_t kind; };
struct ld_cpu { struct ld_held held[HELD]; unsigned depth, irq_depth; volatile bool busy; bool overflow_reported; };
static struct ld_class* classes; static unsigned class_count; static bool class_table_full;
static uint64_t* order;            /* order[a * WORDS + b / 64] bit b%64: b was taken while a was held */
static uint64_t* reported;         /* same layout: pairs already reported */
static uint16_t* class_hash;       /* 2048 slots: class index + 1 by key */
static uint64_t* text_starts; static unsigned text_count;   /* sorted function starts (kallsyms 't'/'T') */
static struct { uint64_t ip, start; } ip_cache[256];
static struct ld_cpu ld_cpus[MAX_CPUS];
static volatile int graph_lock;    /* raw (untracked) spinlock over classes/order */
static uint64_t edges, cycles_reported, sleep_reports, irq_reports;
extern const uint8_t kallsyms_blob[] __attribute__((weak));
extern const uint8_t kallsyms_blob_end[] __attribute__((weak));
extern uint8_t __text_start[], __bss_end[];

static void graph_acquire(void) { int free = 0; while (!__atomic_compare_exchange_n(&graph_lock, &free, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) { free = 0; __asm__ volatile("pause"); } }
static void graph_release(void) { __atomic_store_n(&graph_lock, 0, __ATOMIC_RELEASE); }
static void hex64(char* out, uint64_t v) { out[0] = '0'; out[1] = 'x'; for (int i = 0; i < 16; i++) out[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15]; out[18] = 0; }

void lockdep_init(void) {
    if (classes) return;
    /* lockdep_acquire works as soon as `classes` is set, and these allocations take pmm_lock: publish it last */
    struct ld_class* table = (void*)arena_alloc(CLASSES * sizeof(struct ld_class));
    order =(void*)arena_alloc(CLASSES * WORDS * 8); reported = (void*)arena_alloc(CLASSES * WORDS * 8);
    class_hash = (void*)arena_alloc(2048 * 2);
    const uint8_t* p = kallsyms_blob, *end = kallsyms_blob_end;
    if (p && p + 4 <= end) {
        uint32_t count; memcpy(&count, p, 4);
        text_starts = (void*)arena_alloc((uint64_t)count * 8 + 8);
        p += 4;
        for (uint32_t i = 0; text_starts && i < count && p + 10 <= end; i++) {
            uint64_t a; memcpy(&a, p, 8); uint8_t type = p[8], len = p[9]; p += 10 + len;
            a += kaslr_offset();   /* the table holds link addresses, the kernel runs slid (KASLR) */
            if ((type == 't' || type == 'T') && (!text_count || a > text_starts[text_count - 1])) text_starts[text_count++] = a;
        }
    }
    if (!table || !order || !reported || !class_hash) { vga_print("[64] KDEBUG lockdep: no memory, off\n"); return; }
    __atomic_store_n(&classes, table, __ATOMIC_RELEASE);
    vga_print("[64] KDEBUG lockdep on (lock classes, order graph, irq safety, sleep-in-atomic)\n");
}
static uint64_t function_start(uint64_t ip) {
    unsigned slot = (unsigned)(ip >> 2) & 255;
    if (ip_cache[slot].ip == ip) return ip_cache[slot].start;
    uint64_t start = ip;
    if (text_count) {
        unsigned lo = 0, hi = text_count;
        while (hi - lo > 1) { unsigned mid = (lo + hi) / 2; if (text_starts[mid] <= ip) lo = mid; else hi = mid; }
        if (text_starts[lo] <= ip) start = text_starts[lo];
    }
    ip_cache[slot].ip = ip; ip_cache[slot].start = start;
    return start;
}
/* graph_lock held */
static unsigned class_of(const volatile void* lock, unsigned kind, void* ip) {
    uint64_t address = (uint64_t)lock;
    bool embedded = !(address >= (uint64_t)__text_start && address < (uint64_t)__bss_end);
    uint64_t key = embedded ? function_start((uint64_t)ip) | 1 : address;
    unsigned h = (unsigned)((key >> 3) ^ (key >> 13)) & 2047;
    for (unsigned n = 0; n < 2048; n++, h = (h + 1) & 2047) {
        if (!class_hash[h]) break;
        if (classes[class_hash[h] - 1].key == key) return class_hash[h] - 1;
    }
    if (class_count >= CLASSES || class_hash[h]) {
        if (!class_table_full) { class_table_full = true; vga_print("[64] KDEBUG lockdep: class table full, new classes untracked\n"); }
        return CLASSES;
    }
    struct ld_class* c = &classes[class_count]; memset(c, 0, sizeof(*c));
    c->key = key; c->kind = (uint8_t)kind; c->embedded = embedded;
    char symbol[40];
    if (embedded) {
        ksym_format(key & ~1ULL, symbol, sizeof(symbol));
        char* plus = symbol; while (*plus && *plus != '+') plus++; *plus = 0;
        strcpy(c->name, "lock@"); strncpy(c->name + 5, symbol, sizeof(c->name) - 6);
        c->own_space = !strcmp(symbol, "space_lock_task");
    } else if (kind == LD_BKL) strcpy(c->name, "big_kernel_lock");
    else if (kind == LD_SCHED) strcpy(c->name, "sched_lock");
    else { ksym_format(address, symbol, sizeof(symbol)); strncpy(c->name, symbol, sizeof(c->name) - 1); }
    class_hash[h] = (uint16_t)(class_count + 1);
    return class_count++;
}
static bool edge(unsigned a, unsigned b) { return (order[a * WORDS + b / 64] >> (b % 64)) & 1; }
/* A path from `from` to `to` in the order graph; fills chain (from .. to) and returns its length, 0 if none. */
static unsigned path(unsigned from, unsigned to, uint16_t* chain, unsigned capacity) {
    static uint64_t seen[WORDS]; static uint16_t parent[CLASSES], queue[CLASSES];
    memset(seen, 0, sizeof(seen));
    unsigned head = 0, tail = 0; queue[tail++] = (uint16_t)from; seen[from / 64] |= 1ULL << (from % 64); parent[from] = (uint16_t)from;
    while (head < tail) {
        unsigned x = queue[head++];
        for (unsigned w = 0; w < WORDS; w++) {
            uint64_t bits = order[x * WORDS + w] & ~seen[w];
            while (bits) {
                unsigned y = w * 64 + (unsigned)__builtin_ctzll(bits); bits &= bits - 1;
                seen[y / 64] |= 1ULL << (y % 64); parent[y] = (uint16_t)x; queue[tail++] = (uint16_t)y;
                if (y == to) {
                    unsigned n = 0; uint16_t back[CLASSES]; for (unsigned v = to; ; v = parent[v]) { back[n++] = (uint16_t)v; if (v == from || n == CLASSES) break; }
                    unsigned k = 0; while (n && k < capacity) chain[k++] = back[--n];
                    return k;
                }
            }
        }
    }
    return 0;
}
static void say_class(const char* prefix, unsigned c) { vga_print(prefix); vga_print(c < class_count ? classes[c].name : "?"); }
void lockdep_dump_held(unsigned cpu) {
    if (cpu >= MAX_CPUS) return;
    struct ld_cpu* s = &ld_cpus[cpu]; char number[24], symbol[64], address[20];
    vga_print("[64] KDEBUG held locks on CPU#"); number64(cpu, number); vga_print(number); vga_print(" depth="); number64(s->depth, number); vga_print(number); vga_print(":\n");
    for (unsigned i = 0; i < s->depth && i < HELD; i++) {
        hex64(address, (uint64_t)s->held[i].lock); ksym_format((uint64_t)s->held[i].ip, symbol, sizeof(symbol));
        vga_print("[64] KDEBUG   #"); number64(i, number); vga_print(number); say_class(" ", s->held[i].cls);
        vga_print(" lock="); vga_print(address); vga_print(" acquired at "); vga_print(symbol); vga_print("\n");
    }
}
static void report_begin(const char* title, void* ip) {
    __atomic_or_fetch(&kernel_taint, TAINT_WARN, __ATOMIC_RELAXED);
    char symbol[64]; ksym_format((uint64_t)ip, symbol, sizeof(symbol));
    vga_print("[64] KDEBUG ======================================================\n[64] KDEBUG BUG: "); vga_print(title);
    vga_print(" at "); vga_print(symbol); vga_print(" (CPU#"); char number[24]; number64(cpu_self()->index, number); vga_print(number);
    vga_print(" pid="); number64(task_pid(), number); vga_print(number); vga_print(")\n");
}
static void report_end(void) {
    lockdep_dump_held(cpu_self()->index);
    kdebug_backtrace_here("[64] KDEBUG   ");
    vga_print("[64] KDEBUG ======================================================\n");
}
static void check_order(struct ld_cpu* s, unsigned b, void* ip) {
    for (unsigned i = 0; i < s->depth && i < HELD; i++) {
        unsigned a = s->held[i].cls;
        if (a >= CLASSES || a == b || edge(a, b)) continue;
        uint16_t chain[16]; unsigned n = path(b, a, chain, 16);
        order[a * WORDS + b / 64] |= 1ULL << (b % 64); edges++;
        if (!n || ((reported[a * WORDS + b / 64] >> (b % 64)) & 1)) continue;
        reported[a * WORDS + b / 64] |= 1ULL << (b % 64); cycles_reported++;
        graph_release();
        report_begin("possible circular locking dependency", ip);
        say_class("[64] KDEBUG   acquiring ", b); say_class(" while holding ", a); vga_print("\n[64] KDEBUG   existing order:");
        for (unsigned k = 0; k < n; k++) say_class(k ? " -> " : " ", chain[k]);
        vga_print("\n");
        report_end();
        graph_acquire();
    }
}
void lockdep_acquire(const volatile void* lock, unsigned kind, void* ip) {
    if (!classes) return;
    unsigned cpu = cpu_self()->index; struct ld_cpu* s = &ld_cpus[cpu];
    if (s->busy) return;
    s->busy = true;
    uint64_t flags; __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    graph_acquire();
    unsigned c = class_of(lock, kind & 7, ip);
    if (c < CLASSES) {
        classes[c].acquisitions++;
        uint8_t usage = s->irq_depth ? USED_IN_IRQ : (flags & 0x200) ? USED_IRQ_ON : 0;
        classes[c].usage |= usage;
        bool inconsistent = (classes[c].usage & (USED_IN_IRQ | USED_IRQ_ON)) == (USED_IN_IRQ | USED_IRQ_ON) && !(classes[c].usage & REPORTED_IRQ);
        if (inconsistent) { classes[c].usage |= REPORTED_IRQ; irq_reports++; }
        if (!(kind & LD_TRY)) check_order(s, c, ip);
        graph_release();
        if (inconsistent) {
            report_begin("inconsistent lock state (taken in a hard-IRQ handler and with interrupts enabled)", ip);
            say_class("[64] KDEBUG   class ", c); vga_print("\n"); report_end();
        }
    } else graph_release();
    if (s->depth < HELD) s->held[s->depth] = (struct ld_held){lock, ip, (uint16_t)(c < CLASSES ? c : 0xFFFF), (uint8_t)kind};
    else if (!s->overflow_reported) { s->overflow_reported = true; vga_print("[64] KDEBUG lockdep: held-lock stack overflow\n"); }
    s->depth++;
    s->busy = false;
}
void lockdep_release(const volatile void* lock, unsigned kind) {
    (void)kind;
    if (!classes) return;
    struct ld_cpu* s = &ld_cpus[cpu_self()->index];
    if (s->busy) return;
    unsigned n = s->depth < HELD ? s->depth : HELD;
    for (unsigned i = n; i--;) if (s->held[i].lock == lock) {
        for (unsigned j = i + 1; j < n; j++) s->held[j - 1] = s->held[j];
        s->depth--; return;
    }
    if (s->depth > HELD) s->depth--;   /* an entry that did not fit the stack */
}
void lockdep_irq_enter(void) { ld_cpus[cpu_self()->index].irq_depth++; }
void lockdep_irq_exit(void) { struct ld_cpu* s = &ld_cpus[cpu_self()->index]; if (s->irq_depth) s->irq_depth--; }
void lockdep_might_sleep(const char* where, void* ip) {
    if (!classes) return;
    struct ld_cpu* s = &ld_cpus[cpu_self()->index];
    if (s->busy) return;
    unsigned bad = 0, n = s->depth < HELD ? s->depth : HELD;
    for (unsigned i = 0; i < n; i++) {
        unsigned c = s->held[i].cls;
        if (s->held[i].kind == LD_BKL) continue;                 /* the big lock is dropped by task_yield */
        if (c < class_count && classes[c].own_space) continue;  /* so is the own space lock (kernel_lock_release) */
        if (function_start((uint64_t)s->held[i].ip) == (uint64_t)space_lock_task) continue;   /* kernel_space's (static) one too */
        bad++;
    }
    bool access = task_in_user_access() && !block_io_gate_shut();   /* blockio.c: only the wait behind the gate may sleep there */
    if (!bad && !s->irq_depth && !access) return;
    static uint64_t last_ip[8]; static unsigned next;
    for (unsigned i = 0; i < 8; i++) if (last_ip[i] == (uint64_t)ip) return;   /* once per call site */
    last_ip[next++ % 8] = (uint64_t)ip; sleep_reports++;
    s->busy = true;
    report_begin(s->irq_depth ? "sleeping function called from interrupt context" : bad ? "sleeping function called with a spinlock held"
                 : "a system call's handler sleeps inside a user access", ip);
    vga_print("[64] KDEBUG   in "); vga_print(where); vga_print("\n");
    s->busy = false;
    report_end();
}
/* I/O ownership (blockio.c): a task in filesystem code while another task owns the I/O path skipped a barrier (e.g.
 * an exit or a sleep inside an I/O-free system call). Task-less contexts are checked by block_io_defer. */
bool block_io_busy(void);
static uint64_t io_reports;
void kdebug_io_owned(const char* what, void* ip) {
    if (!classes || !cpu_self()->task || !block_io_busy()) return;
    struct ld_cpu* s = &ld_cpus[cpu_self()->index];
    if (s->busy) return;
    static uint64_t last_ip[8]; static unsigned next;
    for (unsigned i = 0; i < 8; i++) if (last_ip[i] == (uint64_t)ip) return;   /* once per call site */
    last_ip[next++ % 8] = (uint64_t)ip; io_reports++;
    s->busy = true;
    report_begin("filesystem code entered while another task owns the I/O path (missing block_io_barrier)", ip);
    vga_print("[64] KDEBUG   in "); vga_print(what); vga_print("\n");
    s->busy = false;
    report_end();
}
unsigned lockdep_stats_text(char* out, unsigned capacity) {
    char line[160], number[24]; unsigned length = 0; line[0] = 0;
    strcpy(line, "lockdep: classes="); number64(class_count, number); strcat(line, number);
    strcat(line, " edges="); number64(edges, number); strcat(line, number);
    strcat(line, " cycles="); number64(cycles_reported, number); strcat(line, number);
    strcat(line, " sleep_in_atomic="); number64(sleep_reports, number); strcat(line, number);
    strcat(line, " irq_inconsistent="); number64(irq_reports, number); strcat(line, number);
    strcat(line, " io_owner="); number64(io_reports, number); strcat(line, number); strcat(line, "\n");
    length = strlen(line); if (length >= capacity) length = capacity - 1;
    memcpy(out, line, length); out[length] = 0; return length;
}
#else
unsigned lockdep_stats_text(char* out, unsigned capacity) { if (capacity) out[0] = 0; return 0; }
#endif
