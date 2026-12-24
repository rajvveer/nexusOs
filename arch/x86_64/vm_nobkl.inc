/* mmap/mprotect/madvise without the big kernel lock (lock3b, wave 3b; included by kernel.c after the VMA helpers).
 *
 * nobkl.c calls these from trap64 before the big lock is taken. They work on the caller's own address space under its
 * vm_lock only (lock order: vm_lock -> cache/swap -> pmm -> tlb, as every locked path that holds the own space lock), and
 * only on what needs nothing else:
 *   - anonymous private areas (no memory file, file, image, framebuffer or device memory): no page-cache, file or
 *     refcount state of other objects is touched;
 *   - mprotect may split such areas and merges equal neighbours again (areas_merge: bionic needs it), mmap inserts a new
 *     one, madvise(DONTNEED/FREE) zaps their pages. No area is freed here: one that a merge took out of the list keeps its
 *     links and waits on space->retired (kernel.c areas_reap frees it), so code that walks another space's list with the
 *     big lock alone (rename and mount updates of file mappings, /proc/PID/maps) never sees freed memory - at worst a split
 *     or merge half-way (an anonymous area it does not look at). munmap, MAP_FIXED, file/shared/locked/mlockall mappings
 *     and every error take the locked path (NOBKL_SLOW; native_dispatch then decides and reports exactly as before).
 *   - these calls do not wait at the I/O barrier (blockio.c), so a task of the same process may be asleep in a disk wait
 *     inside the locked fault path: it looks areas and slots up again after a sleep where they can be anonymous (swap-in),
 *     and page tables are never freed here.
 * Everyone else who edits this space's areas or page tables holds its vm_lock too: the big-lock holder of a sibling
 * thread (kernel_lock_acquire takes the own space lock), the unlocked fault path, reclaim, ptrace/space_access, the
 * cross-space file-mapping updates. Nothing here touches user memory while the lock is held (a fault would take the big
 * lock under the vm_lock: inverted order), nor the globals of the big-lock holder (active_space ...).
 * TLB: PTEs are narrowed first, then space_flush (this CPU + a shootdown), and zapped frames are freed only after it. */
static bool nb_anon(const struct vm_area* a) {
    return !a->memory && !a->file_backed && !a->image_segment && !a->image_memory && !a->framebuffer && !a->device_memory && !a->shared;
}
static void nb_lock(struct address_space* s) { spin_acquire(&s->vm_lock); }
static void nb_unlock(struct address_space* s) { spin_release(&s->vm_lock); }
static bool nb_free_range(struct address_space* s, uint64_t start, uint64_t end) {   /* area_free_gap (kernel.c) of space `s` */
    for (struct vm_area* a = s->maps; a; a = a->next) if (start < a->end && end > area_gap_start(a)) return false;
    return true;
}
/* memory_growth for space `s` (RLIMIT_AS / RLIMIT_DATA); false also when the accounting looks inconsistent (locked path). */
static bool nb_growth(struct address_space* s, uint64_t total_added, uint64_t data_removed, uint64_t data_added) {
    bool grows = total_added > 0, data_grows = data_added > data_removed;
    uint64_t span = USER_END - USER_START;
    if ((!grows || (task_resource_soft(9) & ~(PAGE - 1)) >= span) && (!data_grows || (task_resource_soft(2) & ~(PAGE - 1)) >= span)) return true;
    uint64_t total = 0, data = 0;
    for (struct vm_area* a = s->maps; a; a = a->next) { uint64_t bytes = a->end - a->start; total += bytes; if (data_mapping(a->prot, a->shared, a->stack)) data += bytes; }
    if (data_removed > data) return false;
    if (grows && total + total_added > (task_resource_soft(9) & ~(PAGE - 1))) return false;
    if (data_grows && data - data_removed + data_added > (task_resource_soft(2) & ~(PAGE - 1))) return false;
    return true;
}
/* Sorted insert / split with release stores: a reader without the lock sees the old or the new link, never a partial node. */
static void nb_insert(struct address_space* s, struct vm_area* area) {
    struct vm_area** link = &s->maps;
    while (*link && (*link)->start < area->start) link = &(*link)->next;
    area->next = *link; __atomic_store_n(link, area, __ATOMIC_RELEASE);
}
static bool nb_split(struct address_space* s, uint64_t at) {   /* the area at `at` is anonymous (checked by the caller) */
    struct vm_area* a = space_area(s, at);
    if (!a || a->start == at) return true;
    struct vm_area* b = (void*)page_alloc(); if (!b) return false;
    *b = *a; b->start = at; b->offset += at - a->start; kstr_get(b->name);
    __atomic_store_n(&a->next, b, __ATOMIC_RELEASE); a->end = at; return true;
}
/* areas_merge (kernel.c) for [start, end) of space `s`: the merged-away area goes to the retired list, its own `next` stays
 * valid for a reader that stands on it. */
