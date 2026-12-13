#ifndef NEXUS_GPU_MEMORY_H
#define NEXUS_GPU_MEMORY_H
#include "../../kernel/types.h"

/* All lengths and offsets in pages. Caller serializes operations. */
struct gpu_span { uint64_t start, pages; uint32_t owner; };
struct gpu_heap {
    struct gpu_span* spans;
    unsigned count, capacity;
    uint64_t pages, used, peak;
};
bool gpu_heap_reserve(struct gpu_heap*, uint64_t start, uint64_t pages, uint32_t owner);
bool gpu_heap_alloc(struct gpu_heap*, uint64_t pages, uint32_t owner, uint64_t* start);
bool gpu_heap_free(struct gpu_heap*, uint64_t start, uint32_t owner);
bool gpu_heap_contains(const struct gpu_heap*, uint64_t start, uint64_t pages, uint32_t owner);
uint64_t gpu_rebar_size(const volatile uint32_t* config, unsigned bar);
struct gpu_adapter {
    uint16_t vendor, device;
    unsigned bar;
    uint64_t base, size;
    struct gpu_heap visible;
    struct gpu_span reserved[3];
    bool scanout;
};
bool gpu_claim_scanout(struct gpu_adapter*, uint64_t framebuffer, uint64_t bytes);
void gpu_pci_init(void);
const struct gpu_adapter* gpu_adapter_find(uint16_t vendor, uint16_t device);
const char* gpu_framebuffer_id(void);
#endif
