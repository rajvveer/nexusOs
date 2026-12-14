/* Inspect the selected vendor image without enabling a DMA engine. All
 * file offsets refer to host memory, never to physical GPU addresses. */
#include "gpu_memory.h"

enum image_kind { GSP, FMC, BOOTLOADER, GC, SDMA };
struct gpu_image {
    uint32_t offset, bytes, signature, signature_bytes;
};
static unsigned u16(const uint8_t* b) { return b[0] | ((unsigned)b[1] << 8); }
static unsigned u32(const uint8_t* b) { return u16(b) | (u16(b+2) << 16); }
static bool fits(unsigned size, unsigned offset, unsigned length) {
    return offset <= size && length <= size - offset;
}
static bool equals(const uint8_t* p, unsigned n, const char* text) {
    while (n && *text && *p == (unsigned char)*text) { n--; p++; text++; }
    return n && !*p && !*text;
}
static bool sections(const uint8_t* b, unsigned n, bool gsp, struct gpu_image* view) {
    unsigned stride = gsp ? 64 : 40;
    if (n < 64 || u32(b) != 0x464c457f || b[4] != (gsp ? 2 : 1) ||
        b[5] != 1 || b[6] != 1 || (gsp && (u16(b+18) != 243 || u32(b+44)))) return false;
    const uint8_t* h = b + (gsp ? 58 : 46);
    unsigned table = u32(b + (gsp ? 40 : 32)), count = u16(h+2), strings = u16(h+4);
    if (u16(h) != stride || strings >= count || !fits(n,table,stride*count)) return false;
    const uint8_t* first = b + table;
    unsigned field = gsp ? 24 : 16;
    const uint8_t* names = first + stride*strings + field;
    unsigned start = u32(names), length = u32(names + (gsp ? 8 : 4));
    if (!fits(n,start,length)) return false;
    bool version = !gsp, hash = gsp, key = gsp;
    for (unsigned i = 0; i < count; i++) {
        const uint8_t* row = first + i*stride;
        unsigned index = u32(row), off = u32(row+field), size = u32(row+field+(gsp ? 8 : 4));
        if (index >= length || !fits(n,off,size) ||
            (gsp && (u32(row+field+4) || u32(row+field+12)))) return false;
        const uint8_t* name = b + start + index;
        unsigned left = length - index;
        if (equals(name,left,gsp ? ".fwimage" : "image")) {
            if (view->bytes || !size || off < 52) return false;
            view->offset = off;
            view->bytes = size;
        } else if (equals(name,left,gsp ? ".fwsignature_gb20x" : "signature")) {
            if (view->signature_bytes || size != (gsp ? 4096U : 96U)) return false;
            view->signature = off;
            view->signature_bytes = size;
        } else if (gsp && equals(name,left,".fwversion")) {
            version = size == 8 && equals(b+off,size,"570.144");
        } else if (!gsp && equals(name,left,"hash")) hash = size == 48;
        else if (!gsp && equals(name,left,"publickey")) key = size == 97;
    }
    return version && hash && key && view->bytes && view->signature_bytes &&
        (view->offset + view->bytes <= view->signature || view->signature + view->signature_bytes <= view->offset);
}
static bool gpu_image_parse(enum image_kind kind, const uint8_t* b, unsigned n, struct gpu_image* out) {
    if (!b || !out || n < 32) return false;
    struct gpu_image view = {0};
    if (kind == GSP || kind == FMC) {
        if (!sections(b,n,kind == GSP,&view)) return false;
    } else if (kind == BOOTLOADER) {
        /* Blackwell's outer header gives padded size. Only file-backed bytes
         * may be read, even when the tail of the last 256-byte page is absent. */
        if (u32(b) != 0x10de || u32(b+4) != 1 || u32(b+8) < n || u32(b+8)-n >= 256 ||
            u32(b+12) != 24 || u32(b+16) != 108 || n <= 108 || u32(b+20) != n-108 ||
            u32(b+24) != 5) return false;
        view.offset = 108; view.bytes = n-108;
        for (unsigned i = 60; i < 84; i += 8)
            if (!fits(view.bytes,u32(b+i-4),u32(b+i))) return false;
    } else if (kind == GC || kind == SDMA) {
        if (u32(b) != n || u32(b+4) < 32 || u32(b+4) > u32(b+24) ||
            u16(b+12) != (kind == GC ? 10 : 5) || u16(b+14) != (kind == GC ? 3 : 2)) return false;
        view.offset = u32(b+24); view.bytes = u32(b+20);
        if (!view.bytes || ((view.offset | view.bytes) & 3) || !fits(n,view.offset,view.bytes)) return false;
    } else return false;
    *out = view;
    return true;
}

/* Layout in contiguous, page-aligned DMA memory. The GPU is never given
 * ownership in the discovery path. Caller must keep memory alive for the
 * duration of any subsequent handoff and supply a translated bus address. */
