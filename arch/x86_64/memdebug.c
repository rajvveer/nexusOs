/* Page and slab sanitizer + kmemleak of the debug kernel (stab3, wave 3; see kdebug.h).
 *
 * Pages (memory.c hooks): every managed frame has a 32-byte record (allocation site: two return addresses, free site,
 * time, kind, extent). A page whose last reference goes is filled with 0x6b and held in a quarantine of up to 1024
 * pages (64 when free memory runs low) instead of going back to the pool: memory.c marks it PAGE_QUARANTINED and counts
 * it as free (memory_used_pages() and the boot self-tests' baselines are unchanged). When it leaves the quarantine and
 * again when it is next allocated the poison is verified: a difference is a use-after-free WRITE, reported with the
 * allocation and free sites. Retaining, freeing or counting references of a free or quarantined page (double free,
 * use after free of the reference) is reported and panics (the release kernel panics there too, without details).
 * Slabs (kslab.c): see its debug layout (redzones, quarantine, double/invalid free); reports come through here.
 * kmemleak: kernel allocations (page_alloc/arena_alloc/dma32_alloc, kslab/kalloc objects) are scanned from the roots
 * (kernel .data/.bss, page tables, everything reachable from them: task structs, kernel stacks, ...) for pointers
 * (direct-map or physical addresses, a pointer to the end of an object counts); objects found unreferenced in two
 * scans in a row and older than 10 s are reported. /proc/kmemleak scans when read from offset 0; watchdogd scans
 * every 10 minutes and prints "[64] KMEMLEAK ..." lines. */
#include "native.h"
#include "kdebug.h"
#include "../../kernel/string.h"
#include "../../kernel/vga.h"

#ifdef NEXUS_DEBUG_KERNEL
#define PAGE 4096ULL
#define POISON 0x6B
enum { FREE_CLEAN = 0, ALLOCATED = 1, QUARANTINED = 2, POISONED = 3 };
enum { KIND_NONE = 0, KIND_KERNEL = 1, KIND_FRAME = 2, KIND_SLAB = 3, KIND_TAIL = 0x10, SCAN_GRAY = 0x20, SCAN_BLACK = 0x40, PREV_WHITE = 0x80 };
struct frame_meta { uint64_t ip0, ip1, free_ip; uint32_t when; uint16_t span; uint8_t state, kind; };
_Static_assert(sizeof(struct frame_meta) == 32, "frame meta size");
static struct frame_meta* meta; static uint64_t meta_slots;
int64_t memory_frame_slot(uint64_t address, uint32_t* references);
uint64_t memory_slot_frame(uint64_t slot);
uint64_t memory_frame_slots(void);
uint64_t memory_free_pages(void);
void memory_debug_unquarantine(uint64_t physical);
extern uint8_t __rodata_end[], __bss_end[];
#define QUARANTINE 1024U
static uint64_t quarantine[QUARANTINE]; static unsigned q_head, q_count;
static uint64_t poison_faults, double_frees, leak_objects, scans, drains;
static uint64_t* stack; static unsigned stack_count, stack_capacity; static bool stack_overflowed;
static char* report_text; static unsigned report_length;
#define REPORT_BYTES (64 * 1024U)

