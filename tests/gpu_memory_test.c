/* Host-side tests of the kernel allocator and the read-only PCIe capability walk. */
#define NEXUS_HOSTED 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../arch/x86_64/gpu_memory.c"
#include "../arch/x86_64/gpu_discovery.c"
#include "../arch/x86_64/gpu_queue.c"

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
static void copies(void) {
    struct gpu_span ranges[2];
    struct gpu_heap va = {.spans=ranges,.capacity=2,.pages=1ULL<<36};
    const uint64_t src = 0xfffff000ULL, dst = 0x200000000ULL;
    assert(gpu_heap_reserve(&va,src>>12,1025,42));
    assert(gpu_heap_reserve(&va,dst>>12,1025,42));
    uint32_t w[19] = {0};
    const uint32_t bytes = 4194305;
    w[0] = w[18] = 0xdeadbeef;
    assert(gpu_copy_encode(GPU_C9B5,&va,42,src,dst,bytes,w,17) == -28);
    assert(gpu_copy_encode(GPU_SDMA_52,&va,16,src,dst,bytes,w,19) == -13);
    assert(gpu_copy_encode(GPU_C9B5,&va,42,src,src+3,100,w,19) == -22);
    assert(gpu_copy_encode(GPU_C9B5,&va,42,src,dst,1025*4096+1,w,19) == -13);
    assert(gpu_copy_encode(GPU_C9B5,&va,42,src,~0ULL,1,w,19) == -13);
    assert(w[0] == 0xdeadbeef);
    assert(gpu_copy_encode(GPU_C9B5,&va,42,src,dst,bytes,w,19) == 18);
    assert(w[0] == 0x20040100 && w[1] == 0 && w[2] == src && w[3] == 2 && !w[4]);
    assert(w[5] == 0x20010106 && w[6] == 4194304 && w[7] == 0x200100c0 && w[8] == 0x186);
    assert(w[10] == 1 && w[11] == 0x3ff000 && w[15] == 1 && w[18] == 0xdeadbeef);
    assert(gpu_copy_encode(GPU_SDMA_52,&va,42,src,dst,bytes,w,19) == 14);
    assert(w[0] == 1 && w[1] == 4194303 && !w[2] && w[3] == src && !w[4] && !w[5] && w[6] == 2);
    assert(w[7] == 1 && !w[8] && w[10] == 0x3ff000 && w[11] == 1 && w[12] == 0x400000 && w[13] == 2);
    puts("PASS Blackwell C9B5 and Radeon SDMA 5.2 packet encoding, address limits and ownership");
}
static uint8_t discovery[10240], scratch[10240];
static void set16(uint8_t* p, unsigned x) { p[0] = x; p[1] = x>>8; }
static void finish_discovery(void) {
    unsigned list = discovery[4] == 2 ? 16 : 12;
    set16(discovery+list+2,checksum(discovery+80,half(discovery+10)-80));
    set16(discovery+8,checksum(discovery+10,half(discovery+10)-10));
}
static void amd_table(bool wide, unsigned rev) {
    memset(discovery,0,sizeof(discovery));
    uint8_t* t = discovery+80;
    unsigned len = wide ? 132 : 120;
    memcpy(discovery,"\x07\x14\x21\x28",4);
    discovery[4] = wide ? 2 : 1;
    if (wide) discovery[12] = 1;
    discovery[wide ? 16 : 12] = 80;
    set16(discovery+10,80+len);
    memcpy(t,"IPDS",4);
    t[4] = wide ? 4 : 3;
    t[6] = len; t[12] = 1; t[16] = 160;
    t[78] = wide;
    t[82] = 3;
    uint8_t* gc = t+84;
    uint8_t* dma = gc+(wide ? 16 : 12);
    gc[0] = 11; gc[3] = 1; gc[4] = 10; gc[5] = 3; gc[6] = 6;
    dma[0] = 42; dma[3] = 1; dma[4] = 5; dma[5] = 2; dma[6] = rev;
    uint8_t* mp = dma+(wide ? 16 : 12);
    mp[0] = 255; mp[3] = 1; mp[4] = 13; mp[6] = 5;
    mp[9] = 0x60; mp[10] = 1;
    if (wide) mp[11] = 0xc0;
    finish_discovery();
}
static unsigned reads;
static uint32_t boot, memory, sos=1, mailbox=0x80000000;
static bool hardware_read(void* ctx, unsigned bar, uint64_t reg, void* out, unsigned size) {
    assert(ctx == &reads);
    reads++;
    if (size == 10240) {
        assert(!bar && reg == ((uint64_t)memory<<20)-65536);
        memcpy(out,discovery,size);
    } else if (bar==5 && reg>=0x58000) {
        assert(size==4 && (reg==0x58244 || reg==0x58200));
        memcpy(out,reg==0x58244 ? &sos : &mailbox,4);
    } else {
        assert(size == 4 && ((!bar && (!reg || reg == 0x1183a4)) || (bar == 5 && reg == 0x378c)));
        memcpy(out,reg ? &memory : &boot,4);
    }
    return true;
}
static void probe(void) {
    struct gpu_reader bus = {&reads,hardware_read,1ULL<<30,scratch,sizeof(scratch)};
    struct gpu_chip chip = {0};
    boot = 0x1b5000a1; memory = 12288;
    assert(!gpu_chip_probe(0x10de,0x2f04,&bus,&chip) && chip.boot == boot && chip.memory_mib == 12288);
    boot = 0xffffffff;
    assert(gpu_chip_probe(0x10de,0x2f04,&bus,&chip) == -19 && reads == 3);
    assert(gpu_chip_probe(0x1002,0x13c0,&bus,&chip) == -34 && reads == 4);
    memory = 512;
    for (unsigned i = 0; i < 2; i++) {
        amd_table(i,6+i);
        assert(!gpu_chip_probe(0x1002,0x13c0,&bus,&chip));
        assert(chip.gc == 0x0a0306 && chip.sdma == 0x050206+i && chip.memory_mib == 512);
        assert(chip.mp0==0x0d0005 && chip.mp0_base==0x16000 && chip.psp_ready);
        mailbox |= 3;
        assert(!gpu_chip_probe(0x1002,0x13c0,&bus,&chip) && !chip.psp_ready);
        mailbox=0x80000000;
        sos=0xffffffff;
        assert(!gpu_chip_probe(0x1002,0x13c0,&bus,&chip) && !chip.psp_ready);
        sos=1;
        unsigned mp=i ? 196 : 188;
        discovery[mp+10]=2;
        finish_discovery();
        assert(!gpu_chip_probe(0x1002,0x13c0,&bus,&chip) && !chip.psp_ready);
        amd_table(i,6+i);
        for (unsigned n = 0; n < half(discovery+10); n++)
            assert(gpu_amd_discover(discovery,n,&chip) == -74);
        discovery[168] ^= 1;
        assert(gpu_amd_discover(discovery,sizeof(discovery),&chip) == -74);
        finish_discovery();
        assert(gpu_amd_discover(discovery,sizeof(discovery),&chip) == -95);
        discovery[167] = 255;
        finish_discovery();
        assert(gpu_amd_discover(discovery,sizeof(discovery),&chip) == -74);
        assert(chip.sdma == 0x050206+i);
    }
    puts("PASS GB205 BOOT0 and memory registers, Radeon IP discovery, SDMA variants and malformed tables");
}
static void queue_tests(void) {
    struct gpu_span spans[6];
    struct gpu_heap va = {.spans=spans,.capacity=6,.pages=1ULL<<30};
    assert(gpu_heap_reserve(&va,16,2,7));
    assert(gpu_heap_reserve(&va,64,1,7));
    assert(gpu_heap_reserve(&va,99,2,8));
    volatile uint32_t ring[32] = {0}, fence = 0, push[13] = {0};
    volatile uint32_t get = 0, put = 15, submit = 0;
    volatile uint64_t read = 0, write = 48, bell = 0;
    struct gpu_queue q = {
        .va=&va,.owner=7,.control_owner=8,.ring=ring,.entries=16,
        .fence=&fence,.fence_va=99*4096,.position=12,.sequence=0xffffffffU,
        .amd={&read,&write,&bell},.nv={push,&get,&put,&submit,NULL,100*4096,0x1515}
    };
    assert(gpu_copy_submit(&q,0x10000,0x40000,8) == -11 && !bell && !q.active);
    read = 48;
    assert(gpu_copy_submit(&q,0x10000,99*4096,8) == -13 && !bell);
    assert(!gpu_copy_submit(&q,0x10000,0x40000,8));
    assert(ring[12] == 1 && ring[13] == 7 && ring[15] == 0x10000 && ring[1] == 0x40000);
    assert(ring[3] == 0x30005 && ring[4] == 99*4096 && !ring[5] && ring[6] == 1 && !ring[7]);
    assert(bell == 96 && write == 96 && gpu_copy_poll(&q) == -11);
    assert(gpu_copy_submit(&q,0x10000,0x40000,8) == -16);
    assert(!gpu_heap_free(&va,16,7) && !gpu_heap_free(&va,64,7));
    assert(gpu_heap_reserve(&va,2,1,7)); /* shifts the span indexes */
    fence = 1;
    assert(!gpu_copy_poll(&q) && gpu_copy_poll(&q) == -22);
    assert(gpu_heap_free(&va,64,7));
    q.engine = GPU_C9B5;
    q.position = 15;
    assert(gpu_copy_submit(&q,0x10004,0x11008,4) == -11 && !submit);
    get = 15;
    q.nv.push_va = q.fence_va;
    assert(gpu_copy_submit(&q,0x10004,0x11008,4) == -22 && !submit);
    q.nv.push_va = 100*4096;
    assert(!gpu_copy_submit(&q,0x10004,0x11008,4));
    assert(put == 0 && submit == 0x1515 && ring[30] == 100*4096 && ring[31] == 13U<<10);
    assert(push[0] == 0x20030090 && push[2] == 99*4096 && push[3] == 2);
    assert(push[6] == 0x10004 && push[8] == 0x11008 && push[10] == 4 && push[12] == 0x18e);
    assert(!fence);
    fence = 1;
    assert(gpu_copy_poll(&q) == -11 && !gpu_heap_free(&va,16,7));
    fence = push[3];
    assert(!gpu_copy_poll(&q) && gpu_heap_free(&va,16,7));
    puts("PASS simulated SDMA and Blackwell queues, doorbell values, wrap, stale fences and pinned ranges");
}
int main(void) {
    queue_tests();
    probe();
    copies();
    allocations();
    adapter(0, 8, 0x100000000ULL);
    adapter(1, 14, 0x800000000ULL);
    return 0;
}
