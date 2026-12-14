/* MT7922 station setup and post-download WM messages. This path runs under
 * the network lock, with one outstanding firmware transaction at a time. */
#include "mt7922station.h"

enum family { EXTENDED, UNIFIED, LEGACY };
enum { EEPROM = 0x21, MAC_ENABLE = 0x46, RX_PATH = 0x4e, SWITCH = 8,
       DOMAIN = 0x0f, FILTER = 0x0a, DEVICE = 1, BASIC = 2, PEER = 3 };

static int event(struct rz_station* s) {
    int n = rz_next_event(s->q, s->event);
    if (n < 0) return n;
    unsigned type = s->event[3] >> 3;
    if (type == 0 || type == 6) {
        rz_link_event(s->q->link, s->event, (unsigned)n);
        return 0;
    }
    if (type != 7 || n < 36 || (s->event[2] & 15) == 1) return 0;
    return n;
}
int rz_station_events(struct rz_station* s) {
    if (!s || !s->enabled) return -19;
    for (unsigned i = 0; i < 32; i++) {
        int rc = event(s);
        if (rc < 0) return rc == -11 ? 0 : rc;
    }
    return 0;
}
static int command(struct rz_station* s, enum family family, uint8_t id, const uint8_t* payload, unsigned len) {
    uint8_t tx[64 + 128] = {0};
    unsigned head = family == UNIFIED ? 48 : 64;
    if (len > 128) return -22;
    s->sequence = s->sequence % 15 + 1;
    tx[0] = (uint8_t)(head + len);
    tx[3] = 0x41; tx[6] = 1; tx[7] = 0x80;
    tx[32] = (uint8_t)(head + len - 32);
    tx[37] = 0xa0; tx[39] = (uint8_t)s->sequence;
    if (family == UNIFIED) {
        tx[34] = id;
        tx[43] = 7; /* set, unified, acknowledge */
    } else {
        tx[35] = 0x80; tx[38] = 1;
        tx[36] = family == EXTENDED ? 0xed : id;
        if (family == EXTENDED) { tx[41] = id; tx[43] = 1; }
    }
    for (unsigned k = 0; k < len; k++) tx[head + k] = payload[k];
    struct mt7922_pcie_bus bus = rz_bus(s->q);
    int rc = bus.submit(bus.context, 17, tx, head + len, 250);
    if (rc || family == LEGACY) return rc;
    uint64_t begin = bus.clock_ms(bus.context);
    for (unsigned spins = 0; spins < 4000000; spins++) {
        if (bus.clock_ms(bus.context) - begin >= 500) break;
        int n = event(s);
        if (n == -11) { __asm__ volatile("pause"); continue; }
        if (n < 0) return n;
        if (!n || s->event[29] != s->sequence) continue;
        const uint8_t* reply = s->event;
        if (family == UNIFIED && reply[28] != 1) continue;
        if (family == EXTENDED && reply[28] != 0xed) continue;
        if (n < 44) return -74;
        if (reply[36] != id) continue;
        return (reply[40] | reply[41] | reply[42] | reply[43]) ? -5 : 0;
    }
    return -110;
}
static int device(struct rz_station* s, bool enable) {
    uint8_t data[16] = {[6] = 12, [8] = enable};
    for (unsigned i = 0; i < 6; i++) data[10+i] = s->caps.address[i];
    return command(s, UNIFIED, DEVICE, data, sizeof(data));
}
static int bss(struct rz_station* s, const uint8_t* addr, bool enable) {
    /* One station on OMAC 0. Use WCID 0 for broadcast and WCID 1 for the AP. */
    uint8_t data[36] = {[6] = 32, [8] = enable, [12] = 1, [14] = 1,
        [16] = !addr, [26] = 100, [28] = 1, [29] = 6, [30] = addr ? 1 : 0};
    if (addr) for (unsigned i = 0; i < 6; i++) data[18+i] = addr[i];
    return command(s, UNIFIED, BASIC, data, sizeof(data));
}
static int peer(struct rz_station* s, const uint8_t* addr, uint16_t aid, bool connect) {
    uint8_t data[28] = {[1] = 1, [2] = 1, [4] = 1, [10] = 20, [12] = 2, [14] = 1,
        [16] = connect ? 2 : 0, [18] = (uint8_t)aid, [19] = (uint8_t)(aid >> 8),
        [26] = connect ? 3 : 1};
    for (unsigned i = 0; i < 6; i++) data[20+i] = addr[i];
    return command(s, UNIFIED, PEER, data, sizeof(data));
}
int rz_station_join(struct rz_station* s, const uint8_t* addr, uint16_t aid) {
    if (!s || !s->enabled) return -19;
    if (addr && ((addr[0] & 1) || !aid || aid > 2007 ||
        !(addr[0] | addr[1] | addr[2] | addr[3] | addr[4] | addr[5]))) return -22;
    if (s->joined) {
        bool same = addr && s->aid == aid;
        for (unsigned i = 0; same && i < 6; i++) same = addr[i] == s->peer[i];
        if (same) return 0;
        int rc = peer(s, s->peer, s->aid, false);
        if (rc) return rc;
        s->joined = false;
        rc = bss(s, NULL, true);
        if (rc) return rc;
    }
    if (!addr) return 0;
    int rc = bss(s, addr, true);
    if (rc) return rc;
    rc = peer(s, addr, aid, true);
    if (rc) { bss(s, NULL, true); return rc; }
    for (unsigned i = 0; i < 6; i++) s->peer[i] = addr[i];
    s->aid = aid;
    s->joined = true;
    return 0;
}
int rz_station_filter(struct rz_station* s, bool scanning) {
    if (!s || !s->powered) return -19;
    uint8_t data[68] = {[4] = 1, [8] = scanning ? 64 : 0, [11] = 128};
    int rc = command(s, LEGACY, FILTER, data, sizeof(data));
    if (!rc) s->scanning = scanning;
    return rc;
}
static int channel(struct rz_station* s, unsigned freq, bool scan, bool initial) {
    unsigned ch = rz_channel(freq);
    if (!ch || ch > 11) return -95;
    uint8_t streams = s->caps.streams;
    uint8_t data[76] = {(uint8_t)ch, (uint8_t)ch, 0, streams,
        initial ? (uint8_t)((1U << streams) - 1) : streams, scan ? 9 : 0};
    int rc = command(s, EXTENDED, initial ? RX_PATH : SWITCH, data, sizeof(data));
    if (!rc) s->frequency = freq;
    return rc;
}
int rz_station_tune(struct rz_station* s, unsigned freq, bool scan) {
    if (!s || !s->enabled) return -19;
    return channel(s, freq, scan, false);
}
void rz_station_down(struct rz_station* s) {
    if (!s || !s->powered) return;
    if (s->joined) rz_station_join(s, NULL, 0);
    if (s->enabled) bss(s, NULL, false);
    device(s, false);
    const uint8_t off[4] = {0};
    command(s, EXTENDED, MAC_ENABLE, off, sizeof(off));
    s->enabled = s->powered = s->joined = false;
}
int rz_station_start(struct rz_station* s, struct rz_transport* q, const struct rz_caps* caps) {
    if (!s || !q || !q->link || !q->running || q->failed || !caps || !(caps->bands & 1) ||
        !caps->streams || caps->streams > 2) return -22;
    if (s->powered) return -16;
    s->q = q;
    s->caps = *caps;
    const uint8_t efuse[4] = {0,1}, on[4] = {1};
    int rc = command(s, EXTENDED, EEPROM, efuse, sizeof(efuse));
    if (rc) return rc;
    rc = command(s, EXTENDED, MAC_ENABLE, on, sizeof(on));
    if (rc) return rc;
    s->powered = true;
    /* Conservative station subset. Leave the board's eFuse power limits intact. */
    uint8_t domain[12 + 11*8] = {'0','0',0,0,1,1,1,0,11};
    for (unsigned i = 0; i < 11; i++) domain[12 + 8*i] = (uint8_t)(i + 1);
    rc = command(s, LEGACY, DOMAIN, domain, sizeof(domain));
    if (!rc) rc = channel(s, 2412, false, true);
    if (!rc) rc = device(s, true);
    if (!rc) rc = bss(s, NULL, true);
    if (!rc) { s->enabled = true; rc = rz_station_filter(s, false); }
    if (rc) rz_station_down(s);
    return rc;
}
