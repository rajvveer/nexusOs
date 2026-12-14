#ifndef NEXUS_GPU_MEMORY_H
#define NEXUS_GPU_MEMORY_H
#include "../../kernel/types.h"

/* All lengths and offsets in pages. Caller serializes operations. */
struct gpu_span { uint64_t start, pages; uint32_t owner, pins; };
struct gpu_heap {
    struct gpu_span* spans;
    unsigned count, capacity;
    uint64_t pages, used, peak;
};
bool gpu_heap_reserve(struct gpu_heap*, uint64_t start, uint64_t pages, uint32_t owner);
bool gpu_heap_alloc(struct gpu_heap*, uint64_t pages, uint32_t owner, uint64_t* start);
bool gpu_heap_free(struct gpu_heap*, uint64_t start, uint32_t owner);
bool gpu_heap_contains(const struct gpu_heap*, uint64_t start, uint64_t pages, uint32_t owner);
enum gpu_copy_engine { GPU_SDMA_52, GPU_C9B5 };
int gpu_copy_encode(enum gpu_copy_engine engine, const struct gpu_heap* va, uint32_t owner,
                    uint64_t src, uint64_t dst, uint32_t bytes, uint32_t* words, unsigned capacity);
/* One in-flight copy on an exclusively owned, initialized channel. Driver
 * memory (ring, commands and completion) stays mapped until channel teardown.
 * All addresses are GPU virtual. Caller serializes submissions and heap use. */
struct gpu_queue {
    enum gpu_copy_engine engine;
    struct gpu_heap* va;
    uint32_t owner, control_owner;
    volatile uint32_t *ring, *fence;
    unsigned entries;
    uint64_t position, fence_va;
    struct {
        volatile uint32_t *push, *get, *put, *doorbell;
        const volatile uint32_t* flush;
        uint64_t push_va;
        uint32_t token;
    } nv;
    struct {
        volatile uint64_t *read_bytes, *write_bytes, *doorbell;
    } amd;
    uint64_t source, target;
    uint32_t sequence;
    bool active;
};
int gpu_copy_submit(struct gpu_queue*, uint64_t src, uint64_t dst, uint32_t bytes);
int gpu_copy_poll(struct gpu_queue*);
uint64_t gpu_rebar_size(const volatile uint32_t* config, unsigned bar);
struct gpu_chip {
    uint32_t memory_mib, boot, gc, sdma, mp0, mp0_base;
    bool psp_ready;
};
struct gpu_reader {
    void* context;
    bool (*read)(void*, unsigned bar, uint64_t offset, void* dest, unsigned bytes);
    uint64_t aperture;
    uint8_t* scratch;
    unsigned size;
};
int gpu_amd_discover(const uint8_t*, unsigned size, struct gpu_chip*);
int gpu_chip_probe(uint16_t vendor, uint16_t device, const struct gpu_reader*, struct gpu_chip*);
void gpu_hardware_probe(void);
struct gpu_adapter {
    struct gpu_chip chip;
    int probe_error;
    uint16_t vendor, device;
    unsigned bar;
    uint64_t base, size;
    struct gpu_heap visible;
    struct gpu_span reserved[3];
    bool scanout;
};
bool gpu_claim_scanout(struct gpu_adapter*, uint64_t framebuffer, uint64_t bytes);
void gpu_pci_init(void);
void gpu_firmware_probe(void);
const char* gpu_firmware_state(uint16_t vendor);
const struct gpu_adapter* gpu_adapter_find(uint16_t vendor, uint16_t device);
const char* gpu_framebuffer_id(void);
#endif
