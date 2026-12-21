#define NEXUS_HOSTED 1
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "../arch/x86_64/gpu_firmware.c"

#define GPU_FILE(k,name,size,sha) {k,name,size},
static const struct { enum image_kind kind; const char* name; unsigned size; } inputs[] = {
#include "../arch/x86_64/gpu_firmware.inc"
};

#include "../arch/x86_64/gpu_gsp.c"
#include "../arch/x86_64/gpu_psp.c"
struct psp_mock {
    struct psp_pages pages;
    unsigned mode, mbox[82], flush, now;
};
static uint32_t pread_reg(void* c,unsigned reg) {
    struct psp_mock* x=c;
    return x->mbox[reg];
}
static void pwrite_reg(void* c,unsigned reg,uint32_t value) {
    struct psp_mock* x=c;
    x->mbox[reg]=value;
    if (reg==64) {
        assert(x->flush==1 && value==0x20000 && x->mbox[69]==0xfffff000);
        assert(x->mbox[70]==1 && x->mbox[71]==4096);
        if (x->mode!=1) x->mbox[64]=0x80000000 | (x->mode==2);
    }
    if (reg==67) {
        uint32_t* r=x->pages.ring;
        uint32_t* cmd=x->pages.cmd;
        assert(x->flush==2 && value==16 && r[0]==0 && r[1]==2);
        assert(r[3]==4096 && r[4]==2 && r[5]==1 && !x->pages.fence[0]);
        assert(cmd[0]==1024 && cmd[1]==1 && cmd[2]==6 && cmd[10]==9);
        cmd[216]=x->mode==3;
        cmd[218]=0x120000; cmd[219]=3;
        x->pages.fence[0]=x->mode==4 ? 42 : r[5];
    }
}
static uint64_t pclock(void* c) {return ((struct psp_mock*)c)->now++;}
static void pflush(void* c) {((struct psp_mock*)c)->flush++;}
static void test_psp(const struct gpu_stage* sdma) {
    const uint64_t mc=0x1fffff000ULL;
    for (unsigned i=0;i<5;i++) {
        struct psp_mock x={.mode=i};
        struct psp_session s={0};
        struct psp_io io={&x,pread_reg,pwrite_reg,pclock,pflush};
        assert(psp_bind(&s,&x.pages,mc,&io)==-19);
        x.mbox[81]=1;
        assert(psp_bind(&s,&x.pages,mc,&io)==-16 && !x.flush);
        x.mbox[64]=0x80000000;
        assert(psp_bind(&s,&x.pages,mc,&io)==(i==1 ? -110 : i==2 ? -5 : 0));
        if (i==1 || i==2) { assert(s.phase!=PSP_BOUND); continue; }
        assert(psp_load_sdma(&s,&io,mc+4096,sdma->bytes)==-22);
        assert(psp_load_sdma(&s,&io,sdma->image,sdma->bytes)==(i==4 ? -110 : i==3 ? -5 : 0));
        assert(x.pages.cmd[7]==(uint32_t)sdma->image && x.pages.cmd[8]==sdma->image>>32);
        assert(x.pages.cmd[9]==sdma->bytes && (s.phase==PSP_LOADED)==(!i));
        if (!i) assert(s.loaded==0x300120000ULL);
        assert(psp_load_sdma(&s,&io,sdma->image,sdma->bytes)==-22);
    }
    puts("PASS Radeon simulated PSP kernel ring, pinned SDMA, bad status and stale fence");
}
struct registers {
    uint32_t now, pending, status, busy, locked, mbox, reply[5], words[217], n, r, writes;
    bool posted;
};
static uint32_t regread(void* ctx, unsigned reg) {
    struct registers* m=ctx;
    switch (reg) {
    case FSP_STATUS: return m->status;
    case CMD_HEAD: case MSG_HEAD: return 0;
    case CMD_TAIL: return m->busy;
    case MSG_TAIL: return m->posted ? m->pending : 0;
    case EMEM_DATA: assert(m->r<5); return m->reply[m->r++];
    case GSP_MAIL0: return m->mbox;
    case GSP_MAIL1: return 0;
    case GSP_HWCFG: return m->locked;
    default: abort();
    }
}
static void regwrite(void* ctx,unsigned reg,uint32_t value) {
    struct registers* m=ctx;
    m->writes++;
    switch (reg) {
    case EMEM_CTL: assert(value==(m->posted ? 1U<<25 : 1U<<24)); break;
    case EMEM_DATA: assert(m->n<217); m->words[m->n++]=value; break;
    case CMD_TAIL: assert(value==864 && m->n==217); break;
    case CMD_HEAD: assert(!value && m->n==217); m->posted=true; break;
    case MSG_HEAD: case MSG_TAIL: assert(!value && m->r==5); break;
    default: abort();
    }
}
static uint64_t tick(void* ctx) { return ((struct registers*)ctx)->now++; }
static uint64_t rd64(const uint8_t* p) { return u32(p) | ((uint64_t)u32(p+4)<<32); }
static void test_gsp(struct gsp_images* f) {
    struct gsp_launch cold={0};
    uint8_t* block=malloc(GSP_WORK_BYTES);
    uint64_t bus=0x241000000ULL;
    assert(block);
    assert(gsp_prepare(&cold,f,12288,block,bus,GSP_WORK_BYTES-1)==-22);
    assert(gsp_prepare(&cold,f,12288,block,bus+1,GSP_WORK_BYTES)==-22);
    assert(!gsp_prepare(&cold,f,12288,block,bus,GSP_WORK_BYTES));
    assert(rd64(block+16)==f->radix && rd64(block+32)==f->boot);
    assert(rd64(block+72)==f->signature && rd64(block+4096+16)==bus);
    assert(rd64(block+4096+48)==bus+8192 && rd64(block+12288)==bus+52*4096);
    for (unsigned j=0;j<129;j++) assert(rd64(block+52*4096+8*j)==bus+(52+j)*4096);
    for (unsigned i=0;i<11;i++) {
        struct gsp_launch l=cold;
        struct registers m={.status=255,.pending=16,.reply={0xc0000000,0x1510de7e,1,0x14,0}};
        struct gsp_io io={&m,regread,regwrite,tick};
        int rc=0;
        switch(i) {
        case 1: m.status=0; rc=-110; break;
        case 2: m.busy=4; rc=-16; break;
        case 3: m.pending=0; rc=-110; break;
        case 4: m.pending=20; rc=-74; break;
        case 5: m.reply[1]^=256; rc=-74; break;
        case 6: m.reply[3]=0; rc=-74; break;
        case 7: m.reply[4]=99; rc=-5; break;
        case 8: m.mbox=5; rc=-5; break;
        case 9: m.locked=1<<13; rc=-110; break;
        case 10: m.status=0xffffffff; rc=-19; break;
        }
        assert(gsp_submit(&l,&io)==rc);
        assert((l.phase==GSP_FMC_READY)==(!rc));
        if (i==1 || i==2 || i==10) { assert(!m.writes); continue; }
        assert(gsp_submit(&l,&io)==-22);
        assert(m.n==217 && m.words[2]==((860U<<16)|2));
        const uint8_t* packet=(uint8_t*)m.words;
        assert(rd64(packet+12)==f->fmc && rd64(packet+860)==bus+4096);
        assert(!memcmp(packet+44,f->hash,48) && !memcmp(packet+92,f->key,97));
        assert(!memcmp(packet+476,f->sig,96));
        if (i==7 || i==8) assert(l.error==(i==7 ? 99 : 5));
    }
    free(block);
    puts("PASS GB205 pinned firmware boot layout and 11 simulated FSP register cases");
}
int main(void) {
    struct gsp_images bundle={0};
    uint8_t* held[3]={0};
    for (unsigned i = 0; i < sizeof(inputs)/sizeof(*inputs); i++) {
        const char* name = inputs[i].name;
        enum image_kind kind = inputs[i].kind;
        unsigned n = inputs[i].size;
        uint8_t* b = malloc(n);
        FILE* f = fopen(name,"rb");
        assert(f && b && fread(b,1,n,f) == n && fgetc(f) == EOF);
        fclose(f);
        struct gpu_image view;
        assert(gpu_image_parse(kind,b,n,&view));
        printf("PASS %s payload %u signature %u\n",name,view.bytes,view.signature_bytes);
        assert(view.offset <= n && view.bytes <= n-view.offset);
        struct gpu_stage layout;
        unsigned bytes = stage_bytes(kind,&view);
        uint8_t* mem = malloc(bytes);
        const uint64_t dma = 0x128000000ULL+(uint64_t)i*0x8000000;
        assert(mem && !stage_payload(kind,&view,b,n,mem,dma,bytes-1,&layout));
        assert(!stage_payload(kind,&view,b,n,mem,dma+1,bytes,&layout));
        assert(!stage_payload(kind,&view,b,n,mem,1ULL<<48,bytes,&layout));
        assert(stage_payload(kind,&view,b,n,mem,dma,bytes,&layout));
        assert(layout.image >= dma && layout.image-dma+view.bytes <= bytes);
        assert(!memcmp(mem+(layout.image-dma),b+view.offset,view.bytes));
        if (view.signature_bytes) {
            assert(layout.signature >= layout.image+view.bytes);
            assert(!memcmp(mem+(layout.signature-dma),b+view.signature,view.signature_bytes));
        }
        if (kind == GSP) {
            assert(layout.root == dma && layout.pages == 15513);
            const uint64_t* table = (const uint64_t*)mem;
            assert(*table == dma+4096 && table[1] == 0);
            for (unsigned i = 0; i < layout.pages; i++) {
                uint64_t next = table[512+i/512];
                assert(next == dma+8192+(i/512)*4096);
                assert(table[(next-dma)/8+i%512] == layout.image+i*4096);
            }
            assert(!table[1024+layout.pages]);
            puts("PASS GB205 GSP radix3 mapping, 15513 pages and separate signature");
        } else if (kind == GC || kind == SDMA) {
            if (kind==SDMA) test_psp(&layout);
            assert(layout.root == dma);
            const uint64_t* pte = (const uint64_t*)mem;
            for (unsigned i = 0; i < layout.pages; i++)
                assert(pte[i] == ((layout.image+i*4096) | 0x3000000000027ULL));
            assert(!pte[layout.pages]);
            for (unsigned i = view.bytes; i < layout.pages*4096; i++)
                assert(mem[layout.image-dma+i] == 0);
        } else assert(!layout.root);
        if (kind<=BOOTLOADER) {
            collect_gsp(&bundle,kind,&view,b,&layout);
            held[kind]=mem;
        } else free(mem);
        assert(!gpu_image_parse(kind,b,31,&view));
        assert(!gpu_image_parse(kind,b,n/2,&view));
        if (kind == FMC || kind == GSP) {
            unsigned pos = kind == GSP ? 40 : 32;
            unsigned row = u32(b+pos) + (kind == GSP ? 4*64 : 3*40);
            b[row] = 0;
            assert(!gpu_image_parse(kind,b,n,&view));
            memset(b+pos,255,4);
            assert(!gpu_image_parse(kind,b,n,&view));
        } else {
            memset(b+(kind == BOOTLOADER ? 68 : 24),255,4);
            assert(!gpu_image_parse(kind,b,n,&view));
        }
        free(b);
    }
    test_gsp(&bundle);
    for (unsigned j=0;j<3;j++) free(held[j]);
    puts("PASS firmware payload bounds, wrong signature section and truncated images");
}