struct gpu_stage {
    uint64_t image, signature, root;
    unsigned pages, bytes, signature_bytes;
};
static unsigned stage_bytes(enum image_kind kind, const struct gpu_image* view) {
    if (!view->bytes || view->bytes > (64U<<20) || view->signature_bytes > 4096) return 0;
    unsigned pages = (view->bytes+4095)/4096;
    if (view->signature_bytes) pages++;
    if (kind == GSP) pages += 2 + ((view->bytes+2097151)/2097152);
    if (kind == GC || kind == SDMA) pages += (view->bytes+2097151)/2097152;
    return pages*4096;
}
static bool stage_payload(enum image_kind kind, const struct gpu_image* view,
                          const uint8_t* file, unsigned n, uint8_t* memory,
                          uint64_t dma, unsigned capacity, struct gpu_stage* result) {
    unsigned size = stage_bytes(kind,view);
    if (!size || size > capacity || !dma || (dma & 4095) || dma > (1ULL<<48)-size ||
        !memory || ((uintptr_t)memory & 7) || !result || !file ||
        !fits(n,view->offset,view->bytes) || !fits(n,view->signature,view->signature_bytes)) return false;
    unsigned pages = (view->bytes+4095)/4096;
    unsigned slots = (pages+511)/512;
    bool amd = kind == GC || kind == SDMA;
    unsigned skip = kind == GSP ? (slots+2)*4096 : (amd ? slots*4096 : 0);
    for (unsigned i = 0; i < size; i++) memory[i] = 0;
    if (kind == GSP) {
        /* Radix3 stores plain little-endian 4 KiB bus addresses, without
         * the flags used in graphics page tables. Zero unused entries. */
        uint64_t* root = (uint64_t*)memory;
        root[0] = dma+4096;
        for (unsigned i = 0; i < slots; i++) root[512+i] = dma+8192+i*4096;
        for (unsigned i = 0; i < pages; i++) root[1024+i] = dma+skip+i*4096;
    }
    if (amd) {
        /* GFX10 GART leaf pages. Read-only staging for a per-device
         * aperture, UC memory type, system and snoop, no executable bit. */
        const uint64_t flags = (3ULL<<48) | 0x27;
        uint64_t* table = (uint64_t*)memory;
        for (unsigned i = 0; i < pages; i++) table[i] = (dma+skip+i*4096) | flags;
    }
    for (unsigned i = 0; i < view->bytes; i++) memory[skip+i] = file[view->offset+i];
    for (unsigned i = 0; i < view->signature_bytes; i++)
        memory[skip+pages*4096+i] = file[view->signature+i];
    *result = (struct gpu_stage){
        .image=dma+skip, .signature=view->signature_bytes ? dma+skip+pages*4096 : 0,
        .root=(kind == GSP || amd) ? dma : 0, .pages=pages, .bytes=view->bytes, .signature_bytes=view->signature_bytes
    };
    return true;
}

#ifndef NEXUS_HOSTED
#include "netdrv.h"
#include "../../kernel/vga.h"
#define GPU_FILE(k,name,size,sha) {k,{name,size,sha}},
static const struct { enum image_kind kind; struct netdrv_firmware_pin pin; } images[] = {
#include "gpu_firmware.inc"
};
#undef GPU_FILE
static const char* states[2] = {"unchecked","unchecked"};
const char* gpu_firmware_state(uint16_t vendor) { return states[vendor == 0x1002]; }
void gpu_firmware_probe(void) {
    for (unsigned amd = 0; amd < 2; amd++) {
        if (!pci_find_device(amd ? 0x1002 : 0x10de,amd ? 0x13c0 : 0x2f04)) continue;
        const struct gpu_adapter* a = gpu_adapter_find(amd ? 0x1002 : 0x10de,amd ? 0x13c0 : 0x2f04);
        if (!a || a->probe_error) {
            states[amd] = "hardware discovery failed";
            continue;
        }
        states[amd] = a->chip.memory_mib ? "DMA layout checked, engines offline" : "files verified, engines offline";
        for (unsigned i = 0; i < sizeof(images)/sizeof(images[0]); i++) {
            enum image_kind kind = images[i].kind;
            if (amd != (unsigned)(kind == GC || kind == SDMA)) continue;
            if (kind == SDMA && a->chip.sdma) {
                const char* name = images[i].pin.name;
                unsigned revision = a->chip.sdma & 255;
                if (name[sizeof("amdgpu/sdma_5_2_")-1] != (char)('0'+revision)) continue;
            }
            uint8_t* data;
            uint32_t size;
            int rc = firmware_read_pinned(&images[i].pin,64U<<20,&data,&size);
            if (!rc) {
                struct gpu_image view;
                if (!gpu_image_parse(kind,data,size,&view)) rc = -74;
                if (!rc && a->chip.memory_mib) {
                    unsigned bytes = stage_bytes(kind,&view);
                    uint8_t* block = (uint8_t*)arena_alloc(bytes);
                    if (!block) rc = -12;
                    else {
                        struct gpu_stage stage;
                        if (!stage_payload(kind,&view,data,size,block,virt_to_phys(block),bytes,&stage))
                            rc = -74;
                        if (!rc) {
                            /* Read the first and last bytes back through the
                             * physical direct map before releasing this block. */
                            const volatile uint8_t* image = phys_to_virt(stage.image);
                            if (image[0] != data[view.offset] ||
                                image[stage.bytes-1] != data[view.offset+stage.bytes-1]) rc = -5;
                        }
                        /* A future firmware owner must hold these mappings across
                         * authentication. No controller has seen the address yet. */
                        arena_free((uint64_t)block,bytes);
                    }
                }
                netdrv_firmware_free(data,size);
            }
            if (rc) {
                states[amd] = rc == -2 ? "file missing" : "verification failed";
                vga_print("[64] GPU firmware check failed for "); vga_print(images[i].pin.name); vga_print("\n");
                break;
            }
        }
        vga_print(amd ? "[64] Radeon firmware " : "[64] GB205 firmware ");
        vga_print(states[amd]); vga_print("\n");
    }
}
#endif
