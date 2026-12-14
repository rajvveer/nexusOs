/* MT7922 station setup and post-download WM messages. This path runs under
 * the network lock, with one outstanding firmware transaction at a time. */
#include "mt7922station.h"

enum family { EXTENDED, UNIFIED, LEGACY, QUERY, RESPONSE };
enum { EFUSE = 1, CLC = 0x5c, RATE_LIMIT = 0x5d, REGDB = 0xd1, EEPROM = 0x21, MAC_ENABLE = 0x46, RX_PATH = 0x4e, SWITCH = 8,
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
    uint8_t* tx = s->tx;
    unsigned head = family == UNIFIED ? 48 : 64;
    if (len > RZ_PACKET-head) return -22;
    for (unsigned k = 0; k < head; k++) tx[k] = 0;
    s->event_size = 0;
    s->sequence = s->sequence % 15 + 1;
    tx[0] = (uint8_t)(head + len);
    tx[1] = (uint8_t)((head+len) >> 8);
    tx[3] = 0x41; tx[6] = 1; tx[7] = 0x80;
    tx[32] = (uint8_t)(head + len - 32);
    tx[33] = (uint8_t)((head+len-32) >> 8);
    tx[37] = 0xa0; tx[39] = (uint8_t)s->sequence;
    if (family == UNIFIED) {
        tx[34] = id;
        tx[43] = 7; /* set, unified, acknowledge */
    } else {
        tx[35] = 0x80; tx[38] = family != QUERY;
        tx[36] = (family == EXTENDED || family == QUERY) ? 0xed : id;
        if (family == EXTENDED || family == QUERY) { tx[41] = id; tx[43] = 1; }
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
        if (reply[30] & 4) continue; /* unsolicited */
        s->event_size = (unsigned)n;
        if (family == QUERY) {
            if (reply[28] != 0xed || reply[32] != id) continue;
            return 0;
        }
        if (family == RESPONSE) return 0;
        if (family == UNIFIED && reply[28] != 1) continue;
        if (family == EXTENDED && reply[28] != 0xed) continue;
        if (n < 44) return -74;
        if (reply[36] != id) continue;
        return (reply[40] | reply[41] | reply[42] | reply[43]) ? -5 : 0;
    }
    return -110;
}
/* The calibration tables are in the non-downloadable CLC region. Borrow
 * pointers only during bring-up, while the verified RAM image is pinned. */