#define NB_RETIRED_MAX 16   /* more: the next mprotect takes the locked path, which frees them */
static void nb_merge(struct address_space* s, uint64_t start, uint64_t end) {
    for (struct vm_area* a = s->maps; a && a->start <= end;) {
        struct vm_area* b = a->next;
        if (!b || a->end < start || !area_mergeable(a, b)) { a = b; continue; }
        a->end = b->end; __atomic_store_n(&a->next, b->next, __ATOMIC_RELEASE);
        if (s->lookup_hint == b) s->lookup_hint = a;
        b->retired_next = s->retired; s->retired = b; s->retired_count++;
    }
}
/* page_change(prot >= 0) of space `s` (anonymous private areas: COW stays write-protected while the frame is shared). */
static void nb_page_prot(struct address_space* s, uint64_t physical, unsigned level, uint64_t base, uint64_t start, uint64_t end, unsigned prot, unsigned* changed) {
    uint64_t* table = phys_to_virt(physical); unsigned shift = 12 + 9 * level;
    unsigned first = start > base ? (unsigned)((start - base) >> shift) : 0;
    uint64_t last = (end - 1 - base) >> shift; if (last > 511) last = 511;
    for (unsigned i = first; i <= last; i++) {
        uint64_t entry = table[i];
        if (!(entry & PRESENT)) continue;
        if (!level) {
            uint64_t frame = entry & ADDRESS, flags = page_flags(prot) | (entry & (MMIO | WRITE_COMBINED));
            if ((prot & 2) && page_references(frame) > 1) flags = (flags & ~WRITE) | COW;
            if ((frame | flags) != entry) { table[i] = frame | flags; (*changed)++; }
        } else {
            if (entry & LARGE) panic("user mapping overlaps kernel");
            nb_page_prot(s, entry & ADDRESS, level - 1, base + ((uint64_t)i << shift), start, end, prot, changed);
        }
    }
}
#define NB_ZAP_BATCH 64
struct nb_zap { struct address_space* space; unsigned count; uint64_t frames[NB_ZAP_BATCH]; };
static void nb_zap_flush(struct nb_zap* z) {
    if (!z->count) return;
    space_flush_lazy(z->space);   /* no CPU may still reach a frame through its TLB when it is freed (leaf zap: lazy) */
    for (unsigned i = 0; i < z->count; i++) page_free(z->frames[i]);
    z->count = 0;
}
static void nb_zap(struct nb_zap* z, uint64_t physical, unsigned level, uint64_t base, uint64_t start, uint64_t end) {
    uint64_t* table = phys_to_virt(physical); unsigned shift = 12 + 9 * level;
    unsigned first = start > base ? (unsigned)((start - base) >> shift) : 0;
    uint64_t last = (end - 1 - base) >> shift; if (last > 511) last = 511;
    for (unsigned i = first; i <= last; i++) {
        uint64_t entry = table[i];
        if (!(entry & PRESENT)) { if (!level && swap_entry_is(entry)) { table[i] = 0; swap_free(entry); } continue; }
        if (!level) {
            table[i] = 0;
            if (!(entry & MMIO)) { z->frames[z->count++] = entry & ADDRESS; if (z->count == NB_ZAP_BATCH) nb_zap_flush(z); }
        } else {
            if (entry & LARGE) panic("user mapping overlaps kernel");
            nb_zap(z, entry & ADDRESS, level - 1, base + ((uint64_t)i << shift), start, end);   /* page tables stay */
        }
    }
}
/* Every area of [address, end) exists (and is anonymous when `anon`): false otherwise. Data bytes that change prot. */
static bool nb_covered(struct address_space* s, uint64_t address, uint64_t end, bool anon, uint64_t prot, uint64_t* removed, uint64_t* added) {
    for (uint64_t cursor = address; cursor < end;) {
        struct vm_area* a = space_area(s, cursor);
        if (!a || (anon && (!nb_anon(a) || a->locked))) return false;
        uint64_t next = a->end < end ? a->end : end;
        if (removed && data_mapping(a->prot, a->shared, a->stack)) *removed += next - cursor;
        if (added && data_mapping((unsigned)prot, a->shared, a->stack)) *added += next - cursor;
        cursor = next;
    }
    return true;
}
int64_t space_protect_unlocked(uint64_t address, uint64_t length, uint64_t prot) {
    struct address_space* s = task_nobkl_space();
    if (!s || s == &kernel_space || (address & (PAGE - 1)) || (prot & ~7ULL) || !length || length > USER_END - USER_START) return NOBKL_SLOW;
    if (s->mdwe && (prot & 4)) return NOBKL_SLOW;   /* PR_SET_MDWE: exec_denied decides there */
    length = (length + PAGE - 1) & ~(PAGE - 1);
    uint64_t end = address + length, removed = 0, added = 0;
    if (!user_range(address, length)) return NOBKL_SLOW;
    nb_lock(s);
    if (s->retired_count >= NB_RETIRED_MAX || !nb_covered(s, address, end, true, prot, &removed, &added) || !nb_growth(s, 0, removed, added) ||
        !nb_split(s, address) || !nb_split(s, end)) { nb_unlock(s); return NOBKL_SLOW; }   /* (a split that happened stays: harmless) */
    for (struct vm_area* a = space_area(s, address); a && a->start < end; a = a->next) a->prot = (unsigned)prot;
    unsigned changed = 0; nb_page_prot(s, s->root, 3, 0, address, end, (unsigned)prot, &changed);
    nb_merge(s, address, end);
    if (changed) space_flush_lazy(s);   /* nothing resident changed: no CPU can hold a stale entry */
    nb_unlock(s);
    return 0;
}
int64_t space_advise_unlocked(uint64_t address, uint64_t length, int64_t advice) {
    struct address_space* s = task_nobkl_space();
    if (!s || s == &kernel_space || (address & (PAGE - 1)) || length > USER_END - USER_START || advice < 0 || (advice > 4 && advice != 8)) return NOBKL_SLOW;
    if (!length) return 0;
    length = (length + PAGE - 1) & ~(PAGE - 1);
    if (!user_range(address, length)) return NOBKL_SLOW;
    uint64_t end = address + length; bool zap = advice == 4 || advice == 8;   /* DONTNEED, FREE; 0-3 are hints (no-ops) */
    nb_lock(s);
    if (!nb_covered(s, address, end, zap, 0, NULL, NULL)) { nb_unlock(s); return NOBKL_SLOW; }
    if (zap) { struct nb_zap z; z.space = s; z.count = 0; nb_zap(&z, s->root, 3, 0, address, end); nb_zap_flush(&z); }   /* (swap entries: no TLB) */
    nb_unlock(s);
    return 0;
}
int64_t space_map_unlocked(uint64_t address, uint64_t length, uint64_t prot, uint64_t flags, uint64_t offset) {
    struct address_space* s = task_nobkl_space();
    const uint64_t simple = 3ULL | 0x20 | 0x40 | 0x800 | 0x1000 | 0x4000 | 0x8000 | 0x10000 | 0x20000;   /* no FIXED, LOCKED, HUGETLB, ... */
    if (!s || s == &kernel_space || (flags & 3) != 2 || !(flags & 0x20) || (flags & ~simple) || (offset & (PAGE - 1)) ||
        !length || length > USER_END - USER_START || (prot & ~7ULL) || (s->mdwe && (prot & 4))) return NOBKL_SLOW;
    length = (length + PAGE - 1) & ~(PAGE - 1);
    struct vm_area* a = (void*)page_alloc(); if (!a) return NOBKL_SLOW;   /* (zeroed) */
    nb_lock(s);
    uint64_t floor = flags & 0x40 ? 0x40000000ULL : s->map_hint, ceiling = flags & 0x40 ? 0x80000000ULL : USER_END;
    address &= ~(PAGE - 1);
    if (address && address < USER_START) address = USER_START;
    if (!user_range(address, length) || address + length > ceiling || !nb_free_range(s, address, address + length)) {
        address = floor;
        for (struct vm_area* b = s->maps; b; b = b->next) {
            if (b->end <= address) continue;
            uint64_t begin = area_gap_start(b);   /* (not into a grows-down area's guard gap) */
            if (begin >= address && length <= begin - address) break;
            address = b->end;
        }
    }
    if (s->lock_future || !user_range(address, length) || address + length > ceiling ||
        !nb_growth(s, length, 0, data_mapping((unsigned)prot, false, false) ? length : 0)) { nb_unlock(s); page_free((uint64_t)a); return NOBKL_SLOW; }
    a->start = address; a->end = address + length; a->prot = (unsigned)prot; a->may_write = true;
    nb_insert(s, a);
    nb_unlock(s);
    return (int64_t)address;
}
