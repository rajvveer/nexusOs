/* CPU-visible GPU windows. A PCI aperture is not a measure of physical VRAM. */
#include "gpu_memory.h"

bool gpu_heap_reserve(struct gpu_heap* h, uint64_t start, uint64_t pages, uint32_t owner) {
    if (!h || !h->spans || h->count >= h->capacity || !owner || !pages ||
        start >= h->pages || pages > h->pages - start) return false;
    unsigned at = 0;
    while (at < h->count && h->spans[at].start < start) at++;
    if (at && start - h->spans[at-1].start < h->spans[at-1].pages) return false;
    if (at < h->count && pages > h->spans[at].start - start) return false;
    for (unsigned i = h->count; i > at; i--) h->spans[i] = h->spans[i-1];
    h->spans[at] = (struct gpu_span){start, pages, owner};
    h->count++;
    h->used += pages;
    if (h->used > h->peak) h->peak = h->used;
    return true;
}
bool gpu_heap_alloc(struct gpu_heap* h, uint64_t pages, uint32_t owner, uint64_t* start) {
    if (!h || !start || !pages || !owner || pages > h->pages - h->used) return false;
    /* Prefer huge-page alignment. Fragmentation may still leave an exact 4 KiB-aligned fit. */
    for (unsigned align = pages >= 512 ? 512 : 1; align; align = align == 1 ? 0 : 1) {
        uint64_t cursor = 0;
        for (unsigned i = 0; i <= h->count; i++) {
            uint64_t limit = i < h->count ? h->spans[i].start : h->pages;
            uint64_t pad = (0ULL - cursor) & (align - 1);
            if (pad <= limit - cursor && pages <= limit - cursor - pad) {
                if (!gpu_heap_reserve(h, cursor + pad, pages, owner)) return false;
                *start = cursor + pad;
                return true;
            }
            if (i < h->count) cursor = h->spans[i].start + h->spans[i].pages;
        }
    }
    return false;
}
bool gpu_heap_free(struct gpu_heap* h, uint64_t start, uint32_t owner) {
    if (!h || !owner) return false;
    for (unsigned i = 0; i < h->count; i++) {
        if (h->spans[i].start != start) continue;
        if (h->spans[i].owner != owner) return false;
        h->used -= h->spans[i].pages;
        h->count--;
        for (; i < h->count; i++) h->spans[i] = h->spans[i+1];
        return true;
    }
    return false;
}
bool gpu_heap_contains(const struct gpu_heap* h, uint64_t start, uint64_t pages, uint32_t owner) {
    if (!h || !pages || !owner) return false;
    unsigned lo = 0, hi = h->count;
    while (lo < hi) {
        unsigned i = lo + (hi - lo) / 2;
        const struct gpu_span* s = &h->spans[i];
        if (start < s->start) hi = i;
        else if (start - s->start >= s->pages) lo = i + 1;
        else return owner == s->owner && pages <= s->pages - (start - s->start);
    }
    return false;
}

/* Read the active Resizable BAR control without quiescing a live display or
 * writing all ones into its BAR. Ignore malformed or unsupported capabilities. */
uint64_t gpu_rebar_size(const volatile uint32_t* cfg, unsigned bar) {
    if (!cfg || bar > 5) return 0;
    unsigned at = 0x100;
    for (unsigned hops = 0; hops < 256; hops++) {
        if (at < 0x100 || at > 0xffc || (at & 3)) return 0;
        uint32_t header = cfg[at / 4];
        if (!header || header == 0xffffffffU) return 0;
        if ((header & 65535) == 0x15) {
            if (at > 0xff4) return 0;
            unsigned count = (cfg[at/4 + 2] >> 5) & 7;
            if (!count || count > 6 || at + 4 + count * 8 > 4096) return 0;
            for (unsigned i = 0; i < count; i++) {
                unsigned index = at/4 + i*2;
                uint32_t control = cfg[index + 2];
                if ((control & 7) != bar) continue;
                unsigned exponent = (control >> 8) & 31;
                if (exponent >= 28 || !(cfg[index + 1] & (16U << exponent))) return 0;
                return 1ULL << (20 + exponent);
            }
            return 0;
        }
        at = header >> 20;
    }
    return 0;
}
bool gpu_claim_scanout(struct gpu_adapter* a, uint64_t fb, uint64_t bytes) {
    if (!a || a->scanout || !a->base || !a->size || !bytes || (a->size & (a->size - 1)) ||
        (a->base & (a->size - 1)) || a->size > ~0ULL - a->base ||
        ((fb | bytes) & 4095) || fb < a->base || fb - a->base >= a->size ||
        bytes > a->size - (fb - a->base)) return false;
    uint64_t page = (fb - a->base) / 4096, length = bytes / 4096;
    a->visible = (struct gpu_heap){.spans=a->reserved, .capacity=3, .pages=a->size / 4096};
    /* Only the handoff range is owned by the display. All remaining pages
     * stay reserved to firmware until a vendor memory controller takes over. */
    if (page && !gpu_heap_reserve(&a->visible, 0, page, 1)) return false;
    if (!gpu_heap_reserve(&a->visible, page, length, 2)) return false;
    uint64_t rest = a->visible.pages - page - length;
    if (rest && !gpu_heap_reserve(&a->visible, page + length, rest, 1)) return false;
    a->scanout = true;
    return true;
}