struct board_tables {
    const uint8_t* power;
    unsigned length;
    const uint8_t* domain;
    unsigned domain_size;
};
static uint32_t rf32(const uint8_t* p) {
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void rf16(uint8_t* p, unsigned n) { p[0] = n; p[1] = n >> 8; }
static int board_tables(const uint8_t* ram, unsigned n, unsigned board, struct board_tables* t) {
    struct mt7922_ram_info info;
    if (board > 1 || mt7922_ram_parse(ram,n,&info)) return -74;
    *t = (struct board_tables){0};
    for (unsigned i = 0; i < info.regions; i++) {
        if (!(info.region[i].feature & 64) || info.region[i].type != 2) continue;
        const uint8_t* p = ram + info.region[i].offset;
        unsigned left = info.region[i].len;
        while (left) {
            if (left < 16) return -74;
            unsigned size = rf32(p);
            if (size < 16 || size > left) return -74;
            if ((p[7] & 1) == board && p[4] == 0) {
                if (t->power || p[5] != 1) return -74;
                t->power = p+16;
                t->length = size-16;
                unsigned found = 0;
                for (unsigned pos = 16; pos < size;) {
                    if (size-pos < 6) return -74;
                    unsigned bytes = p[pos+4] | ((unsigned)p[pos+5] << 8);
                    if (bytes > size-pos-6) return -74;
                    if (p[pos] == '0' && p[pos+1] == '0') {
                        if (!bytes || bytes > RZ_PACKET-64-76 || ++found > 16) return -74;
                    }
                    pos += bytes+6;
                }
                if (!found) return -2;
            } else if ((p[7] & 1) == board && p[4] == 3) {
                /* Signed country records have a different header from power rules. */
                for (unsigned pos = 16; pos < size;) {
                    if (size-pos < 36) return -74;
                    unsigned rules = rf32(p+pos+4);
                    if (rules > (size-pos-36)/32) return -74;
                    unsigned bytes = 36 + 32*rules;
                    if (p[pos] == '0' && p[pos+1] == '0') {
                        if (!rules || rules > 64 || t->domain || p[pos+16] != '0' || p[pos+17] != '0') return -74;
                        t->domain = p+pos;
                        t->domain_size = bytes;
                        break; /* Other countries and the trailing checksum are opaque. */
                    }
                    pos += bytes;
                }
            }
            p += size;
            left -= size;
        }
    }
    return t->power ? 0 : -2;
}
static int confirm_domain(struct rz_station* s, const struct board_tables* t) {
    if (!s->caps.regdb) return 0;
    if (!t->domain) return -2;
    uint8_t* req = s->payload;
    unsigned size = t->domain_size - 16;
    for (unsigned i = 0; i < 80; i++) req[i] = 0;
    req[0] = t->domain[2]; req[1] = t->domain[8];
    rf16(req+4,size); req[8] = '0'; req[9] = '0'; req[12] = t->domain[4];
    for (unsigned i = 0; i < size; i++) req[80+i] = t->domain[16+i];
    int rc = command(s, RESPONSE, REGDB, req, 80+size);
    if (rc) return rc;
    if (s->event_size < 64) return -74;
    unsigned count = rf32(s->event+44);
    if (!count || count > 64 || count > (s->event_size-64)/32) return -74;
    /* The station advertises the same 11 channels to both nl80211 and WM.
     * Reject a board profile if it cannot authorize that entire subset. */
    for (unsigned ch = 1; ch <= 11; ch++) {
        unsigned center = 2407+5*ch;
        bool allowed = false;
        for (unsigned k = 0; k < count; k++) {
            const uint8_t* rule = s->event+64+32*k;
            if (rf32(rule) > center-10 || rf32(rule+4) < center+10) continue;
            if (rf32(rule+8) < 20 || rf32(rule+16)) return -95;
            allowed = true;
        }
        if (!allowed) return -95;
    }
    return 0;
}
static int configure_board(struct rz_station* s, const uint8_t* ram, unsigned bytes) {
    /* Read the eFuse block at 0x550. Byte 0x55b selects the package variant. */
    const uint8_t query[24] = {0x50,5};
    int rc = command(s, QUERY, EFUSE, query, sizeof(query));
    if (rc) return rc;
    if (s->event_size < 60 || rf32(s->event+36) != 0x550 ||
        !rf32(s->event+40) || s->event[55] == 0xff) return -74;
    unsigned board = s->event[55] & 1;
    struct board_tables t;
    rc = board_tables(ram,bytes,board,&t);
    if (rc) return rc;
    rc = confirm_domain(s,&t);
    if (rc) return rc;
    for (unsigned pos = 0; pos < t.length;) {
        const uint8_t* p = t.power+pos;
        unsigned n = p[4] | ((unsigned)p[5] << 8);
        pos += 6+n;
        if (p[0] != '0' || p[1] != '0') continue;
        uint8_t* req = s->payload;
        for (unsigned i = 0; i < 76; i++) req[i] = 0;
        req[0] = 1; rf16(req+2,n+76); req[5] = 1; req[7] = s->caps.clc_ack;
        for (unsigned i = 0; i < 4; i++) req[8+i] = p[i];
        for (unsigned i = 0; i < n; i++) req[76+i] = p[6+i];
        rc = command(s, s->caps.clc_ack ? RESPONSE : LEGACY, CLC, req, n+76);
        if (rc) return rc;
        if (s->caps.clc_ack) {
            if (s->event_size < 45) return -74;
            unsigned len = s->event[42] | ((unsigned)s->event[43] << 8);
            if (len < 5 || len > s->event_size-40) return -74;
        }
    }
    return 0;
}
static int rate_limits(struct rz_station* s) {
    /* Supplemental ceiling in half-dBm units for all 161 rate slots.
     * Retain the firmware's board-specific limits. No boost or eFuse writes. */
    for (unsigned first = 1; first <= 11; first += 8) {
        unsigned count = first == 1 ? 8 : 3;
        uint8_t* req = s->payload;
        for (unsigned i = 0; i < 44; i++) req[i] = 0;
        req[4] = count; req[5] = 1; req[6] = first+count == 12;
        req[8] = '0'; req[9] = '0';
        for (unsigned i = 0; i < count; i++) {
            uint8_t* entry = req+44+i*162;
            entry[0] = first+i;
            for (unsigned k = 1; k <= 161; k++) entry[k] = 2;
        }
        int rc = command(s, LEGACY, RATE_LIMIT, req, 44+162*count);
        if (rc) return rc;
    }
    return 0;
}

static int device(struct rz_station* s, bool enable) {
    uint8_t data[16] = {[6] = 12, [8] = enable};
    for (unsigned i = 0; i < 6; i++) data[10+i] = s->caps.address[i];
    return command(s, UNIFIED, DEVICE, data, sizeof(data));
}
/* Rates in 500 kbit/s units. Bits 0..3 are DSSS/CCK, 4..11 are OFDM.
 * Only publish a complete profile after checking every mandatory rate. */
int rz_rate_profile(struct rz_profile* out, unsigned interval, unsigned caps, int signal,
                       const uint8_t* ies, unsigned n, const uint8_t* beacon, unsigned bn) {
    if (!out || !interval || interval>65535 || !ies || (bn && !beacon)) return -22;
    static const uint8_t units[]={2,4,11,22,12,18,24,36,48,72,96,108};
    static const uint8_t hardware[]={0,1,2,3,75,79,74,78,73,77,72,76};
    struct rz_profile p={.interval=interval,.dtim=1,.short_slot=!!(caps&1024)};
    p.rcpi = signal < -110 ? 0 : signal > 0 ? 220 : 2*(signal+110);
    unsigned seen=0;
    for (unsigned i=0;i<n;) {
        if (n-i<2 || ies[i+1]>n-i-2) return -74;
        unsigned tag=ies[i], len=ies[i+1];
        i+=2;
        if (tag==1 || tag==50) {
            unsigned bit=tag==1 ? 1 : 2;
            if (!len || (tag==1 && len>8) || (seen&bit)) return -74;
            seen|=bit;
            for (unsigned j=0;j<len;j++) {
                uint8_t rate=ies[i+j];
                unsigned k=0;
                while (k<12 && units[k]!=(rate&127)) k++;
                if (k==12) {
                    if (rate&128) return -95;
                    continue;
                }
                p.supported|=1U<<k;
                if (rate&128) p.basic|=1U<<k;
            }
        }
        i+=len;
    }
    if (!(seen&1) || !p.basic) return -95;
    for (unsigned i=0;i<bn;) {
        if (bn-i<2 || beacon[i+1]>bn-i-2) return -74;
        unsigned len=beacon[i+1];
        if (beacon[i]==5) {
            if (len<4 || !beacon[i+3] || beacon[i+2]>=beacon[i+3]) return -74;
            p.dtim=beacon[i+3];
            break;
        }
        i+=2+len;
    }
    unsigned lowest=255;
    for (unsigned i=0;i<12;i++)
        if ((p.basic&(1U<<i)) && units[i]<lowest) {
            lowest=units[i];
            p.rate=hardware[i];
        }
    p.phy=((p.supported&15) ? 1 : 0) | ((p.supported>>4) ? 2 : 0);
    *out=p;
    return 0;
}
int rz_station_profile(struct rz_station* s, unsigned interval, unsigned caps, int signal,
                       const uint8_t* ies, unsigned n, const uint8_t* beacon, unsigned bn) {
    if (!s || !s->enabled) return -19;
    if (s->joined) return -16;
    int rc=rz_rate_profile(&s->profile,interval,caps,signal,ies,n,beacon,bn);
    if (!rc) s->q->link->basic_rate=s->profile.rate;
    return rc;
}

static int set_rlm(struct rz_station* s) {
    unsigned ch=rz_channel(s->frequency);
    if (!ch || ch>11) return -95;
    uint8_t data[20] = {[4]=2,[6]=16,[8]=ch,[9]=ch,[12]=s->caps.streams,
                        [13]=(1U<<s->caps.streams)-1,[14]=s->profile.short_slot};
    return command(s,UNIFIED,BASIC,data,sizeof(data));
}
static int bss(struct rz_station* s, const uint8_t* addr, bool enable) {
    /* One station on OMAC 0. Use WCID 0 for broadcast and WCID 1 for the AP. */
    uint8_t data[36] = {[6] = 32, [8] = enable, [12] = 1, [14] = 1,
        [16] = !addr, [26] = 100, [28] = 1, [29] = 6, [30] = addr ? 1 : 0};
    if (addr) {
        for (unsigned i = 0; i < 6; i++) data[18+i] = addr[i];
        rf16(data+26,s->profile.interval);
        data[28]=s->profile.dtim;
        data[29]=s->profile.phy<<1;
        data[32]=s->profile.phy;
    }
    return command(s, UNIFIED, BASIC, data, sizeof(data));
}
static int peer(struct rz_station* s, const uint8_t* addr, uint16_t aid, bool connect) {
    /* Slot 0 handles broadcast and pre-association traffic. Slot 1 is the
     * associated AP. The firmware must deliver unmodified 802.11 frames
     * for the Nexus CCMP and management frame handlers. */
    uint8_t slot = addr ? 1 : 0;
    uint8_t data[108] = {[1] = slot, [2] = 2, [4] = 1, [10] = 20,
        [12] = addr ? 2 : 32, [14] = 1, [16] = connect ? 2 : 0,
        [18] = (uint8_t)aid, [19] = (uint8_t)(aid >> 8), [26] = connect ? 3 : 1,
        [28] = 13, [30] = connect ? 52 : 12, [32] = slot, [33] = 1, [34] = connect ? 3 : 0};
    for (unsigned i = 0; i < 6; i++) data[20+i] = addr ? addr[i] : 255;
    if (!connect) return command(s,UNIFIED,PEER,data,40);
    uint8_t* generic = data+40;
    generic[2] = 20;
    for (unsigned i = 0; i < 6; i++) generic[4+i] = data[20+i];
    generic[10] = addr ? 0 : 14;
    rf16(generic+16,aid);
    uint8_t* rx = data+60;
    rx[0] = 1; rx[2] = 12;
    rx[5] = rx[6] = rx[7] = 1;
    uint8_t* trans = data+72;
    trans[0] = 6; trans[2] = 8;
    trans[4] = trans[6] = 1;
    if (!addr) return command(s,UNIFIED,PEER,data,80);
    /* Two station TLVs after the WTBL container. The firmware leaves
     * two reserved bits between its CCK and OFDM rate masks. */
    data[2]=4;
    data[80]=0x15; data[82]=12;
    rf16(data+84,s->profile.basic);
    data[86]=s->profile.phy; data[89]=s->profile.rcpi;
    data[92]=1; data[94]=16;
    unsigned rates=s->profile.supported;
    rf16(data+96,(rates&15)|((rates&0xff0)<<2));
    return command(s,UNIFIED,PEER,data,sizeof(data));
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
    if (!addr) {
        s->aid=0;
        for (unsigned i=0;i<6;i++) s->peer[i]=0;
        s->profile=(struct rz_profile){0};
        s->q->link->basic_rate=0;
        return 0;
    }
    if (!s->profile.basic) return -22;
    int rc = bss(s, addr, true);
    if (rc) return rc;
    rc = set_rlm(s);
    if (!rc) rc = peer(s, addr, aid, true);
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
    if (s->enabled) {
        s->q->link->legacy_2g = false;
        peer(s, NULL, 0, false);
        bss(s, NULL, false);
    }
    device(s, false);
    const uint8_t off[4] = {0};
    command(s, EXTENDED, MAC_ENABLE, off, sizeof(off));
    s->enabled = s->powered = s->joined = false;
}
int rz_station_start(struct rz_station* s, struct rz_transport* q, const struct rz_caps* caps,
                     const uint8_t* ram, unsigned bytes) {
    if (!s || !q || !q->link || !q->running || q->failed || !caps || !(caps->bands & 1) ||
        !caps->streams || caps->streams > 2) return -22;
    if (s->powered) return -16;
    s->profile=(struct rz_profile){0};
    q->link->basic_rate=0;
    s->q = q;
    s->caps = *caps;
    const uint8_t efuse[4] = {0,1}, on[4] = {1};
    int rc = configure_board(s,ram,bytes);
    if (rc) return rc;
    rc = command(s, EXTENDED, EEPROM, efuse, sizeof(efuse));
    if (rc) return rc;
    rc = command(s, EXTENDED, MAC_ENABLE, on, sizeof(on));
    if (rc) return rc;
    s->powered = true;
    /* Conservative station subset. Leave the board's eFuse power limits intact. */
    uint8_t domain[12 + 11*8] = {'0','0',0,0,1,1,1,0,11};
    for (unsigned i = 0; i < 11; i++) domain[12 + 8*i] = (uint8_t)(i + 1);
    rc = command(s, LEGACY, DOMAIN, domain, sizeof(domain));
    if (!rc) rc = channel(s, 2412, false, true);
    if (!rc) rc = rate_limits(s);
    if (!rc) rc = device(s, true);
    if (!rc) rc = bss(s, NULL, true);
    if (!rc) { s->enabled = true; rc = peer(s,NULL,0,true); }
    if (!rc) rc = rz_station_filter(s,false);
    if (!rc) q->link->legacy_2g = true;
    if (rc) rz_station_down(s);
    return rc;
}
