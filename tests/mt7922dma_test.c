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
    unsigned reject, domain, filter, board, clc, batches, first_size;
    bool restricted, bad_efuse;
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
        assert((command[0] + 256U*command[1]) == n && (command[32] + 256U*command[33]) == n - 32 && command[39] > 0 && command[39] <= 15);
        if (!uni && command[36] != 0xed) {
            if (command[36] == 0x5c) {
                assert(n > 140 && command[64] == 1 && command[68] == 0);
                assert(command[66]+256U*command[67] == n-64);
                assert(command[72] == '0' && command[73] == '0');
                if (!hw.clc++) hw.first_size = n-140;
                if (!command[71]) return;
            } else if (command[36] == 0xd1) {
                assert(command[72] == '0' && command[73] == '0');
                assert(n == 144+20+command[76]*32U);
            } else if (command[36] == 0x5d) {
                unsigned count = command[68];
                assert(command[69] == 1 && n == 108+162*count && count == (hw.batches%2 ? 3 : 8));
                assert(command[70] == hw.batches%2);
                for (unsigned i = 0; i < count; i++) {
                    assert(command[108+i*162] == 1+8*(hw.batches%2)+i);
                    for (unsigned k = 1; k <= 161; k++) assert(command[108+i*162+k] == 2);
                }
                hw.batches++;
                return;
            } else if (command[36] == 15) {
                assert(n == 164 && command[72] == 11);
                for (unsigned i = 0; i < 11; i++) assert(command[76 + i*8] == 1 + i);
                hw.domain++;
            } else {
                assert(command[36] == 10 && n == 132 && command[68] == 1);
                hw.filter = command[72];
            }
            if (command[36] != 0xd1 && command[36] != 0x5c) return;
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
        if (uni && id == 2) {
            const uint8_t* p=command+48;
            if (p[4]==2) {
                assert(n==68 && p[6]==16 && p[8]==p[9] && (p[8]==6 || p[8]==11));
                assert(p[12] && p[13]==(1U<<p[12])-1 && p[14]);
            } else if (!p[16]) {
                assert(n==84 && p[26]==44 && p[27]==1 && p[28]==3 && p[29]==4);
                assert(p[30]==1 && p[32]==2);
            }
        }
        if (uni && id == 3) {
            const uint8_t* p = command+48;
            assert(p[1] <= 1 && p[2] == (p[1] && p[16] ? 4 : 2) && p[10] == 20 && p[28] == 13);
            assert(p[32] == p[1] && p[33] == 1);
            if (p[16]) {
                if (p[1]) {
                    assert(n==156 && p[80]==0x15 && p[82]==12 && p[84]==0x50 && !p[85]);
                    assert(p[86]==2 && p[89]==114 && p[92]==1 && p[94]==16);
                    assert(p[96]==0xc0 && p[97]==0x23);
                } else assert(n==128);
                assert(p[30] == 52 && p[34] == 3 && p[42] == 20);
                assert(!memcmp(p+20,p+44,6) && !memcmp(p+18,p+56,2));
                assert(p[60] == 1 && p[62] == 12 && p[65] && p[66] && p[67]);
                assert(p[72] == 6 && p[74] == 8 && p[76] && p[78]);
            } else assert(n == 88 && p[30] == 12 && !p[34]);
        }
        payload[3] = 7 << 3;
        payload[28] = uni ? 1 : 0xed;
        if (hw.wrong_seq) payload[29] = 0;
        memset(payload + 36, 0, 8);
        payload[36] = (uint8_t)id;
        payload[40] = hw.reject == id;
        length = 44;
        if (command[36] == 0xed && id == 1) {
            assert(!command[38] && n == 88 && command[64] == 0x50 && command[65] == 5);
            memset(payload+36,0,24);
            payload[32] = 1; payload[36] = 0x50; payload[37] = 5;
            payload[40] = !hw.bad_efuse;
            payload[55] = (uint8_t)hw.board;
            length = 60;
        } else if (command[36] == 0xd1) {
            memset(payload+36,0,60);
            payload[28] = 0xd1; payload[44] = 1;
            rf16(payload+64,2402); rf16(payload+68,2472); rf16(payload+72,40);
            payload[80] = hw.restricted ? 128 : 0;
            length = 96;
        } else if (command[36] == 0x5c) {
            payload[28] = 0x5c; payload[42] = 8;
            length = 48;
        }
        if (hw.short_rx) length = 39;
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
    raw[1]=(1U<<13)|(4U<<16)|(1U<<23);
    raw[0]=(2U<<27)|72;
    raw[8]=0x4008;
    assert(!rz_rx_decode((uint8_t*)raw,72,&packet) && packet.length==40);
    raw[1]^=(1U<<23)|(1U<<24);
    assert(!rz_rx_decode((uint8_t*)raw,72,&packet));
    raw[1]|=1U<<25;
    assert(rz_rx_decode((uint8_t*)raw,72,&packet)==-74);
    raw[1]=(1U<<13)|(4U<<16);
    assert(rz_rx_decode((uint8_t*)raw,72,&packet)==-74);
    raw[1]|=1U<<23;
    raw[8]=8;
    assert(rz_rx_decode((uint8_t*)raw,72,&packet)==-74);
    puts("PASS RZ616 raw protected RX and cipher mismatch handling");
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
    uint8_t sample[23+40+36] = {23,0,0,0,0,1,1,0,[16]='0','0','-','0',1,0,0x12,
                              [23+20]=23,0,0,0,64,2,[23+40]=0x10,0,1};
    struct board_tables tables;
    assert(board_tables(sample,sizeof(sample),1,&tables) == -2);
    sample[20] = 2;
    assert(board_tables(sample,sizeof(sample),0,&tables) == -74);
    sample[20] = 1;
    assert(!board_tables(sample,sizeof(sample),0,&tables));
    memset(&hw, 0, sizeof(hw));
    assert(!rz_open_data(&q, &io, &mem, PHYS, &link, &md, PHYS + 0x100000));
    struct rz_station s = {0};
    struct rz_caps caps = {.address={2,3,4,5,6,7},.bands=3,.streams=2};
    uint8_t ap[6] = {2,1,2,3,4,5};
    hw.control = true;
    hw.bad_efuse = true;
    assert(rz_station_start(&s,&q,&caps,sample,sizeof(sample)) == -74 && !hw.clc);
    hw.bad_efuse = false;
    hw.short_rx = true;
    assert(rz_station_start(&s,&q,&caps,sample,sizeof(sample)) == -74 && !s.enabled);
    hw.short_rx = false;
    hw.wrong_seq = true;
    assert(rz_station_start(&s,&q,&caps,sample,sizeof(sample)) == -110 && !s.enabled);
    hw.wrong_seq = false;
    hw.reject = 0x4e;
    assert(rz_station_start(&s,&q,&caps,sample,sizeof(sample)) == -5 && !s.enabled && !s.powered);
    hw.reject = 0;
    assert(!rz_station_start(&s,&q,&caps,sample,sizeof(sample)) && s.frequency == 2412 && hw.domain == 2);
    assert(hw.clc == 2 && hw.batches == 2);
    assert(!rz_station_events(&s) && !q.failed);
    assert(!rz_station_filter(&s,true) && hw.filter == 64);
    assert(!rz_station_tune(&s,2437,true) && s.frequency == 2437);
    assert(rz_station_tune(&s,5180,true) == -95 && s.frequency == 2437);
    hw.reject = 8;
    assert(rz_station_tune(&s,2462,true) == -5 && s.frequency == 2437);
    assert(!rz_station_filter(&s,false) && !hw.filter);
    const uint8_t rates[]={1,3,0x8c,18,0x98,50,2,36,108};
    const uint8_t beacon[]={5,4,1,3,0,0};
    uint8_t cck[]={1,2,0x82,0x84};
    assert(!rz_station_profile(&s,100,0,-50,cck,sizeof(cck),NULL,0));
    assert(!link.basic_rate && s.profile.dtim==1 && s.profile.basic==3);
    cck[3]=0xfe;
    assert(rz_station_profile(&s,100,0,-50,cck,sizeof(cck),NULL,0)==-95);
    assert(rz_station_profile(&s,100,0,-50,rates,sizeof(rates)-1,NULL,0)==-74);
    assert(rz_station_profile(&s,100,0,-50,rates,sizeof(rates),beacon,5)==-74);
    assert(s.profile.basic==3);
    assert(!rz_station_profile(&s,300,1024,-53,rates,sizeof(rates),beacon,6));
    assert(link.basic_rate==75 && s.profile.basic==0x50 && s.profile.dtim==3);
    hw.reject = 3;
    assert(rz_station_join(&s,ap,0) == -22);
    assert(rz_station_join(&s,ap,123) == -5 && !s.joined);
    hw.reject = 0;
    assert(!rz_station_join(&s,ap,123) && s.joined && !memcmp(ap,s.peer,6));
    link.completion = completed;
    link.completion_context = &link;
    for (unsigned i = 0; i < 2; i++) {
        uint8_t frame[24] = {i ? 0x40 : 8};
        int id = rz_link_send(&link,1,0,frame,sizeof(frame),100+i);
        assert(id >= 0 && (md.buffers[id].txwi[2] & (1U<<31)) && md.buffers[id].txwi[6] == (4U | (i ? 0 : (75U<<16))));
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
    assert(!s.aid && !link.basic_rate && !s.profile.basic);
    puts("PASS RZ616 AP rate masks, OFDM TX, probe rate, DTIM, RLM and disconnect");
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
    const uint8_t chip_caps[] = {0x20,0,0,0, 8,0,0,0, 33,0,0,0,0,0,0,0};
    data[0] = 4;
    memcpy(data+47,chip_caps,sizeof(chip_caps));
    assert(!parse_caps(data,63,&caps) && caps.clc_ack && caps.regdb);
    data[51] = 7;
    assert(parse_caps(data,63,&caps) == -74);
    data[0] = 3;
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
        for (unsigned board = 0; board <= 1; board++) {
            memset(&hw,0,sizeof(hw));
            hw.board = board;
            assert(!rz_open_data(&q,&io,&mem,PHYS,&link,&md,PHYS+0x100000));
            assert(!mt7922_wifi_pcie_load(&bus,patch,pn,ram,rn) && hw.scatter == 220);
            struct rz_station s = {0};
            struct rz_caps radio;
            assert(!rz_query_caps(&q,&radio));
            radio.regdb = radio.clc_ack = true;
            hw.control = true;
            hw.restricted = true;
            assert(rz_station_start(&s,&q,&radio,ram,(unsigned)rn) == -95 && !hw.clc && !s.powered);
            hw.restricted = false;
            assert(!rz_station_start(&s,&q,&radio,ram,(unsigned)rn));
            assert(hw.clc == 3 && hw.first_size == (board ? 374U : 386U) && hw.batches == 2);
            const uint8_t ap[6] = {2,8,7,6,5,4};
            const uint8_t rates[]={1,3,0x8c,18,0x98,50,2,36,108};
            const uint8_t tim[]={5,4,0,3,0,0};
            assert(!rz_station_profile(&s,300,1024,-53,rates,sizeof(rates),tim,6));
            assert(!rz_station_tune(&s,2462,false) && !rz_station_join(&s,ap,704));
            assert(s.joined && s.aid == 704 && link.legacy_2g);
            rz_station_down(&s);
            assert(!link.legacy_2g && !s.joined && !rz_stop(&q));
            printf("PASS MT7922 package %u, pinned world rules, regulatory veto and 11 x 161 rate limits\n",board);
        }
        free(patch);
        free(ram);
    }
    puts("PASS RZ616 WFDMA ring wrap, errors and stop");
    return 0;
}
