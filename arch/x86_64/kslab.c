/* Small fixed-size kernel objects packed into pages (POSIX timers, signal queue entries, signalfd/pidfd objects):
 * page_alloc gives one zeroed 4 KiB page per allocation, which made a queued signal or a timer cost a page each. A
 * kslab hands out `size`-byte slots from pages of at most 126 slots; an empty page goes back at once, so the boot
 * self-tests' page baselines still balance. Big kernel lock held by every caller (no lock of its own).
 * Debug kernel (NEXUS_DEBUG_KERNEL, stab3): each slot is [left redzone][allocation site][object][right redzone]; a
 * freed object is checked (double free, invalid free, redzones), filled with 0x6b and held in a quarantine of 256
 * objects; when it leaves, the poison is verified (use-after-free write) and verified again at its next allocation.
 * A page whose live objects are all gone releases its quarantined objects at once, so empty pages still go back at
 * once (the page sanitizer in memdebug.c then poisons and quarantines the page itself). */
#include "native.h"
#include "kdebug.h"
#include "../../kernel/string.h"

struct kslab_page {
    struct kslab_page *next, *prev;
    struct kslab* owner;
    uint16_t used, capacity;
    uint32_t hint;           /* lowest slot that may be free */
    uint64_t bitmap[2];      /* allocated slots */
#ifdef NEXUS_DEBUG_KERNEL
    uint64_t quarantined[2], poisoned[2], marks[2], white[2];   /* debug: freed-but-held, poisoned free, kmemleak */
    uint32_t held;           /* quarantined objects of this page */
    uint32_t reserved;
#endif
};
#ifdef NEXUS_DEBUG_KERNEL
#define KSLAB_HEADER 120U
#define REDZONE 0xFBFBFBFBFBFBFBFBULL
#define SLOT(slab) ((slab)->size + 24U)                       /* left redzone + allocation site + object + right redzone */
#define OBJECT_OFFSET 16U
#else
#define KSLAB_HEADER 48U
#define SLOT(slab) ((slab)->size)
#define OBJECT_OFFSET 0U
#endif
_Static_assert(sizeof(struct kslab_page) == KSLAB_HEADER, "kslab page header");

#ifdef NEXUS_DEBUG_KERNEL
void memdebug_slab_report(const char* what, const void* object, unsigned size, uint64_t alloc_ip, void* ip);
static struct { struct kslab_page* page; uint32_t index; } held_objects[256]; static unsigned held_head;
static uint8_t* slot_at(struct kslab_page* page, unsigned i) { return (uint8_t*)page + KSLAB_HEADER + (uint64_t)i * SLOT(page->owner); }
static bool poison_ok(const uint8_t* object, unsigned size) { for (unsigned k = 0; k < size; k++) if (object[k] != 0x6B) return false; return true; }
static void release_slot(struct kslab_page* page, unsigned i);
/* Leave the quarantine: verify the poison, then really free the slot (the page goes when nothing is left on it). */
static void unhold(struct kslab_page* page, unsigned i) {
    uint8_t* slot = slot_at(page, i); unsigned size = page->owner->size;
    if (!poison_ok(slot + OBJECT_OFFSET, size)) memdebug_slab_report("use-after-free write (found leaving the quarantine)", slot + OBJECT_OFFSET, size, ((uint64_t*)slot)[1], NULL);
    page->quarantined[i / 64] &= ~(1ULL << (i % 64)); page->held--;
    page->poisoned[i / 64] |= 1ULL << (i % 64);
    release_slot(page, i);
}
#endif

