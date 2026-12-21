/* GB205 FSP transport and GSP-FMC boot structures. This code only
 * negotiates first-stage boot. RM readiness is a separate event. */
#include "gpu_gsp.h"
enum {
    FSP_STATUS=0x200bc, EMEM_CTL=0x8f2ac0, EMEM_DATA=0x8f2ac4,
    CMD_HEAD=0x8f2c00, CMD_TAIL=0x8f2c04, MSG_HEAD=0x8f2c80, MSG_TAIL=0x8f2c84,
    GSP_MAIL0=0x110040, GSP_MAIL1=0x110044, GSP_HWCFG=0x1100f4
};
static void put32(uint8_t* p, uint32_t n) {
    for (unsigned i=0;i<4;i++) p[i] = (uint8_t)(n>>(8*i));
}
static void put64(uint8_t* p, uint64_t n) {
    put32(p,(uint32_t)n); put32(p+4,(uint32_t)(n>>32));
}
static void region(uint8_t* p, const char* name, uint64_t address, unsigned size) {
    uint64_t id = 0;
    while (*name) id = (id<<8) | (uint8_t)*name++;
    put64(p,id); put64(p+8,address); put64(p+16,size);
    p[24] = 1; p[25] = 1;
}
static bool aligned(uint64_t bus) {
    return bus && !(bus&4095) && bus <= (1ULL<<48)-4096;
}
int gsp_prepare(struct gsp_launch* launch, const struct gsp_images* f, uint32_t mb,
                uint8_t* work, uint64_t dma, unsigned bytes) {
    if (!launch || launch->phase != GSP_EMPTY || !f || !work || bytes < GSP_WORK_BYTES ||
        !aligned(dma) || dma > (1ULL<<48)-GSP_WORK_BYTES ||
        !aligned(f->fmc) || !aligned(f->boot) || !aligned(f->radix) || !aligned(f->signature) ||
        !f->fw_size || f->fw_size > 64U<<20 || f->boot_size > 1U<<20 ||
        f->code >= f->boot_size || f->data >= f->boot_size || f->manifest >= f->boot_size ||
        mb < 512 || mb > 65536) return -22;
    /* Pages 0..3 are WPR metadata, FMC arguments, LibOS regions, RM args.
     * 4..51 hold the three logs. 52..180 are the PTE list and two queues. */
    for (unsigned i=0;i<GSP_WORK_BYTES;i++) work[i] = 0;
    uint8_t* meta = work;
    put64(meta,0xdc3aae21371a60b3ULL); put64(meta+8,1);
    put64(meta+16,f->radix); put64(meta+24,f->fw_size);
    put64(meta+32,f->boot); put64(meta+40,f->boot_size);
    put64(meta+48,f->code); put64(meta+56,f->data); put64(meta+64,f->manifest);
    put64(meta+72,f->signature); put64(meta+80,4096);
    put64(meta+104,0x220000);
    unsigned per_gb = (((mb+1023)/1024)*96+1023)/1024;
    put64(meta+128,(uint64_t)(22+14+96+per_gb)<<20);
    put64(meta+160,1U<<20); put64(meta+192,128U<<10);
    put32(meta+244,0x1820000);
    uint8_t* params = work+4096;
    put32(params+8,1); put32(params+12,256); put64(params+16,dma);
    params[36] = 1; put32(params+40,2); put64(params+48,dma+8192);
    uint8_t* regions = work+8192;
    const char* names[3] = {"LOGINIT","LOGINTR","LOGRM"};
    for (unsigned i=0;i<3;i++) {
        unsigned off = (4+16*i)*4096;
        region(regions+32*i,names[i],dma+off,65536);
        for (unsigned j=0;j<16;j++) put64(work+off+8+8*j,dma+off+j*4096);
    }
    region(regions+96,"RMARGS",dma+12288,4096);
    uint8_t* rm = work+12288;
    unsigned shared = 52*4096;
    put64(rm,dma+shared); put32(rm+8,129);
    put64(rm+16,4096); put64(rm+24,65*4096); rm[48] = 1;
    for (unsigned i=0;i<129;i++) put64(work+shared+i*8,dma+shared+i*4096);
    uint8_t* cmd = work+shared+4096;
    put32(cmd+4,0x40000); put32(cmd+8,4096); put32(cmd+12,63);
    put32(cmd+20,1); put32(cmd+24,32); put32(cmd+28,4096);

    /* MCTP vendor-defined message, version 2 chain-of-trust envelope.
     * Its two 384-byte slots are zero padded after the signed material. */
    *launch = (struct gsp_launch){.args=dma+4096};
    uint8_t* p = (uint8_t*)launch->packet;
    put32(p,0xc0000000); put32(p+4,0x1410de7e);
    put32(p+8,(860U<<16)|2); put64(p+12,f->fmc);
    put64(p+32,0x1c00000); put32(p+40,1U<<20);
    for (unsigned i=0;i<48;i++) p[44+i] = f->hash[i];
    for (unsigned i=0;i<97;i++) p[92+i] = f->key[i];
    for (unsigned i=0;i<96;i++) p[476+i] = f->sig[i];
    put64(p+860,launch->args);
    launch->phase = GSP_PREPARED;
    return 0;
}
static int wait_register(const struct gsp_io* io, unsigned reg, uint32_t value, unsigned timeout) {
    uint64_t start = io->ms(io->context);
    for (unsigned i=0;i<50000000;i++) {
        uint32_t state = io->read(io->context,reg);
        if (state == 0xffffffff) return -19;
        if (state == value) return 0;
        if (io->ms(io->context)-start >= timeout) break;
        __asm__ volatile("pause");
    }
    return -110;
}
int gsp_ready(const struct gsp_io* io) {
    if (!io || !io->read || !io->ms) return -22;
    return wait_register(io,FSP_STATUS,0xff,4000);
}
int gsp_submit(struct gsp_launch* launch, const struct gsp_io* io) {
    if (!launch || launch->phase != GSP_PREPARED || !io || !io->write) return -22;
    int rc = gsp_ready(io);
    if (rc) return rc;
    void* ctx = io->context;
    if (io->read(ctx,CMD_HEAD) || io->read(ctx,CMD_TAIL) ||
        io->read(ctx,MSG_HEAD) || io->read(ctx,MSG_TAIL)) return -16;
    io->write(ctx,EMEM_CTL,1U<<24);
    for (unsigned i=0;i<sizeof(launch->packet)/4;i++) io->write(ctx,EMEM_DATA,launch->packet[i]);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    launch->phase = GSP_POSTED;
    io->write(ctx,CMD_TAIL,sizeof(launch->packet)-4);
    io->write(ctx,CMD_HEAD,0);
    uint64_t start = io->ms(ctx);
    for (unsigned i=0;;i++) {
        uint32_t head = io->read(ctx,MSG_HEAD), tail = io->read(ctx,MSG_TAIL);
        if (head == 0xffffffff || tail == 0xffffffff) return -19;
        if (head != tail) {
            if (head || tail != 16) return -74;
            break;
        }
        if (i >= 50000000 || io->ms(ctx)-start >= 1000) return -110;
        __asm__ volatile("pause");
    }
    uint32_t reply[5];
    io->write(ctx,EMEM_CTL,1U<<25);
    for (unsigned i=0;i<5;i++) reply[i] = io->read(ctx,EMEM_DATA);
    io->write(ctx,MSG_TAIL,0); io->write(ctx,MSG_HEAD,0);
    if ((reply[0]&0xc0000000) != 0xc0000000 || (reply[1]&~128U) != 0x1510de7e ||
        reply[3] != 0x14) return -74;
    launch->error = reply[4];
    if (launch->error) return -5;
    launch->phase = GSP_ACCEPTED;
    start = io->ms(ctx);
    for (unsigned i=0;i<50000000;i++) {
        uint32_t lo = io->read(ctx,GSP_MAIL0);
        if (lo == 0xffffffff) return -19;
        if ((lo & 0xffffff00) != 0xbadf4100) {
            if (lo && (((uint64_t)io->read(ctx,GSP_MAIL1)<<32)|lo) != launch->args) {
                launch->error = lo;
                return -5;
            }
            if (!lo && !(io->read(ctx,GSP_HWCFG)&(1U<<13))) {
                launch->phase = GSP_FMC_READY;
                return 0;
            }
        }
        if (io->ms(ctx)-start >= 4000) break;
        __asm__ volatile("pause");
    }
    return -110;
}
