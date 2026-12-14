/* CPU-visible GPU windows. A PCI aperture is not a measure of physical VRAM. */
#include "gpu_memory.h"

/* Encode against a per-context GPU virtual address space. BAR addresses must
 * never be passed here. Queue creation, mapping and doorbells are separate. */
static bool mapped(const struct gpu_heap* va, uint64_t address, uint32_t bytes, uint32_t owner) {
    const uint64_t limit = 1ULL << 48;
    if (address >= limit || !bytes || bytes > limit - address) return false;
    uint64_t pages = ((address & 4095U) + bytes + 4095ULL) >> 12;
    return gpu_heap_contains(va,address >> 12,pages,owner);
}
int gpu_copy_encode(enum gpu_copy_engine engine, const struct gpu_heap* va, uint32_t owner,
                    uint64_t src, uint64_t dst, uint32_t bytes, uint32_t* words, unsigned capacity) {
    if (!words || !va || !va->spans || !owner || !bytes) return -22;
    if (engine != GPU_SDMA_52 && engine != GPU_C9B5) return -95;
    if (!mapped(va,src,bytes,owner) || !mapped(va,dst,bytes,owner)) return -13;
    if ((src < dst ? dst-src : src-dst) < bytes) return -22;
    const uint32_t max_chunk = 1U << 22;
    unsigned stride = engine == GPU_SDMA_52 ? 7 : 9;
    unsigned chunks = 1 + (bytes-1)/max_chunk;
    if (capacity < stride*chunks) return -28;
    for (unsigned i = 0; i < chunks; i++, words += stride) {
        uint32_t n = bytes > max_chunk ? max_chunk : bytes;
        if (engine == GPU_SDMA_52) {
            /* SDMA COPY LINEAR. The count field stores the last byte index. */
            words[0] = 1; words[1] = n-1; words[2] = 0;
            words[3] = (uint32_t)src; words[4] = (uint32_t)(src >> 32);
            words[5] = (uint32_t)dst; words[6] = (uint32_t)(dst >> 32);
        } else {
            /* Increasing methods on subchannel 0, already bound to C9B5.
             * Virtual, pitch-linear buffers with non-pipelined launch and flush. */
            words[0] = 0x20040000 | (0x400 >> 2);
            words[1] = (uint32_t)(src >> 32); words[2] = (uint32_t)src;
            words[3] = (uint32_t)(dst >> 32); words[4] = (uint32_t)dst;
            words[5] = 0x20010000 | (0x418 >> 2);
            words[6] = n;
            words[7] = 0x20010000 | (0x300 >> 2);
            words[8] = 0x186;
        }
        bytes -= n; src += n; dst += n;
    }
    return (int)(stride*chunks);
}


bool gpu_heap_reserve(struct gpu_heap* h, uint64_t start, uint64_t pages, uint32_t owner) {
    if (!h || !h->spans || h->count >= h->capacity || !owner || !pages ||
        start >= h->pages || pages > h->pages - start) return false;
    unsigned at = 0;
    while (at < h->count && h->spans[at].start < start) at++;
    if (at && start - h->spans[at-1].start < h->spans[at-1].pages) return false;
    if (at < h->count && pages > h->spans[at].start - start) return false;
    for (unsigned i = h->count; i > at; i--) h->spans[i] = h->spans[i-1];
    h->spans[at] = (struct gpu_span){start, pages, owner, 0};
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
        if (h->spans[i].owner != owner || h->spans[i].pins) return false;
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