void* kslab_alloc(struct kslab* slab) {
#ifdef NEXUS_DEBUG_KERNEL
    if (slab->size < 16 || SLOT(slab) > 4096 - KSLAB_HEADER || (slab->size & 7)) panic("kslab object size");
#else
    if (slab->size < 16 || slab->size > (4096 - KSLAB_HEADER) / 2 || (slab->size & 7)) panic("kslab object size");
#endif
    struct kslab_page* page = slab->partial;
    while (page && page->used == page->capacity) page = page->next;
    if (!page) {
        page = (void*)page_alloc(); if (!page) return NULL;
        unsigned capacity = (4096 - KSLAB_HEADER) / SLOT(slab); if (capacity > 126) capacity = 126;
        page->owner = slab; page->capacity = (uint16_t)capacity;
        page->next = slab->partial; if (page->next) page->next->prev = page; slab->partial = page;
        slab->pages++;
#ifdef NEXUS_DEBUG_KERNEL
        memdebug_kslab_page(page, slab);
#endif
    }
    for (unsigned i = page->hint; i < page->capacity; i++) {
        if (page->bitmap[i / 64] >> (i % 64) & 1) continue;
        page->bitmap[i / 64] |= 1ULL << (i % 64); page->used++; page->hint = i + 1; slab->objects++;
#ifdef NEXUS_DEBUG_KERNEL
        uint8_t* slot = slot_at(page, i);
        if ((page->poisoned[i / 64] >> (i % 64) & 1) && !poison_ok(slot + OBJECT_OFFSET, slab->size))
            memdebug_slab_report("use-after-free write (found at reallocation)", slot + OBJECT_OFFSET, slab->size, ((uint64_t*)slot)[1], NULL);
        page->poisoned[i / 64] &= ~(1ULL << (i % 64)); page->white[i / 64] &= ~(1ULL << (i % 64));
        ((uint64_t*)slot)[0] = REDZONE; ((uint64_t*)slot)[1] = (uint64_t)__builtin_return_address(0);
        memcpy(slot + OBJECT_OFFSET + slab->size, &(uint64_t){REDZONE}, 8);
        memset(slot + OBJECT_OFFSET, 0, slab->size); return slot + OBJECT_OFFSET;
#else
        void* object = (uint8_t*)page + KSLAB_HEADER + (uint64_t)i * slab->size;
        memset(object, 0, slab->size); return object;
#endif
    }
    panic("kslab page accounting");
}
/* The slot is free for reuse; an empty page goes back to the page pool. */
static void release_slot(struct kslab_page* page, unsigned i) {
    struct kslab* slab = page->owner;
    page->bitmap[i / 64] &= ~(1ULL << (i % 64)); page->used--;
    if (i < page->hint) page->hint = i;
    if (page->used) return;
    if (page->prev) page->prev->next = page->next; else slab->partial = page->next;
    if (page->next) page->next->prev = page->prev;
    slab->pages--; page_free((uint64_t)page);
}
void kslab_free(struct kslab* slab, void* object) {
    if (!object) return;
    uint8_t* slot = (uint8_t*)object - OBJECT_OFFSET;
    struct kslab_page* page = (void*)((uint64_t)slot & ~4095ULL);
    uint64_t offset = (uint64_t)slot - (uint64_t)page - KSLAB_HEADER;
    unsigned i = (unsigned)(offset / SLOT(slab));
#ifdef NEXUS_DEBUG_KERNEL
    if (page->owner == slab && !(offset % SLOT(slab)) && i < page->capacity && (page->quarantined[i / 64] >> (i % 64) & 1)) {
        memdebug_slab_report("double free", object, slab->size, ((uint64_t*)slot)[1], __builtin_return_address(0)); return;
    }
    if ((uint64_t)page->owner == 0x6B6B6B6B6B6B6B6BULL) {   /* the whole page went back already (memdebug.c poisoned it) */
        memdebug_slab_report("double free (its slab page was already freed)", object, slab->size, 0, __builtin_return_address(0)); return;
    }
    if (page->owner != slab || offset % SLOT(slab) || i >= page->capacity || !(page->bitmap[i / 64] >> (i % 64) & 1)) {
        memdebug_slab_report("invalid free (not an allocated object of this slab)", object, slab->size, 0, __builtin_return_address(0));
        panic("kslab free of a foreign object");
    }
    uint64_t right; memcpy(&right, slot + OBJECT_OFFSET + slab->size, 8);
    if (((uint64_t*)slot)[0] != REDZONE) memdebug_slab_report("out-of-bounds write before the object (left redzone)", object, slab->size, ((uint64_t*)slot)[1], __builtin_return_address(0));
    if (right != REDZONE) memdebug_slab_report("out-of-bounds write past the object (right redzone)", object, slab->size, ((uint64_t*)slot)[1], __builtin_return_address(0));
    slab->objects--;
    memset(object, 0x6B, slab->size);
    page->quarantined[i / 64] |= 1ULL << (i % 64); page->held++;
    if (page->held == page->used) {   /* nothing live is left on this page: let all of it go now */
        for (unsigned k = 0; k < 256; k++) if (held_objects[k].page == page) held_objects[k].page = NULL;
        for (unsigned k = 0; k < page->capacity && page->held; k++)
            if (page->quarantined[k / 64] >> (k % 64) & 1) { bool last = page->held == 1 && page->used == 1; unhold(page, k); if (last) return; }
        return;
    }
    if (held_objects[held_head].page) unhold(held_objects[held_head].page, held_objects[held_head].index);
    held_objects[held_head].page = page; held_objects[held_head].index = i; held_head = (held_head + 1) % 256;
#else
    if (page->owner != slab || offset % slab->size || i >= page->capacity || !(page->bitmap[i / 64] >> (i % 64) & 1))
        panic("kslab free of a foreign object");
    slab->objects--;
    memset(object, 0, slab->size);
    release_slot(page, i);
#endif
}
#ifdef NEXUS_DEBUG_KERNEL
/* memdebug.c kmemleak: slot geometry of a kslab page and its mark bitmaps. */
static const uint64_t* object_site(const void* page, unsigned i) { return (const uint64_t*)(slot_at((struct kslab_page*)page, i)) + 1; }
bool kslab_debug_view(void* page_address, struct kslab_scan_view* view) {
    struct kslab_page* page = page_address;
    if (!page->owner || !page->capacity || page->capacity > 126) return false;
    view->page = page; view->slot_bytes = SLOT(page->owner); view->capacity = page->capacity; view->header = KSLAB_HEADER;
    view->bitmap = page->bitmap; view->marks = page->marks; view->white = page->white; view->ips = object_site;
    return true;
}
#endif
/* Variable-size small objects (System V messages and semaphore arrays, Landlock rules): power-of-two size classes up to
 * 2016 bytes on kslabs, larger ones from the arena. kfree needs the size the object was allocated with. */
static struct kslab classes[] = {{.size = 32}, {.size = 64}, {.size = 128}, {.size = 256}, {.size = 504}, {.size = 1008}, {.size = 2016}};
#define CLASSES (sizeof(classes) / sizeof(classes[0]))
void* kalloc(uint64_t bytes) {
    for (unsigned i = 0; i < CLASSES; i++) if (bytes <= classes[i].size) return kslab_alloc(&classes[i]);
    void* object = (void*)arena_alloc(bytes); if (object) memset(object, 0, bytes);
    return object;
}
void kfree(void* object, uint64_t bytes) {
    if (!object) return;
    for (unsigned i = 0; i < CLASSES; i++) if (bytes <= classes[i].size) { kslab_free(&classes[i], object); return; }
    arena_free((uint64_t)object, bytes);
}