static uint32_t milliseconds(void) { return kdebug_clock_ready ? (uint32_t)(native_clock_ns() / 1000000ULL) : 0; }
static uint32_t seconds(void) { return milliseconds() / 1000; }
static struct frame_meta* meta_of(uint64_t physical, uint32_t* references) {
    if (!meta) return NULL;
    int64_t slot = memory_frame_slot(physical & ~(PAGE - 1), references);
    return slot >= 0 && (uint64_t)slot < meta_slots ? &meta[slot] : NULL;
}
static void say_hex(uint64_t v) { char t[20]; t[0] = '0'; t[1] = 'x'; for (int i = 0; i < 16; i++) t[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15]; t[18] = 0; vga_print(t); }
static void say_sym(const char* label, uint64_t ip) { char s[112]; ksym_format(ip, s, sizeof(s)); vga_print(label); vga_print(s); }
static void say_number(uint64_t v) { char t[24]; number64(v, t); vga_print(t); }
static void say_sites(const struct frame_meta* m) {
    if (!m) return;
    say_sym("[64] KDEBUG   allocated at ", m->ip0); say_sym(" <- ", m->ip1);
    if (m->free_ip) say_sym("\n[64] KDEBUG   freed at ", m->free_ip);
    vga_print("\n");
}
void memdebug_init(void) {
    meta_slots = memory_frame_slots();
    meta = (void*)arena_alloc(meta_slots * sizeof(struct frame_meta));
    if (!meta) { vga_print("[64] KDEBUG memdebug: no memory, sanitizer off\n"); return; }
    memset(meta, 0, meta_slots * sizeof(struct frame_meta));
    lockdep_init();
    /* kmemleak's work stack and report buffer now, before the boot self-tests take their page baselines */
    stack_capacity = 131072; stack = (void*)arena_alloc(stack_capacity * 8ULL); report_text = (void*)arena_alloc(REPORT_BYTES);
    vga_print("[64] KDEBUG debug kernel: page/slab sanitizer (poison, quarantine, redzones), kmemleak, list/refcount checks\n");
}
static bool poison_intact(const uint8_t* page, unsigned* offset) {
    const uint64_t* words = (const uint64_t*)page;
    for (unsigned i = 0; i < PAGE / 8; i++) if (words[i] != 0x6B6B6B6B6B6B6B6BULL) {
        unsigned k = i * 8; while (page[k] == POISON) k++;
        *offset = k; return false;
    }
    return true;
}
static void report_poison(uint64_t physical, const struct frame_meta* m, unsigned offset, const char* when) {
    __atomic_or_fetch(&kernel_taint, TAINT_WARN, __ATOMIC_RELAXED);
    const uint8_t* page = phys_to_virt(physical);
    poison_faults++;
    vga_print("[64] KDEBUG ======================================================\n[64] KDEBUG BUG: use-after-free write: freed page ");
    say_hex((uint64_t)phys_to_virt(physical)); vga_print(" modified at offset "); say_number(offset); vga_print(" (found "); vga_print(when); vga_print(")\n");
    vga_print("[64] KDEBUG   bytes:"); for (unsigned i = offset & ~15U; i < (offset & ~15U) + 32 && i < PAGE; i++) { char h[4] = {' ', "0123456789abcdef"[page[i] >> 4], "0123456789abcdef"[page[i] & 15], 0}; vga_print(h); }
    vga_print("\n"); say_sites(m);
    vga_print("[64] KDEBUG ======================================================\n");
}
void memdebug_pages_alloc(uint64_t physical, uint64_t pages) {
    if (!meta) return;
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t frame = physical + i * PAGE; struct frame_meta* m = meta_of(frame, NULL); if (!m) continue;
        unsigned offset;
        if (m->state == POISONED && !poison_intact(phys_to_virt(frame), &offset)) report_poison(frame, m, offset, "when it was allocated again");
        m->state = ALLOCATED; m->kind = KIND_NONE; m->span = 0; m->free_ip = 0; m->when = milliseconds(); m->ip0 = m->ip1 = 0;
    }
}
void memdebug_track(uint64_t physical, uint64_t bytes, unsigned kind, void* ip0, void* frame) {
    if (!meta || !physical) return;
    /* the allocator's caller's caller: [caller rbp + 8] through the frame-pointer chain (debug build) */
    uint64_t caller_frame = frame ? *(uint64_t*)frame : 0;
    void* ip1 = caller_frame >= 0xFFFF800000000000ULL && !(caller_frame & 7) ? (void*)((uint64_t*)caller_frame)[1] : NULL;
    uint64_t pages = (bytes + PAGE - 1) / PAGE;
    for (uint64_t i = 0; i < pages; i++) {
        struct frame_meta* m = meta_of(physical + i * PAGE, NULL); if (!m) continue;
        m->ip0 = (uint64_t)ip0; m->ip1 = (uint64_t)ip1;
        m->kind = (uint8_t)(i ? (kind | KIND_TAIL) : kind); m->span = (uint16_t)(i ? (i > 0xFFFF ? 0xFFFF : i) : (pages > 0xFFFF ? 0xFFFF : pages));
    }
}
/* kernel.c run_file_args: a checkpoint, and the pages allocated after it that are still held, by allocation site
 * (printed before the "process allocation ownership leak" panic; kind: 1 kernel, 2 frame, 3 slab, 4 user). */
