/* x86-64 copy submission for a configured SDMA ring or a Blackwell
 * C9B5 channel. Never derive a doorbell, token or VA from a PCI ID.
 * Do not release the buffer pins on timeout. A reset must first stop DMA. */
#include "gpu_memory.h"

static struct gpu_span* allocation(struct gpu_queue* q, uint64_t address) {
    uint64_t page = address >> 12;
    for (unsigned i = 0; i < q->va->count; i++) {
        struct gpu_span* s = q->va->spans+i;
        if (s->owner == q->owner && page >= s->start && page-s->start < s->pages) return s;
    }
    return NULL;
}
static void publish(void) { __asm__ volatile("sfence" ::: "memory"); }
static bool control(const struct gpu_queue* q, uint64_t address, unsigned bytes) {
    return !(address & 3) && address < (1ULL<<48) && (address & 4095)+bytes <= 4096 &&
        gpu_heap_contains(q->va,address>>12,1,q->control_owner);
}
int gpu_copy_submit(struct gpu_queue* q, uint64_t src, uint64_t dst, uint32_t bytes) {
    if (!q || !q->ring || !q->fence || !q->va || !q->va->spans ||
        q->entries < 16 || q->entries > 65536 || (q->entries & (q->entries-1)) ||
        q->control_owner == q->owner || !control(q,q->fence_va,4)) return -22;
    if (q->active) return -16;
    if (bytes > (1U<<22)) return -7;
    uint32_t cmd[16] = {0};
    int n = gpu_copy_encode(q->engine,q->va,q->owner,src,dst,bytes,cmd,9);
    if (n < 0) return n;
    uint32_t seq = q->sequence+1;
    if (!seq) seq = 1;
    unsigned mask = q->entries-1, slot = q->position & mask;
    if (q->engine == GPU_C9B5) {
        if (!q->nv.push || !q->nv.get || !q->nv.put || !q->nv.doorbell ||
            q->nv.push_va >= (1ULL<<40) || !control(q,q->nv.push_va,52) ||
            (q->nv.push_va>>12) == (q->fence_va>>12)) return -22;
        unsigned get = *q->nv.get;
        if (get > mask || *q->nv.put != slot) return -5;
        if (((slot+1)&mask) == get) return -11;
    } else {
        if (!q->amd.read_bytes || !q->amd.write_bytes || !q->amd.doorbell ||
            (q->position & 3) || q->position > (~0ULL>>2)-12) return -22;
        uint64_t read = *q->amd.read_bytes;
        if ((read & 3) || read > q->position*4 || *q->amd.write_bytes != q->position*4) return -5;
        if (q->position-(read>>2) >= q->entries-12) return -11;
    }
    struct gpu_span* from = allocation(q,src);
    struct gpu_span* to = allocation(q,dst);
    if (!from || !to || from->pins >= 0xfffffffeU || to->pins >= 0xfffffffeU) return -16;
    from->pins++; to->pins++;
    q->source = src; q->target = dst;
    q->active = true;
    q->sequence = seq;
    *q->fence = 0;
    if (q->engine == GPU_C9B5) {
        /* Program a one-word release at the end of this copy. GPFIFO
         * consumes a 40-bit push address and a length in 32-bit words. */
        q->nv.push[0] = 0x20030090;
        q->nv.push[1] = (uint32_t)(q->fence_va>>32);
        q->nv.push[2] = (uint32_t)q->fence_va;
        q->nv.push[3] = seq;
        cmd[8] |= 8;
        for (unsigned i = 0; i < 9; i++) q->nv.push[4+i] = cmd[i];
        q->ring[2*slot] = (uint32_t)q->nv.push_va;
        q->ring[2*slot+1] = (uint32_t)(q->nv.push_va>>32) | (13U<<10);
        publish();
        if (q->nv.flush) (void)*q->nv.flush;
        q->position = (slot+1)&mask;
        *q->nv.put = (uint32_t)q->position;
        publish();
        *q->nv.doorbell = q->nv.token;
    } else {
        /* One seven-word COPY, a four-word uncached FENCE, then NOP
         * to end the packet group on a 16-byte boundary. */
        cmd[7] = 0x30005;
        cmd[8] = (uint32_t)q->fence_va;
        cmd[9] = (uint32_t)(q->fence_va>>32);
        cmd[10] = seq;
        for (unsigned i = 0; i < 12; i++) q->ring[(slot+i)&mask] = cmd[i];
        q->position += 12;
        publish();
        *q->amd.write_bytes = q->position*4;
        publish();
        *q->amd.doorbell = q->position*4;
    }
    return 0;
}
int gpu_copy_poll(struct gpu_queue* q) {
    if (!q || !q->active) return -22;
    if (__atomic_load_n(q->fence,__ATOMIC_ACQUIRE) != q->sequence) return -11;
    struct gpu_span* from = allocation(q,q->source);
    struct gpu_span* to = allocation(q,q->target);
    if (!from || !to || !from->pins || !to->pins || (from == to && from->pins < 2)) return -5;
    from->pins--; to->pins--;
    q->active = false;
    return 0;
}
