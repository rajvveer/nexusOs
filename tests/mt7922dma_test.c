/* Emulate the device side of the WFDMA register interface, including ownership
 * changes, wraparound and reply delivery through both MCU queues. */
#define NEXUS_HOSTED 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../arch/x86_64/mt7922dma.c"
#include "../arch/x86_64/mt7922fw.c"

static struct rz_memory mem;
static struct rz_transport q;
static struct device {
    uint32_t regs[0x100000 / 4];
    unsigned ms, scatter, commands, replies[2];
    bool stall, deny, short_rx, busy;
} hw;
#define PHYS 0x1000000
static uint64_t clock_ms(void* ctx) { assert(ctx == &hw); return hw.ms++; }
static uint32_t read_reg(void* ctx, unsigned offset) {
    assert(ctx == &hw && !(offset & 3) && offset < sizeof(hw.regs));
    if (hw.busy && offset == CONFIG) return BUSY;
    return hw.regs[offset / 4];
}
static void write_reg(void* ctx, unsigned offset, uint32_t value) {
    assert(ctx == &hw && !(offset & 3) && offset < sizeof(hw.regs));
    if (offset == OWN) value = hw.deny || value == 1 ? 4 : 0;
    if (offset == CONFIG) value &= ~BUSY; /* hardware-owned status bits */
    hw.regs[offset / 4] = value;
    if (!(hw.regs[CONFIG / 4] & ENABLE) || hw.stall ||
        (offset != 0xd4408 && offset != 0xd4418)) return;
    unsigned ring = offset == 0xd4408 ? 0 : 1;
    unsigned slot = (value + RZ_SLOTS - 1) % RZ_SLOTS;
    assert(hw.regs[regs[ring] / 4] == PHYS + ring * RZ_SLOTS * 16);
    assert(hw.regs[regs[ring] / 4 + 1] == RZ_SLOTS);
    struct rz_descriptor* d = &mem.ring[ring][slot];
    assert((d->control & (LAST | DONE)) == LAST);
    assert(d->address - PHYS == (uintptr_t)mem.payload[ring][slot] - (uintptr_t)&mem);
    unsigned n = (d->control >> 16) & 0x3fff;
    assert(n && n <= RZ_PACKET);
    d->control |= DONE;
    if (!ring) { hw.scatter++; return; }
    assert(n >= 64);
    const uint8_t* command = mem.payload[ring][slot];
    if (command[36] == 4) { hw.regs[POWER / 4] = 1; return; }
    if (command[36] == 2) hw.regs[POWER / 4] = 3;
    unsigned index = hw.commands++ % 2;
    unsigned rx = hw.replies[index]++ % RZ_SLOTS;
    struct rz_descriptor* reply = &mem.ring[2 + index][rx];
    assert(reply->control == RZ_PACKET << 16);
    uint8_t* payload = mem.payload[2 + index][rx];
    memset(payload, 0, 36);
    payload[29] = command[39];
    if (command[36] == 16) payload[32] = command[64] ? 2 : 3;
    reply->control = DONE | LAST | ((hw.short_rx ? 35U : 36U) << 16);
}
static struct rz_mmio io = {&hw, read_reg, write_reg, clock_ms};
static void reset(void) {
    memset(&hw, 0, sizeof(hw));
    assert(!rz_open(&q, &io, &mem, PHYS));
}
static uint8_t* image(const char* file, size_t* n) {
    FILE* f = fopen(file, "rb");
    assert(f && !fseek(f, 0, SEEK_END));
    long size = ftell(f);
    assert(size > 0 && size < 2000000);
    *n = (size_t)size;
    rewind(f);
    uint8_t* b = malloc(*n);
    assert(b && fread(b, 1, *n, f) == *n);
    fclose(f);
    return b;
}
int main(int argc, char** argv) {
    struct mt7922_pcie_bus bus = rz_bus(&q);
    uint8_t packet[68] = {0}, reply[36];
    assert(rz_open(&q, &io, &mem, 0xfffff000ULL) == MT7922_FW_ARGUMENT);
    hw.deny = true;
    assert(rz_open(&q, &io, &mem, PHYS) == -110);
    assert(!q.running);
    reset();
    assert(bus.submit(&q, 18, packet, 1, 1) < 0);
    assert(bus.submit(&q, 16, packet, 4097, 1) < 0);
    for (unsigned i = 0; i < 101; i++) {
        packet[39] = (uint8_t)i;
        assert(!bus.submit(&q, 17, packet, sizeof(packet), 10));
        assert(bus.receive(&q, reply, 10) == 36 && reply[29] == i);
    }
    hw.short_rx = true;
    assert(!bus.submit(&q, 17, packet, sizeof(packet), 10));
    assert(bus.receive(&q, reply, 10) == MT7922_FW_RESPONSE);
    assert(!rz_stop(&q) && hw.regs[0xd4400 / 4] == 0 && !q.owned);
    reset();
    hw.stall = true;
    assert(bus.submit(&q, 16, packet, 1, 10) == -110);
    assert(bus.submit(&q, 16, packet, 1, 10) < 0);
    hw.busy = true;
    assert(rz_stop(&q) == -110 && q.running);
    hw.busy = false;
    assert(!rz_stop(&q));
    reset();
    assert(bus.receive(&q, reply, 10) == -110 && !rz_stop(&q));
    if (argc == 3) {
        reset();
        size_t pn, rn;
        uint8_t* patch = image(argv[1], &pn);
        uint8_t* ram = image(argv[2], &rn);
        assert(!mt7922_wifi_pcie_load(&bus, patch, pn, ram, rn));
        assert(hw.scatter == 220 && hw.replies[0] && hw.replies[1] && !rz_stop(&q));
        printf("Firmware DMA simulation %u scatter packets, %u MCU replies\n", hw.scatter, hw.commands);
        free(patch);
        free(ram);
    }
    puts("PASS RZ616 WFDMA ring wrap, errors and stop");
    return 0;
}
