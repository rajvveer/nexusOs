/* Read the AMD IP discovery table from a bounded host snapshot. No BAR values
 * supplied by the table become kernel pointers. Offsets are relative to the
 * start of the binary, including each die's IP list. */
#include "gpu_memory.h"

static uint32_t half(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t word(const uint8_t* p) { return half(p) | half(p+2) << 16; }
static uint16_t checksum(const uint8_t* p, unsigned n) {
    unsigned sum = 0;
    for (unsigned i = 0; i < n; i++) sum += p[i];
    return (uint16_t)sum;
}
int gpu_amd_discover(const uint8_t* b, unsigned size, struct gpu_chip* chip) {
    if (!b || !chip || size < 20 || word(b) != 0x28211407) return -74;
    unsigned bytes = half(b+10), major = half(b+4);
    if (bytes < 20 || bytes > size || checksum(b+10,bytes-10) != half(b+8)) return -74;
    unsigned list = 12;
    if (major == 2) {
        list = 16;
        if (!half(b+12) || half(b+12) > (bytes-list)/8) return -74;
    } else if (major != 1 && major != 0) return -95;
    unsigned start = half(b+list);
    if (start < list+8 || start > bytes || bytes-start < 80) return -74;
    const uint8_t* t = b+start;
    unsigned ver = half(t+4), len = half(t+6), dies = half(t+12);
    if (word(t) != 0x53445049 || len < 80 || len > bytes-start || ver < 1 || ver > 4 ||
        !dies || dies > 16 || checksum(t,len) != half(b+list+2)) return -74;
    unsigned width = ver == 4 && (t[78] & 1) ? 8 : 4;
    struct gpu_chip found = {0};
    unsigned end = start+len, previous = start+80;
    for (unsigned i = 0; i < dies; i++) {
        unsigned pos = half(t+16+4*i);
        if (pos < previous || pos > end || end-pos < 4 || half(b+pos) != half(t+14+4*i)) return -74;
        unsigned entries = half(b+pos+2);
        pos += 4;
        for (unsigned j = 0; j < entries; j++) {
            if (end-pos < 8) return -74;
            const uint8_t* ip = b+pos;
            unsigned span = 8 + width*ip[3];
            if (span > end-pos) return -74;
            pos += span;
            if (ip[2] || (half(ip) != 11 && half(ip) != 42 && half(ip) != 255)) continue;
            if (!ip[3] || (ver < 3 && (ip[7] & 15))) return -95;
            unsigned id = ((unsigned)ip[4] << 16) | ((unsigned)ip[5] << 8) | ip[6];
            if (half(ip) == 11) {
                if (found.gc) return -74;
                found.gc = id;
            } else if (half(ip) == 255) {
                if (!id || found.mp0) return -74;
                found.mp0 = id;
                found.mp0_base = word(ip+8);
                if (width==8) found.mp0_base &= 0x3fffffff;
            } else {
                if (found.sdma) return -74;
                found.sdma = id;
            }
        }
        previous = pos;
    }
    if (found.gc != 0x0a0306 || (found.sdma != 0x050206 && found.sdma != 0x050207)) return -95;
    *chip = found;
    return 0;
}

int gpu_chip_probe(uint16_t vendor, uint16_t device, const struct gpu_reader* io, struct gpu_chip* out) {
    if (!io || !io->read || !out) return -22;
    struct gpu_chip chip = {0};
    uint32_t mb;
    if (vendor == 0x10de && device == 0x2f04) {
        uint32_t boot;
        if (!io->read(io->context,0,0,&boot,4)) return -5;
        if (((boot >> 20) & 511) != 0x1b5) return -19;
        chip.boot = boot;
        if (!io->read(io->context,0,0x1183a4,&mb,4)) return -5;
    } else if (vendor == 0x1002 && device == 0x13c0) {
        if (!io->read(io->context,5,0x378c,&mb,4)) return -5;
        if (mb < 1 || mb > 65536 || (uint64_t)mb << 20 > io->aperture) return -34;
        if (!io->scratch || io->size < 10240) return -12;
        uint64_t offset = ((uint64_t)mb << 20) - 65536;
        if (!io->read(io->context,0,offset,io->scratch,10240)) return -5;
        int rc = gpu_amd_discover(io->scratch,10240,&chip);
        if (rc) return rc;
        /* Probe only MP0 v13.0 variants with the KM mailbox interface.
         * Keep both dword indices inside the first 512 KiB of BAR5. */
        if ((chip.mp0 >> 8) == 0x0d00 && (chip.mp0&255)<16 &&
            ((1U << (chip.mp0&255)) & 0xddef) && chip.mp0_base &&
            !(chip.mp0_base & 0x3f) && chip.mp0_base < 0x20000-0x91) {
            uint32_t alive, state;
            if (io->read(io->context,5,(chip.mp0_base+0x91)*4,&alive,4) &&
                alive && alive != 0xffffffff &&
                io->read(io->context,5,(chip.mp0_base+0x80)*4,&state,4))
                chip.psp_ready = (state & 0x8000ffff) == 0x80000000;
        }
    } else return -19;
    if (!mb || mb > 65536) return -34;
    chip.memory_mib = mb;
    *out = chip;
    return 0;
}