static uint32_t mark_ms;
void memdebug_mark(void) { mark_ms = milliseconds(); }
void memdebug_report_since_mark(void) {
    if (!meta) return;
    struct { uint64_t ip0, ip1; unsigned pages; uint8_t kind; } sites[24]; unsigned count = 0; uint64_t total = 0;
    for (uint64_t s = 0; s < meta_slots; s++) {
        const struct frame_meta* m = &meta[s];
        if (m->state != ALLOCATED || m->when < mark_ms) continue;
        uint32_t refs; if (memory_frame_slot(memory_slot_frame(s), &refs) < 0 || !refs || refs == PAGE_QUARANTINED) continue;
        if (total++ < 4) {   /* the first ones: references and content (which file or buffer it is) */
            uint64_t frame = memory_slot_frame(s); const uint8_t* page = phys_to_virt(frame);
            vga_print("[64] KDEBUG   page "); say_hex(frame); vga_print(" refs "); say_number(refs); vga_print(" age ms "); say_number(milliseconds() - m->when); vga_print(" bytes:");
            for (unsigned b = 0; b < 32; b++) { char h[4] = {' ', "0123456789abcdef"[page[b] >> 4], "0123456789abcdef"[page[b] & 15], 0}; vga_print(h); }
            vga_print("\n");
        }
        unsigned i = 0; while (i < count && (sites[i].ip0 != m->ip0 || sites[i].ip1 != m->ip1)) i++;
        if (i == count) { if (count == 24) continue; sites[count].ip0 = m->ip0; sites[count].ip1 = m->ip1; sites[count].pages = 0; sites[count].kind = m->kind & 0x0F; count++; }
        sites[i].pages++;
    }
    vga_print("[64] KDEBUG pages allocated since the checkpoint and still held: "); say_number(total); vga_print("\n");
    for (unsigned i = 0; i < count; i++) {
        vga_print("[64] KDEBUG   "); say_number(sites[i].pages); vga_print(" pages kind "); say_number(sites[i].kind);
        say_sym(" at ", sites[i].ip0); say_sym(" <- ", sites[i].ip1); vga_print("\n");
    }
}
void memdebug_kslab_page(void* page, void* slab) {
    (void)slab;
    struct frame_meta* m = meta_of(virt_to_phys(page), NULL); if (m) { m->kind = KIND_SLAB; m->span = 1; }
}
/* pmm_lock held: the page's last reference went. Poison it and hold it back; release the oldest beyond the limit. */
bool memdebug_page_freed(uint64_t physical, void* ip) {
    struct frame_meta* m = meta_of(physical, NULL);
    if (!m) return false;
    m->state = QUARANTINED; m->free_ip = (uint64_t)ip;
    memset(phys_to_virt(physical), POISON, PAGE);
    unsigned limit = memory_free_pages() < 16384 ? 64 : QUARANTINE;
    while (q_count >= limit) {
        uint64_t old = quarantine[(q_head + QUARANTINE - q_count) % QUARANTINE]; q_count--;
        if (!old) continue;   /* claimed (hibernation restore) */
        struct frame_meta* o = meta_of(old, NULL); unsigned offset;
        if (o && !poison_intact(phys_to_virt(old), &offset)) report_poison(old, o, offset, "when it left the quarantine");
        if (o) o->state = POISONED;
        memory_debug_unquarantine(old);
    }
    quarantine[q_head] = physical; q_head = (q_head + 1) % QUARANTINE; q_count++;
    return true;
}
unsigned memdebug_quarantine_drain(void) {
    unsigned released = 0;
    while (q_count) {
        uint64_t old = quarantine[(q_head + QUARANTINE - q_count) % QUARANTINE]; q_count--;
        if (!old) continue;
        struct frame_meta* o = meta_of(old, NULL); unsigned offset;
        if (o && !poison_intact(phys_to_virt(old), &offset)) report_poison(old, o, offset, "when it left the quarantine");
        if (o) o->state = POISONED;
        memory_debug_unquarantine(old); released++;
    }
    if (released) drains++;
    return released;
}
/* After a hibernation restore (pm.c via memory.c, pmm_lock held): free pages were not in the image, their content is
 * whatever the restoring kernel left, so their poison is unknown - forget it; quarantined pages go back unchecked.
 * (Otherwise every reuse of such a page reported a use-after-free write: test_x64_suspend hibernate-*-again.) */
