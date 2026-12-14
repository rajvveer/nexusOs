/* PSP v13 kernel-mode command transport for a provisioned Radeon.
 * The owner must reserve the trusted memory region before LOAD_IP_FW.
 * A failed/expired command leaves device-owned pages pinned until reset. */
#include "gpu_psp.h"
static bool mc_range(uint64_t address, unsigned bytes) {
    return address && !(address&4095) && bytes && address <= (1ULL<<48)-bytes;
}
static bool callbacks(const struct psp_io* io) {
    return io && io->read && io->write && io->ms && io->flush;
}
int psp_sdma_frame(struct psp_pages* p, uint64_t mc, unsigned wptr, uint32_t seq,
                   uint64_t image, unsigned bytes) {
    if (!p || !mc_range(mc,sizeof(*p)) || !mc_range(image,bytes) || bytes>1048576 ||
        (bytes&3) || (mc<image+bytes && image<mc+sizeof(*p)) ||
        !seq || wptr>=1024 || (wptr&15)) return -22;
    uint32_t* frame = p->ring+wptr;
    for (unsigned i=0;i<16;i++) frame[i]=0;
    for (unsigned i=0;i<256;i++) p->cmd[i]=0;
    uint64_t command=mc+4096, fence=mc+8192;
    frame[0]=command; frame[1]=command>>32;
    frame[3]=fence; frame[4]=fence>>32; frame[5]=seq;
    p->cmd[0]=1024; p->cmd[1]=1; p->cmd[2]=6;
    p->cmd[7]=image; p->cmd[8]=image>>32; p->cmd[9]=bytes;
    p->cmd[10]=9; /* SDMA0 */
    p->cmd[864/4]=0xffffffff; /* reject fence without response */
    p->fence[0]=0;
    return 0;
}
int psp_bind(struct psp_session* s, struct psp_pages* p, uint64_t mc, const struct psp_io* io) {
    if (!s || s->phase!=PSP_IDLE || !p || !mc_range(mc,sizeof(*p)) || !callbacks(io)) return -22;
    void* c=io->context;
    uint32_t alive=io->read(c,81);
    if (!alive || alive==0xffffffff) return -19;
    if ((io->read(c,64)&0x8000ffff)!=0x80000000) return -16;
    for (unsigned i=0;i<1024;i++) p->ring[i]=p->cmd[i]=p->fence[i]=0;
    *s=(struct psp_session){.pages=p,.mc=mc,.phase=PSP_BINDING};
    io->flush(c);
    io->write(c,69,mc); io->write(c,70,mc>>32); io->write(c,71,4096);
    io->write(c,64,2U<<16);
    uint64_t start=io->ms(c);
    for (unsigned i=0;i<50000000;i++) {
        uint64_t elapsed=io->ms(c)-start;
        if (elapsed>=2000) break;
        if (elapsed>=20) {
            uint32_t ack=io->read(c,64);
            if (ack==0xffffffff) return -19;
            if (ack>>31) {
                s->status=ack&65535;
                if (s->status || io->read(c,67)) { s->phase=PSP_ERROR; return -5; }
                s->phase=PSP_BOUND;
                return 0;
            }
        }
        __asm__ volatile("pause");
    }
    return -110;
}
int psp_load_sdma(struct psp_session* s, const struct psp_io* io, uint64_t image, unsigned bytes) {
    if (!s || s->phase!=PSP_BOUND || !callbacks(io)) return -22;
    void* c=io->context;
    unsigned ptr=io->read(c,67);
    if (ptr) return -16;
    struct psp_pages* p=s->pages;
    int rc=psp_sdma_frame(p,s->mc,ptr,s->seq+1,image,bytes);
    if (rc) return rc;
    s->seq++;
    s->phase=PSP_PENDING;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    io->flush(c);
    io->write(c,67,(ptr+16)%1024);
    uint64_t start=io->ms(c);
    for (unsigned i=0;i<50000000;i++) {
        if (__atomic_load_n(p->fence,__ATOMIC_ACQUIRE)==s->seq) {
            const volatile uint32_t* reply=p->cmd+864/4;
            s->status=reply[0];
            if (s->status) { s->phase=PSP_ERROR; return -5; }
            s->loaded=reply[2] | ((uint64_t)reply[3]<<32);
            s->phase=PSP_LOADED;
            return 0;
        }
        if (io->ms(c)-start>=2000) break;
        __asm__ volatile("pause");
    }
    return -110;
}
