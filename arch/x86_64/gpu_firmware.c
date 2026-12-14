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
        states[amd] = "files verified, engines offline";
        for (unsigned i = 0; i < sizeof(images)/sizeof(images[0]); i++) {
            enum image_kind kind = images[i].kind;
            if (amd != (unsigned)(kind == GC || kind == SDMA)) continue;
            uint8_t* data;
            uint32_t size;
            int rc = firmware_read_pinned(&images[i].pin,64U<<20,&data,&size);
            if (!rc) {
                struct gpu_image view;
                if (!gpu_image_parse(kind,data,size,&view)) rc = -74;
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
