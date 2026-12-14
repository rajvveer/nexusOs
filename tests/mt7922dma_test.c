/* Emulate the device side of the WFDMA register interface, including ownership
 * changes, wraparound and reply delivery through both MCU queues. */
#define NEXUS_HOSTED 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../arch/x86_64/mt7922mac.c"
#include "../arch/x86_64/mt7922dma.c"
#include "../arch/x86_64/mt7922fw.c"
#include "../arch/x86_64/mt7922station.c"

static struct rz_memory mem;
static struct rz_transport q;
static struct device {
    uint32_t regs[0x100000 / 4];
    unsigned ms, scatter, commands, replies[2];
    bool stall, deny, short_rx, busy, control, wrong_seq;
    unsigned reject, domain, filter;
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
    const uint8_t* command = mem.payload[ring][slot];
    bool uni = hw.control && command[43] == 7;
    assert(n >= (uni ? 48U : 64U));
    if (hw.control) {
        assert(command[0] == n && command[32] == n - 32 && command[39] > 0 && command[39] <= 15);
        if (!uni && command[36] != 0xed) {
            if (command[36] == 15) {
                assert(n == 164 && command[72] == 11);
                for (unsigned i = 0; i < 11; i++) assert(command[76 + i*8] == 1 + i);
                hw.domain++;
            } else {
                assert(command[36] == 10 && n == 132 && command[68] == 1);
                hw.filter = command[72];
            }
            return;
        }
    }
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
    unsigned length = hw.short_rx ? 35U : 36U;
    if (hw.control) {
        unsigned id = uni ? command[34] : command[41];
        if (id == 8 || id == 0x4e)
            assert(n == 140 && command[64] == command[65] && command[64] <= 11);
        if (uni && id == 3) assert(n == 76 && command[49] == 1 && command[58] == 20);
        payload[3] = 7 << 3;
        payload[28] = uni ? 1 : 0xed;
        if (hw.wrong_seq) payload[29] = 0;
        memset(payload + 36, 0, 8);
        payload[36] = (uint8_t)id;
        payload[40] = hw.reject == id;
        length = hw.short_rx ? 39 : 44;
    } else if (command[36] == 0x8a) {
        assert(command[38] == 1 && command[39] == 15);
        uint8_t tlv[] = {3,0,0,0, 7,0,0,0,6,0,0,0, 2,1,2,3,4,5,
                         8,0,0,0,12,0,0,0, 1,1,1,0,2,0,0,0,0,0,3,1,
                         24,0,0,0,1,0,0,0,1};
        memcpy(payload + 36, tlv, sizeof(tlv));
        length += sizeof(tlv);
    }
    reply->control = DONE | LAST | (length << 16);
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
static struct rz_link link;
static struct rz_data_memory md;
static unsigned received;
static void delivered(void* arg, const struct rz_mpdu* m) {
    assert(arg == &link && m->length == 24 && m->freq == 2412 && m->signal == -43);
    received++;
}
static void data_rings(void) {
    memset(&hw, 0, sizeof(hw));
    assert(rz_open_data(&q, &io, &mem, PHYS, &link, &md, 0xfffff000ULL) == -22);
    assert(!rz_stop(&q));
    assert(!rz_open_data(&q, &io, &mem, PHYS, &link, &md, PHYS + 0x100000));
    uint8_t frame[24] = {8,0};
    assert(rz_link_send(&link,1,0,frame,23,10) == -22);
    for (unsigned i=0; i<RZ_TX_DEPTH-1; i++)
        assert(rz_link_send(&link,1,0,frame,sizeof(frame),10+i) == (int)i);
    assert(rz_link_send(&link,1,0,frame,sizeof(frame),44) == -11);
    for (unsigned i=0; i<RZ_TX_DEPTH-1; i++) {
        struct rz_tx_slot* slot = &link.pool.slots[i];
        struct rz_result result;
        uint32_t txs[8] = {(i%2) << 16,0,2 << 16,slot->pid << 24};
        assert(rz_tx_report(&link.pool,(uint8_t*)txs,32,&result) == -2);
        txs[2] = 1 << 16;
        assert(!rz_tx_report(&link.pool,(uint8_t*)txs,32,&result));
        assert(result.cookie == 10+i && result.acked == !(i%2) && slot->active);
        assert(rz_tx_report(&link.pool,(uint8_t*)txs,32,&result) == -2);
        assert(rz_tx_release(&link.pool,slot->token+32) == -2);
        assert(!rz_tx_release(&link.pool,slot->token) && !slot->active);
        assert(rz_tx_release(&link.pool,slot->token) == -2);
    }
    for (unsigned i=0; i<100; i++) {
        unsigned pos = link.rx_next;
        uint32_t* raw = md.receive[pos];
        raw[0] = (2U << 27) | 56;
        raw[1] = (1 << 13) | ((i % 2) << 27);
        raw[3] = 1 << 8;
        raw[7] = 134;
        memcpy(raw+8,frame,sizeof(frame));
        md.rx[pos].control = 0xc0380000U;
        assert(rz_link_receive(&link,&link,delivered) == (i%2 ? -74 : 0));
        assert(md.rx[pos].control == RZ_RX_BYTES << 16);
    }
    assert(received == 50);
    uint32_t* raw = md.receive[0];
    struct rz_mpdu packet;
    raw[1] = 1 << 13;
    for (unsigned i=0; i<56; i++) assert(rz_rx_decode((uint8_t*)raw,i,&packet) < 0);
    raw[1] |= 1 << 15;
    assert(rz_rx_decode((uint8_t*)raw,56,&packet) < 0);
    assert(!rz_stop(&q) && !link.memory && !hw.regs[0xd4300/4] && !hw.regs[0xd4520/4]);
    assert(rz_link_send(&link,1,0,frame,24,1) == -19);
    puts("PASS RZ616 data rings, full queue, stale tokens, ACK timeout, FCS rejection and quiesce");
}
static unsigned callbacks;
static void completed(void* ctx, const struct rz_result* result) {
    assert(ctx == &link && result->acked && result->cookie == 100 + callbacks);
    callbacks++;
}
static void station(void) {
    memset(&hw, 0, sizeof(hw));
    assert(!rz_open_data(&q, &io, &mem, PHYS, &link, &md, PHYS + 0x100000));
    struct rz_station s = {0};
    struct rz_caps caps = {.address={2,3,4,5,6,7},.bands=3,.streams=2};
    uint8_t ap[6] = {2,1,2,3,4,5};
    hw.control = true;
    hw.short_rx = true;
    assert(rz_station_start(&s,&q,&caps) == -74 && !s.enabled);
    hw.short_rx = false;
    hw.wrong_seq = true;
    assert(rz_station_start(&s,&q,&caps) == -110 && !s.enabled);
    hw.wrong_seq = false;
    hw.reject = 0x4e;
    assert(rz_station_start(&s,&q,&caps) == -5 && !s.enabled && !s.powered);
    hw.reject = 0;
    assert(!rz_station_start(&s,&q,&caps) && s.frequency == 2412 && hw.domain == 2);
    assert(!rz_station_events(&s) && !q.failed);
    assert(!rz_station_filter(&s,true) && hw.filter == 64);
    assert(!rz_station_tune(&s,2437,true) && s.frequency == 2437);
    assert(rz_station_tune(&s,5180,true) == -95 && s.frequency == 2437);
    hw.reject = 8;
    assert(rz_station_tune(&s,2462,true) == -5 && s.frequency == 2437);
    assert(!rz_station_filter(&s,false) && !hw.filter);
    hw.reject = 3;
    assert(rz_station_join(&s,ap,0) == -22);
    assert(rz_station_join(&s,ap,123) == -5 && !s.joined);
    hw.reject = 0;
    assert(!rz_station_join(&s,ap,123) && s.joined && !memcmp(ap,s.peer,6));
    link.completion = completed;
    link.completion_context = &link;
    for (unsigned i = 0; i < 2; i++) {
        uint8_t frame[24] = {8};
        int id = rz_link_send(&link,1,0,frame,sizeof(frame),100+i);
        assert(id >= 0);
        struct rz_tx_slot* slot = &link.pool.slots[id];
        uint32_t release[] = {(6U<<27)|(1U<<16)|16,0,1U<<31,slot->token<<16};
        uint32_t txs[10] = {40,0,0,0,1U<<16,(unsigned)slot->pid<<24};
        assert(rz_link_event(&link,(uint8_t*)release,12) == -74 && !slot->released);
        if (!i) assert(!rz_link_event(&link,(uint8_t*)release,16));
        assert(slot->active && !rz_link_event(&link,(uint8_t*)txs,40));
        assert(!rz_link_event(&link,(uint8_t*)txs,40) && callbacks == i+1);
        if (i) assert(slot->active && !rz_link_event(&link,(uint8_t*)release,16));
        assert(!slot->active);
    }
    assert(!rz_station_join(&s,NULL,0) && !s.joined);
    rz_station_down(&s);
    assert(!s.enabled && !s.powered && !rz_stop(&q));
    puts("PASS RZ616 station commands, rollback, timeout and reordered TXS/TX-free");
}
int main(int argc, char** argv) {
    station();
    data_rings();
    memset(&hw, 0, sizeof(hw));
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
    reset();
    struct rz_caps caps;
    assert(!rz_query_caps(&q, &caps) && caps.six_ghz && caps.streams == 2 && caps.bands == 3 && caps.address[5] == 5);
    uint8_t* data = mem.payload[2][0] + 36;
    for (unsigned n = 0; n < 47; n++) assert(parse_caps(data,n,&caps) == -74);
    data[12] = 1;
    assert(parse_caps(data,47,&caps) == -74);
    data[12] = 2;
    data[11] = 255;
    assert(parse_caps(data,47,&caps) == -74);
    assert(!rz_stop(&q));
    puts("PASS RZ616 post-boot capability query and invalid MAC/TLV rejection");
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
