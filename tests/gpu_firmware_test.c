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
