/* Host-side tests of the kernel allocator and the read-only PCIe capability walk. */
#define NEXUS_HOSTED 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../arch/x86_64/gpu_memory.c"

static uint32_t seed = 0xa791;
static uint32_t next(void) { seed = 1664525U * seed + 1013904223U; return seed; }
static void allocations(void) {
    struct gpu_span s[128];
    struct gpu_heap h = {.spans=s, .capacity=128, .pages=513};
    uint64_t start = 0;
    assert(!gpu_heap_reserve(&h, ~0ULL, 2, 1));
    assert(!gpu_heap_alloc(&h, 0, 1, &start));
    assert(!gpu_heap_alloc(&h, 1, 0, &start));
    assert(gpu_heap_reserve(&h, 0, 1, 9));
    assert(gpu_heap_alloc(&h, 512, 7, &start) && start == 1);
    assert(gpu_heap_contains(&h, 512, 1, 7));
    assert(!gpu_heap_contains(&h, 512, 2, 7));
    assert(!gpu_heap_contains(&h, 1, 1, 9));
    assert(!gpu_heap_free(&h, 1, 9) && !gpu_heap_free(&h, 2, 7));
    assert(gpu_heap_free(&h, 1, 7) && !gpu_heap_free(&h, 1, 7));
    assert(gpu_heap_free(&h, 0, 9) && !h.used && h.peak == 513);
    h.pages = 2048;
    assert(gpu_heap_reserve(&h, 1, 9, 10));
    assert(gpu_heap_alloc(&h, 512, 11, &start) && start == 512);
    assert(!gpu_heap_reserve(&h, 510, 3, 12));
    assert(!gpu_heap_reserve(&h, 8, 4, 12));
    for (unsigned r = 0; r < 50000; r++) {
        if (h.count && (next() % 3 == 0 || h.count == h.capacity)) {
            struct gpu_span old = h.spans[next() % h.count];
            assert(gpu_heap_free(&h, old.start, old.owner));
        } else {
            unsigned len = 1 + next() % 64;
            if (gpu_heap_alloc(&h, len, 100+r, &start))
                assert(gpu_heap_contains(&h, start, len, 100+r));
        }
        uint64_t end = 0, used = 0;
        for (unsigned i = 0; i < h.count; i++) {
            assert(s[i].pages && s[i].start >= end);
            end = s[i].start + s[i].pages;
            used += s[i].pages;
        }
        assert(used == h.used && end <= h.pages && h.peak >= h.used);
    }
    puts("PASS GPU alignment, ownership, fragmentation and 50000 allocator operations");
}
static void adapter(unsigned bar, unsigned exponent, uint64_t base) {
    uint32_t config[1024] = {0};
    config[64] = 0x14010001;
    config[80] = 0x10015;
    config[81] = 16U << exponent;
    config[82] = 32 | bar | (exponent << 8);
    uint64_t size = 1ULL << (20 + exponent);
    assert(gpu_rebar_size(config,bar) == size);
    assert(!gpu_rebar_size(config,bar ^ 1));
    struct gpu_adapter a = {.bar=bar, .base=base, .size=size};
    assert(!gpu_claim_scanout(&a,base-4096,4096));
    assert(!gpu_claim_scanout(&a,base+size-4096,8192));
    assert(!gpu_claim_scanout(&a,base+1,4096));
    assert(gpu_claim_scanout(&a,base+65536,8*1024*1024));
    assert(a.visible.count == 3 && a.visible.used == a.visible.pages);
    assert(gpu_heap_contains(&a.visible,16,2048,2));
    assert(!gpu_heap_contains(&a.visible,15,1,2));
    assert(!gpu_heap_alloc(&a.visible,1,3,&size));
    config[81] = 0;
    assert(!gpu_rebar_size(config,bar));
    config[64] = 0x10010001;
    assert(!gpu_rebar_size(config,bar));
    config[64] = 0xffc10001;
    config[1023] = 0x10015;
    assert(!gpu_rebar_size(config,bar));
    printf("PASS synthetic BAR%u reservation and invalid ECAM records\n",bar);
}
int main(void) {
    allocations();
    adapter(0, 8, 0x100000000ULL);
    adapter(1, 14, 0x800000000ULL);
    return 0;
}
