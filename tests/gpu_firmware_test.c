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

int main(void) {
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
        const uint64_t dma = 0x128000000ULL;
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
            assert(layout.root == dma);
            const uint64_t* pte = (const uint64_t*)mem;
            for (unsigned i = 0; i < layout.pages; i++)
                assert(pte[i] == ((layout.image+i*4096) | 0x3000000000027ULL));
            assert(!pte[layout.pages]);
            for (unsigned i = view.bytes; i < layout.pages*4096; i++)
                assert(mem[layout.image-dma+i] == 0);
        } else assert(!layout.root);
        free(mem);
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
    puts("PASS firmware payload bounds, wrong signature section and truncated images");
}