void memdebug_forget_poison(void) {
    if (!meta) return;
    while (q_count) {
        uint64_t old = quarantine[(q_head + QUARANTINE - q_count) % QUARANTINE]; q_count--;
        if (!old) continue;
        struct frame_meta* o = meta_of(old, NULL); if (o) o->state = FREE_CLEAN;
        memory_debug_unquarantine(old);
    }
    for (uint64_t s = 0; s < meta_slots; s++) if (meta[s].state == POISONED) meta[s].state = FREE_CLEAN;
}
bool memdebug_claim(uint64_t physical) {
    for (unsigned i = 0; i < QUARANTINE; i++) if (quarantine[i] == physical) {
        quarantine[i] = 0; struct frame_meta* m = meta_of(physical, NULL); if (m) m->state = ALLOCATED; return true;
    }
    return false;
}
void memdebug_page_misuse(uint64_t address, uint32_t references, void* ip) {
    uint64_t physical = address >= DIRECT_MAP_BASE ? address - DIRECT_MAP_BASE : address;
    double_frees++;
    vga_print("[64] KDEBUG ======================================================\n[64] KDEBUG BUG: ");
    vga_print(references == PAGE_QUARANTINED ? "double free / use after free of page " : "operation on a free page ");
    say_hex(address); say_sym(" by ", (uint64_t)ip); vga_print("\n");
    say_sites(meta_of(physical, NULL));
    kdebug_backtrace_here("[64] KDEBUG   ");
    vga_print("[64] KDEBUG ======================================================\n");
    panic("[64] KERNEL_FAULT KDEBUG page misuse (double free or use after free)");
}
void memdebug_refcount(const char* what, uint64_t value, uint64_t limit, void* ip) {
    if (value && value < limit) return;
    vga_print("[64] KDEBUG BUG: refcount "); vga_print(value ? "saturated: " : "underflow (use after free): "); vga_print(what);
    say_sym(" at ", (uint64_t)ip); vga_print("\n"); kdebug_backtrace_here("[64] KDEBUG   ");
}
void memdebug_list_bad(const char* what, const void* entry, const void* next, const void* prev, void* ip) {
    vga_print("[64] KDEBUG BUG: list corruption in "); vga_print(what); vga_print(": entry "); say_hex((uint64_t)entry);
    vga_print(" next "); say_hex((uint64_t)next); vga_print(" prev "); say_hex((uint64_t)prev); say_sym(" at ", (uint64_t)ip); vga_print("\n");
    kdebug_backtrace_here("[64] KDEBUG   ");
    panic("[64] KERNEL_FAULT KDEBUG list corruption");
}
/* Slab reports (kslab.c debug layout). */
void memdebug_slab_report(const char* what, const void* object, unsigned size, uint64_t alloc_ip, void* ip) {
    __atomic_or_fetch(&kernel_taint, TAINT_WARN, __ATOMIC_RELAXED);
    vga_print("[64] KDEBUG ======================================================\n[64] KDEBUG BUG: slab "); vga_print(what);
    vga_print(" object "); say_hex((uint64_t)object); vga_print(" size "); say_number(size); vga_print("\n");
    if (alloc_ip) say_sym("[64] KDEBUG   allocated at ", alloc_ip), vga_print("\n");
    if (ip) say_sym("[64] KDEBUG   detected at ", (uint64_t)ip), vga_print("\n");
    kdebug_backtrace_here("[64] KDEBUG   ");
    vga_print("[64] KDEBUG ======================================================\n");
    poison_faults++;
}

/* ---- kmemleak ---- */
static void report_add(const char* s) {
    if (!report_text) return;
    unsigned n = strlen(s); if (n > REPORT_BYTES - 1 - report_length) n = REPORT_BYTES - 1 - report_length;
    memcpy(report_text + report_length, s, n); report_length += n; report_text[report_length] = 0;
}
static bool page_present(uint64_t va) {   /* direct-map page present (kernel stacks have non-present guard pages) */
    uint64_t cr3; __asm__ volatile("mov %%cr3,%0" : "=r"(cr3));
    uint64_t* table = phys_to_virt(cr3 & 0x000FFFFFFFFFF000ULL);
    for (unsigned shift = 39; ; shift -= 9) {
        uint64_t e = table[(va >> shift) & 511];
        if (!(e & 1)) return false;
        if (shift == 12 || (e & 0x80)) return true;
        table = phys_to_virt(e & 0x000FFFFFFFFFF000ULL);
    }
}
static void push(uint64_t entry) { if (stack_count < stack_capacity) stack[stack_count++] = entry; else stack_overflowed = true; }
/* A candidate pointer: mark the object it lands in gray. */
static void reference(uint64_t value) {
    uint64_t physical;
    if (value >= DIRECT_MAP_BASE && value < DIRECT_MAP_BASE + (1ULL << 46)) physical = value - DIRECT_MAP_BASE;
    else if (value >= 0x1000000 && value < (1ULL << 46)) physical = value & 0x000FFFFFFFFFF000ULL;
    else return;
    uint32_t refs; struct frame_meta* m = meta_of(physical, &refs);
    if (!m || !refs || refs == PAGE_QUARANTINED || m->state != ALLOCATED) return;
    unsigned kind = m->kind & 0x0F;
    if (kind == KIND_SLAB) {
        struct kslab_scan_view view; void* page = phys_to_virt(physical & ~(PAGE - 1));
        if (!kslab_debug_view(page, &view)) return;
        uint64_t offset = (physical & (PAGE - 1));
        if (offset < view.header) return;
        unsigned index = (unsigned)((offset - view.header) / view.slot_bytes);
        if (index >= view.capacity || !((view.bitmap[index / 64] >> (index % 64)) & 1) || ((view.marks[index / 64] >> (index % 64)) & 1)) return;
        view.marks[index / 64] |= 1ULL << (index % 64);
        push((physical & ~(PAGE - 1)) | index | (1ULL << 63));
        return;
    }
    if (kind != KIND_KERNEL) return;
    struct frame_meta* head = m; uint64_t head_physical = physical & ~(PAGE - 1);
    if (m->kind & KIND_TAIL) { head_physical -= (uint64_t)m->span * PAGE; head = meta_of(head_physical, NULL); if (!head) return; }
    if (head->kind & (SCAN_GRAY | SCAN_BLACK)) return;
    head->kind |= SCAN_GRAY; push(head_physical);
}
static void scan_range(uint64_t begin, uint64_t end) {
    for (uint64_t at = begin & ~7ULL; at + 8 <= end; at += 8) {
        if (!(at & (PAGE - 1)) && !page_present(at)) { at += PAGE - 8; continue; }
        uint64_t value = *(volatile uint64_t*)at;
        reference(value);
        if (value && !(value & (PAGE - 1))) reference(value - 1);   /* one past the end: stack tops, buffer ends */
    }
}
static void scan_object(uint64_t entry) {
    if (entry >> 63) {
        struct kslab_scan_view view; uint64_t physical = entry & 0x000FFFFFFFFFF000ULL; unsigned index = (unsigned)(entry & 0xFFF);
        if (!kslab_debug_view(phys_to_virt(physical), &view)) return;
        uint64_t object = (uint64_t)phys_to_virt(physical) + view.header + (uint64_t)index * view.slot_bytes;
        scan_range(object, object + view.slot_bytes);
        return;
    }
    struct frame_meta* m = meta_of(entry, NULL); if (!m) return;
    m->kind = (uint8_t)((m->kind & ~SCAN_GRAY) | SCAN_BLACK);
    uint64_t va = (uint64_t)phys_to_virt(entry), pages = m->span ? m->span : 1;
    scan_range(va, va + pages * PAGE);
}
static unsigned reported_now;
static void leak_line(uint64_t va, uint64_t bytes, uint64_t ip0, uint64_t ip1, uint32_t age) {
    leak_objects++; __atomic_or_fetch(&kernel_taint, TAINT_WARN, __ATOMIC_RELAXED);
    if (reported_now++ >= 64) return;
    char line[320], s0[112], s1[112], number[24];
    ksym_format(ip0, s0, sizeof(s0)); ksym_format(ip1, s1, sizeof(s1));
    strcpy(line, "[64] KMEMLEAK unreferenced object 0x");
    for (int i = 0; i < 16; i++) { char c[2] = {"0123456789abcdef"[(va >> (60 - 4 * i)) & 15], 0}; strcat(line, c); }
    strcat(line, " (size "); number64(bytes, number); strcat(line, number); strcat(line, "): age ");
    number64(age, number); strcat(line, number); strcat(line, "s, allocated at "); strcat(line, s0);
    if (ip1) { strcat(line, " <- "); strcat(line, s1); }
    strcat(line, "\n");
    vga_print(line); report_add(line + 5);
}
void memdebug_kmemleak_scan(bool print) {
    if (!meta) return;
    if (!stack) return;
    watchdog_quiet = true;   /* the scan holds the big lock for a while: not a lockup */
    uint64_t scan_start = native_clock_ns();
    report_length = 0; if (report_text) report_text[0] = 0;
    stack_count = 0; stack_overflowed = false; reported_now = 0; scans++;
    uint64_t found_before = leak_objects;
    /* 1: everything white; slab marks cleared */
    for (uint64_t s = 0; s < meta_slots; s++) {
        meta[s].kind &= (uint8_t)~(SCAN_GRAY | SCAN_BLACK);
        if ((meta[s].kind & 0x0F) == KIND_SLAB && meta[s].state == ALLOCATED) {
            struct kslab_scan_view view; if (kslab_debug_view(phys_to_virt(memory_slot_frame(s)), &view)) memset(view.marks, 0, 16);
        }
    }
    /* 2: roots: the kernel image's data and bss, and page tables / other kernel frames */
    scan_range((uint64_t)__rodata_end, (uint64_t)__bss_end);
    for (uint64_t s = 0; s < meta_slots; s++) {
        if (meta[s].state != ALLOCATED || (meta[s].kind & 0x0F) != KIND_FRAME) continue;
        uint64_t frame = memory_slot_frame(s); uint64_t va = (uint64_t)phys_to_virt(frame);
        if (page_present(va)) scan_range(va, va + PAGE);
        while (stack_count) scan_object(stack[--stack_count]);
    }
    /* 3: propagate */
    while (stack_count) scan_object(stack[--stack_count]);
    /* 4: white objects older than 10 s, white in the previous scan as well */
    uint32_t now = seconds();
    for (uint64_t s = 0; s < meta_slots; s++) {
        struct frame_meta* m = &meta[s];
        if (m->state != ALLOCATED) continue;
        unsigned kind = m->kind & 0x0F;
        uint32_t refs; uint64_t frame = memory_slot_frame(s); if (memory_frame_slot(frame, &refs) < 0 || !refs || refs == PAGE_QUARANTINED) continue;
        if (kind == KIND_SLAB) {
            struct kslab_scan_view view; if (!kslab_debug_view(phys_to_virt(frame), &view)) continue;
            for (unsigned i = 0; i < view.capacity; i++) {
                uint64_t bit = 1ULL << (i % 64);
                bool live = (view.bitmap[i / 64] & bit) != 0, marked = (view.marks[i / 64] & bit) != 0;
                if (!live || marked) { view.white[i / 64] &= ~bit; continue; }
                if (!(view.white[i / 64] & bit)) { view.white[i / 64] |= bit; continue; }
                const uint64_t* ips = view.ips(phys_to_virt(frame), i);
                uint64_t va = (uint64_t)phys_to_virt(frame) + view.header + (uint64_t)i * view.slot_bytes;
                if (print) leak_line(va, view.slot_bytes, ips ? ips[0] : 0, 0, now - m->when / 1000);
            }
            continue;
        }
        if (kind != KIND_KERNEL || (m->kind & KIND_TAIL)) continue;
        if (m->kind & (SCAN_GRAY | SCAN_BLACK)) { m->kind &= (uint8_t)~PREV_WHITE; continue; }
        if (now - m->when / 1000 < 10) continue;
        if (!(m->kind & PREV_WHITE)) { m->kind |= PREV_WHITE; continue; }
        if (print) leak_line((uint64_t)phys_to_virt(frame), (uint64_t)(m->span ? m->span : 1) * PAGE, m->ip0, m->ip1, now - m->when / 1000);
    }
    char line[224], number[24];
    strcpy(line, "[64] KMEMLEAK scan "); number64(scans, number); strcat(line, number);
    strcat(line, ": "); number64(leak_objects - found_before, number); strcat(line, number); strcat(line, " suspected leaks");
    if (stack_overflowed) strcat(line, " (scan stack overflowed: partial)");
    strcat(line, "; poison faults "); number64(poison_faults, number); strcat(line, number);
    strcat(line, ", page misuse "); number64(double_frees, number); strcat(line, number);
    strcat(line, ", quarantine drains "); number64(drains, number); strcat(line, number);
    strcat(line, "; "); number64((native_clock_ns() - scan_start) / 1000000, number); strcat(line, number); strcat(line, " ms\n");
    watchdog_quiet = false;
    vga_print(line); report_add(line + 5);
    unsigned lockdep_stats_text(char* out, unsigned capacity); char stats[200]; lockdep_stats_text(stats, sizeof(stats)); report_add(stats);
}
unsigned memdebug_kmemleak_text(char* out, unsigned capacity, bool rescan) {
    if (rescan) memdebug_kmemleak_scan(true);
    unsigned n = report_text ? report_length : 0; if (n > capacity) n = capacity;
    if (n) memcpy(out, report_text, n);
    return n;
}
#else
unsigned memdebug_kmemleak_text(char* out, unsigned capacity, bool rescan) {
    (void)rescan; const char* t = "kmemleak: not in this kernel (debug build: python -I arch/x86_64/build.py build --debug)\n";
    unsigned n = strlen(t); if (n > capacity) n = capacity; memcpy(out, t, n); return n;
}
#endif
