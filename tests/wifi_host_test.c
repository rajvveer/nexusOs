/* The kernel's 802.11 layer (arch/x86_64/wifi.c with the RZ616 data path, unchanged) on the build PC, without a VM. This file
 * is the kernel around it - memory, clock, interfaces, and a hostapd of a few lines - and uses its own virtual medium: a
 * station (phy0), an access point (phy1) and somebody in radio range (phy2, who hears and sends everything).
 *   1. what has to work: an open and a protected network, both directions, a new key;
 *   2. what somebody in range must not get: a part of a frame taken for a frame (CVE-2020-26142), packet numbers that start
 *      over or old frames taken again because the same key is installed twice (CVE-2017-13077), data in clear between two keys;
 *   3. random frames, half of them correctly encrypted, in random states. Every line runs twice, with other old bytes in the
 *      buffers of the driver: a parser that reads behind the end of a frame makes the two runs different.
 * Received frames and queued ones end where an inaccessible page begins. The clock is a counter, every run is the same. */
#ifndef NEXUS_HOST_TEST
#define NEXUS_HOST_TEST 1
#endif
#include "../arch/x86_64/wifi.c"
#undef NULL
#include <stdio.h>
#include <stdlib.h>
__declspec(dllimport) void* VirtualAlloc(void* address, size_t bytes, uint32_t type, uint32_t protection);
__declspec(dllimport) int VirtualFree(void* address, size_t bytes, uint32_t type);
#include "host_places.h"

static unsigned failures, blocks; static uint64_t now_ns; static uint8_t old_value;   /* what is in memory before the driver writes there */
#define CHECK(t, ...) do { if (!(t)) { printf("WIFI HOST FAIL line=%d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

/* ---------- the kernel around it ---------- */
unsigned packet_socket_count = 1;
uint64_t native_clock_ns(void) { return now_ns; }
void native_network_kick(void) {}
static uint8_t* guarded(unsigned size) {                                    /* ends at a page that is not there, and the address is not used again */
    size_t room = (size + 4095U) & ~4095U; uint8_t* p = VirtualAlloc(NULL, room + 4096, 0x2000, 1);
    if (!p || !VirtualAlloc(p, room, 0x1000, 4)) { printf("WIFI HOST: no memory\n"); exit(2); }
    return p + room - size;
}
static void unguard(void* object, unsigned size) { size_t room = (size + 4095U) & ~4095U; VirtualFree((uint8_t*)object + size - room, room, 0x4000); }
void* net_alloc(unsigned size) { unsigned room = (size + 7U) & ~7U; uint8_t* p = guarded(room); memset(p + size, old_value, room - size); blocks++; return p; }
void net_free(void* object, unsigned size) { if (object) { blocks--; unguard(object, (size + 7U) & ~7U); } }
uint64_t arena_alloc(uint64_t bytes) { blocks++; return (uint64_t)calloc(1, bytes); }
static uint64_t low_memory;                                                 /* below 4 GiB, for the one adapter there is at a time */
uint64_t dma32_alloc(uint64_t bytes) {
    for (uint64_t a = 0x20000000; !low_memory && a < 0xF0000000U; a += 0x1000000) low_memory = (uint64_t)VirtualAlloc((void*)a, bytes, 0x3000, 4);
    if (!low_memory) return 0;
    blocks++; memset((void*)low_memory, 0, bytes); return low_memory;
}
void arena_free(uint64_t address, uint64_t bytes) { (void)bytes; blocks--; if (address != low_memory) free((void*)address); }
int sysfs_add(const char* path, unsigned type, unsigned id, const char* target) { (void)path; (void)type; (void)id; (void)target; return -1; }
int sysfs_add_wifi(const char* path, unsigned subid, unsigned phy) { (void)path; (void)subid; (void)phy; return -1; }
uint64_t mc_next_event(uint64_t now) { (void)now; return ~0ULL; }
void netproc_conf_defaults(struct netdev* dev) { (void)dev; }
void rtnl_notify_link(struct netdev* dev, uint16_t type) { (void)dev; (void)type; }
void netdev_set_carrier(struct netdev* dev, bool carrier) { dev->carrier = carrier; }
int netdev_name_template(const char* name, const char* fallback, char out[IFNAMSIZ]) { static unsigned serial; (void)name; (void)fallback; snprintf(out, IFNAMSIZ, "wlan%u", serial++ % 1000); return 0; }
struct netdev* netdev_create(const char* name, uint16_t type, const struct netdev_ops* ops, void* priv) {
    struct netdev* d = calloc(1, sizeof(*d)); blocks++; snprintf(d->name, sizeof(d->name), "%s", name); d->type = type; d->ops = ops; d->priv = priv; d->flags = IFF_UP; return d;
}
int netdev_unregister(struct netdev* dev) { blocks--; free(dev); return 0; }

/* ---------- what came out: a log as a number, the last frame in the air, the last data frame of each interface ---------- */
static uint64_t log_sum, log_events, trail[20000]; static unsigned trail_at; static bool second, differs; static uint8_t last_frame[WIFI_FRAME_MAX]; static unsigned last_length;
static void note(unsigned kind, const void* data, unsigned n) {
    const uint8_t* b = data; log_events++; log_sum = (log_sum ^ kind ^ (uint64_t)n << 32) * 0x100000001B3ULL; for (unsigned i = 0; i < n; i++) log_sum = (log_sum ^ b[i]) * 0x100000001B3ULL;
    if (trail_at >= sizeof(trail) / 8) return;
    if (!second) trail[trail_at] = log_sum;
    else if (trail[trail_at] != log_sum && !differs) {                      /* the first difference between the two runs */
        differs = true; printf("WIFI HOST: event %u (kind 0x%x, %u bytes) is another one; the last frame sent, %u bytes:", trail_at, kind, n, last_length); for (unsigned i = 0; i < last_length && i < 80; i++) printf(" %02x", last_frame[i]); printf("\n");
    }
    trail_at++;
}
static struct { uint8_t data[WIFI_FRAME_MAX]; unsigned length, count; } got[2], heard; static unsigned delivered;
static struct wifi_vif* vif(unsigned i) { return wifi_radios[i]->vif; }
bool netdev_receive(struct netdev* dev, const void* data, unsigned length) {
    note(1, data, length);
    for (unsigned i = 0; i < 2; i++) if (wifi_radios[i] && dev == vif(i)->dev) { memcpy(got[i].data, data, length); got[i].length = length; got[i].count++; delivered++; }
    return true;
}
void packet_tap(struct netdev* dev, const uint8_t* frame, unsigned length, uint8_t pkttype, uint16_t protocol, bool outgoing) {
    (void)dev; (void)pkttype; (void)protocol; (void)outgoing; if ((frame[13] & 0x0C) != 0x08) return;   /* data frames are looked at */
    memcpy(heard.data, frame + 13, length - 13); heard.length = length - 13; heard.count++;
}
void nl80211_event_frame(struct wifi_vif* v, uint8_t cmd, const uint8_t* frame, unsigned length, unsigned freq, int signal) { (void)v; (void)signal; note(0x100U + cmd + (freq << 16), frame, length); }
void nl80211_event_timeout(struct wifi_vif* v, uint8_t cmd, const uint8_t* addr) { (void)v; note(0x200U + cmd, addr, 6); }
void nl80211_event_tx_status(struct wifi_vif* v, uint64_t cookie, const uint8_t* frame, unsigned length, bool acked) { (void)v; (void)cookie; note(0x300U + acked, frame, length); }
void nl80211_event_scan(struct wifi_vif* v, uint8_t cmd) { note(0x400U + cmd, &v->iftype, 4); }
void nl80211_event_station(struct wifi_vif* v, uint8_t cmd, const uint8_t* addr) { (void)v; note(0x500U + cmd, addr, 6); }
void nl80211_event_unexpected(struct wifi_vif* v, const uint8_t* addr) { (void)v; note(0x600U, addr, 6); }
void nl80211_event_cqm(struct wifi_vif* v, bool low, int signal) { (void)v; note(0x700U + low, &signal, 4); }
void nl80211_event_iface(struct wifi_vif* v, uint8_t cmd) { note(0x800U + cmd, &v->iftype, 4); }
/* hostapd: answers authentication and association requests of an open system */
static struct { uint8_t data[256]; unsigned length; } asked[32]; static unsigned asked_count;
bool nl80211_deliver_mgmt(struct wifi_vif* v, const uint8_t* frame, unsigned length, unsigned freq, int signal) {
    (void)freq; (void)signal; note(0x900U, frame, length);
    if (v->iftype == NL80211_IFTYPE_AP && length <= 256 && asked_count < 32) { memcpy(asked[asked_count].data, frame, length); asked[asked_count++].length = length; }
    return true;
}
static void hostapd(void) {
    struct wifi_vif* v = vif(1);
    for (unsigned i = 0; i < asked_count; i++) {
        const uint8_t* f = asked[i].data; unsigned n = asked[i].length, subtype = f[0] >> 4; uint8_t r[30] = {0};
        memcpy(r + 4, f + 10, 6); memcpy(r + 10, v->dev->addr, 6); memcpy(r + 16, v->dev->addr, 6);
        if (subtype == 11 && n >= 30 && f[26] == 1) { r[0] = 0xB0; r[26] = 2; wifi_tx_mgmt(v, r, 30, 0, false, NULL); }
        else if (subtype == 0 && n >= 28) {
            struct wifi_station* s = wifi_station_add(v, f + 10); if (!s) continue;
            s->flags = STA_BIT(NL80211_STA_FLAG_AUTHENTICATED) | STA_BIT(NL80211_STA_FLAG_ASSOCIATED) | STA_BIT(NL80211_STA_FLAG_MFP);
            r[0] = 0x10; r[24] = 0x11; r[28] = 1; r[29] = 0xC0; wifi_tx_mgmt(v, r, 30, 0, false, NULL);
        }
    }
    asked_count = 0;
}
static void run(unsigned ms) { for (unsigned i = 0; i < ms; i++) { now_ns += 1000000; wifi_poll(now_ns); if (wifi_radios[1]) hostapd(); } }

/* ---------- a network of two and a listener ---------- */
static const uint8_t pair_key[2][16] = {{0x11, 0x22, 0x33}, {0x44, 0x55, 0x66}}, cast_key[2][16] = {{0x77, 0x88}, {0x99, 0xAA}};
static const uint8_t *station_address, *point_address;
static void keys(unsigned i, unsigned which) {                              /* what wpa_supplicant (0) or hostapd (1) installs after the handshake */
    struct wifi_vif* v = vif(i); static const uint8_t start[6] = {0};
    CHECK(!wifi_set_key(v, i ? station_address : point_address, 0, WIFI_CIPHER_CCMP, pair_key[which], 16, start, 6, true), "pairwise key");
    CHECK(!wifi_set_key(v, NULL, 1, WIFI_CIPHER_CCMP, cast_key[which], 16, start, 6, false), "group key"); if (i) v->default_key = 1;
}
static void network(bool with_keys, bool adapter) {
    CHECK(!wifi_sim_command(adapter ? "add-rz616 1" : "add 1") && !wifi_sim_command("add 2"), "three radios"); struct wifi_vif *sta = vif(0), *ap = vif(1);
    station_address = sta->dev->addr; point_address = ap->dev->addr; heard.count = got[0].count = got[1].count = asked_count = 0;
    CHECK(!wifi_set_iftype(vif(2), NL80211_IFTYPE_MONITOR) && !wifi_set_iftype(ap, NL80211_IFTYPE_AP), "interface types");
    static const uint8_t rates[] = {1, 8, 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24, 3, 1, 1}, more_rates[] = {50, 4, 0x30, 0x48, 0x60, 0x6C};
    uint8_t head[41 + sizeof(rates)] = {0x80}; memset(head + 4, 255, 6); memcpy(head + 10, point_address, 6); memcpy(head + 16, point_address, 6); head[32] = 100; head[34] = with_keys ? 0x11 : 0x01; head[37] = 3; memcpy(head + 38, "Net", 3); memcpy(head + 41, rates, sizeof(rates));
    CHECK(!wifi_start_ap(ap, head, sizeof(head), more_rates, sizeof(more_rates), 100, 2, (const uint8_t*)"Net", 3, false, with_keys, 2412), "access point"); run(250);
    CHECK(!wifi_authenticate(sta, point_address, 2412, (const uint8_t*)"Net", 3, 0, NULL, 0, NULL, 0), "authenticate"); run(5);
    CHECK(sta->sme == WIFI_AUTHENTICATED && !wifi_associate(sta, point_address, 2412, (const uint8_t*)"Net", 3, NULL, 0, NULL, true, 0x888E, false, true), "associate"); run(5);
    CHECK(sta->sme == WIFI_ASSOCIATED && wifi_station_find(ap, station_address), "associated: %d", sta->sme);
    if (with_keys) { keys(0, 0); keys(1, 0); }
    wifi_set_authorized(sta, point_address, true); wifi_set_authorized(ap, station_address, true);
}
static void end_network(void) {
    for (unsigned i = 3; i--;) wifi_radio_unregister(wifi_radios[i]);
    wifi_rx_flush(); CHECK(!blocks, "%u blocks of memory left", blocks);
}
/* A packet of one side to `to` over the interface; whether it was in the air and arrived at the other side. */
static unsigned serial;
static unsigned packet(uint8_t* p, const uint8_t* to, const uint8_t* from, unsigned proto) { memset(p, 0, 100); memcpy(p, to, 6); memcpy(p + 6, from, 6); p[12] = (uint8_t)(proto >> 8); p[13] = (uint8_t)proto; serial++; memcpy(p + 14, &serial, 4); return 100; }
static bool talk(unsigned from, bool everybody, unsigned proto, bool* in_the_air) {
    uint8_t p[100]; unsigned n = packet(p, everybody ? bcast : from ? station_address : point_address, from ? point_address : station_address, proto), before = got[1 - from].count, air = heard.count;
    wlan_xmit(vif(from)->dev, p, n); run(2); *in_the_air = heard.count != air;
    return got[1 - from].count == before + 1 && got[1 - from].length == n && !memcmp(got[1 - from].data, p, n);
}
static bool works(unsigned from, bool everybody, unsigned proto) { bool air; return talk(from, everybody, proto, &air); }
static bool silent(unsigned from, bool everybody) { bool air, arrived = talk(from, everybody, 0x0800, &air); return !air && !arrived; }
static void anybody_sends(const uint8_t* frame, unsigned length) { memcpy(last_frame, frame, length); last_length = length; uint8_t* f = guarded(length); memcpy(f, frame, length); wifi_radios[2]->ops->tx(wifi_radios[2], f, length, 0); unguard(f, length); run(1); }
/* The side `from` sends a data frame with these control bits and this fragment number, encrypted with its key. */
static bool part_arrives(unsigned from, bool everybody, unsigned control, unsigned number, bool encrypted) {
    uint8_t p[100]; unsigned n = packet(p, everybody ? bcast : from ? station_address : point_address, from ? point_address : station_address, 0x0800), before = got[1 - from].count; struct wifi_vif* v = vif(from);
    n = from ? data_frame(v, p, n, p, p + 6, p + 6, false) : data_frame(v, p, n, v->bssid, p + 6, p, true); tx_buffer[1] |= (uint8_t)control; tx_buffer[22] = (uint8_t)number;
    if (encrypted) n = pkt_protect(everybody ? &v->gtk_tx[1] : from ? &wifi_station_find(v, station_address)->ptk : &v->ap.ptk, tx_buffer, n);
    anybody_sends(tx_buffer, n); return got[1 - from].count != before;
}
static uint64_t number_of(const uint8_t* f) { return read_pn_header(f + hdr_len(f)); }
static bool encrypted_frame(void) { return (heard.data[1] & 0x40) != 0; }

static void cases(bool adapter) {
    static uint8_t old[2][WIFI_FRAME_MAX]; unsigned old_length[2]; bool air;
    network(false, adapter);                                                /* an open network: data in clear is what it has */
    CHECK(works(0, false, 0x0800) && !encrypted_frame() && works(1, false, 0x0800) && works(1, true, 0x0806), "open network");
    CHECK(part_arrives(1, false, 0, 0, false) && !part_arrives(1, false, 4, 0, false) && !part_arrives(1, false, 0, 1, false) && !part_arrives(0, false, 4, 0, false), "open network: a part of a frame is not a frame");
    end_network(); network(true, adapter);
    for (unsigned from = 0; from < 2; from++) CHECK(works(from, false, 0x0800) && encrypted_frame(), "protected network, from %u", from);
    CHECK(works(1, true, 0x0806) && encrypted_frame(), "protected network, to everybody");
    CHECK(works(0, false, 0x888E) && encrypted_frame(), "the control port uses the key as well");
    for (unsigned from = 0; from < 2; from++) {
        CHECK(part_arrives(from, false, 0, 0, true), "a whole frame, from %u", from);
        CHECK(!part_arrives(from, false, 4, 0, true) && !part_arrives(from, false, 0, 1, true) && !part_arrives(from, false, 4, 3, true), "a correctly encrypted part of a frame is not a frame, from %u", from);
        CHECK(!part_arrives(from, false, 0, 0, false), "a frame in clear is not taken, from %u", from);
    }
    CHECK(part_arrives(1, true, 0, 0, true) && !part_arrives(1, true, 4, 0, true) && !part_arrives(1, true, 0, 2, true) && !part_arrives(1, true, 0, 0, false), "the same for frames to everybody");
    for (unsigned from = 0; from < 2; from++) {                             /* a message of the handshake is repeated: the same keys are installed again */
        CHECK(works(from, false, 0x0800), "before"); uint64_t before = number_of(heard.data); memcpy(old[0], heard.data, old_length[0] = heard.length);
        if (from) { CHECK(works(1, true, 0x0800), "before, to everybody"); memcpy(old[1], heard.data, old_length[1] = heard.length); }
        keys(0, 0); keys(1, 0); unsigned count = got[1 - from].count;
        anybody_sends(old[0], old_length[0]); if (from) anybody_sends(old[1], old_length[1]);
        CHECK(got[1 - from].count == count, "the same key again, from %u: %u old frames are taken once more", from, got[1 - from].count - count);
        CHECK(works(from, false, 0x0800) && number_of(heard.data) > before, "the same key again, from %u: packet number %llu after %llu", from, (unsigned long long)number_of(heard.data), (unsigned long long)before);
    }
    keys(0, 1); keys(1, 1); CHECK(works(0, false, 0x0800) && number_of(heard.data) == 1 && works(1, false, 0x0800) && works(1, true, 0x0800), "new keys");
    unsigned count = got[0].count; anybody_sends(old[0], old_length[0]); anybody_sends(old[1], old_length[1]); CHECK(got[0].count == count, "frames of the keys before");
    wifi_del_key(vif(0), point_address, 0, true); CHECK(silent(0, false), "the station has no key at the moment: nothing goes out in clear");
    CHECK(!part_arrives(1, false, 0, 0, false) && !part_arrives(1, true, 0, 0, false), "nor is anything in clear taken");
    wifi_del_key(vif(1), station_address, 0, true); CHECK(silent(1, false) && !part_arrives(0, false, 0, 0, false), "the same for the access point");
    CHECK(talk(0, false, 0x888E, &air) && !encrypted_frame() && works(1, false, 0x888E), "the next handshake can run");
    wifi_del_key(vif(1), NULL, 1, false); CHECK(silent(1, true), "without a group key nothing goes to everybody in clear");
    keys(0, 0); keys(1, 0); CHECK(works(0, false, 0x0800) && works(1, false, 0x0800) && works(1, true, 0x0800), "and works again");
    CHECK(wifi_set_key(vif(0), NULL, 0, WIFI_CIPHER_CCMP, pair_key[1], 16, NULL, 0, true) && wifi_set_key(vif(1), NULL, 0, WIFI_CIPHER_CCMP, pair_key[1], 16, NULL, 0, true), "a pairwise key of nobody");
    CHECK(!wifi_deauthenticate(vif(0), point_address, 3, false, true), "leave"); end_network();
    network(false, adapter); CHECK(works(0, false, 0x0800) && works(1, false, 0x0800), "an open network after a protected one"); end_network();
}

/* ---------- random frames ---------- */
static uint32_t state; static uint32_t chance(uint32_t n) { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state % n; }
static unsigned elements(uint8_t* p, unsigned room) {                       /* information elements, some with a wrong length */
    static const uint8_t ids[] = {0, 1, 3, 5, 7, 37, 45, 48, 50, 54, 61, 76, 191, 221, 244, 255}; unsigned n = 0;
    while (n + 2 < room && chance(8)) { unsigned size = chance(6) ? chance(34) : chance(256); p[n] = ids[chance(16)]; p[n + 1] = (uint8_t)size; n += 2; for (unsigned i = 0; i < size && n < room; i++) p[n++] = (uint8_t)chance(256); }
    return n;
}
static void random_frame(void) {
    static uint8_t f[WIFI_FRAME_MAX + 64]; const uint8_t *sides[2] = {station_address, point_address}, stranger[6] = {2, 9, 9, 9, 9, (uint8_t)chance(4)}; bool to_station = chance(2), data = !chance(3); unsigned n;
    memset(f, 0, 32); memcpy(f + 4, !chance(5) ? bcast : sides[!to_station], 6); memcpy(f + 10, !chance(8) ? stranger : sides[to_station], 6); memcpy(f + 16, !chance(8) ? stranger : point_address, 6); f[22] = (uint8_t)(chance(16) << 4); f[23] = (uint8_t)chance(256);
    if (data) {
        f[0] = chance(3) ? 0x08 : 0x88; f[1] = chance(12) ? to_station ? 2 : 1 : (uint8_t)chance(4); n = hdr_len(f); if (!chance(6)) memcpy(f + 16, chance(2) ? stranger : bcast, 6);
        memcpy(f + n, rfc1042, 6); if (!chance(8)) f[n + chance(6)] ^= 1; f[n + 6] = chance(4) ? 8 : 0x88; f[n + 7] = f[n + 6] == 8 ? 0 : 0x8E; n += 8;
        unsigned body = chance(5) ? chance(80) : chance(1500); for (unsigned i = 0; i < body; i++) f[n++] = (uint8_t)chance(256);
    } else {
        static const uint8_t kinds[] = {0, 1, 2, 3, 4, 5, 8, 8, 10, 11, 12, 13, 13, 6}; f[0] = (uint8_t)(kinds[chance(14)] << 4); n = 24;
        if (f[0] == 0xD0) { f[n++] = (uint8_t)chance(24); f[n++] = (uint8_t)chance(8); } else for (unsigned i = 0; i < (f[0] == 0x80 || f[0] == 0x50 ? 12U : 6U); i++) f[n++] = chance(3) ? (uint8_t)(i == 2 ? 1 + chance(2) : 0) : (uint8_t)chance(256);
        n += elements(f + n, chance(12) ? 400 : 2000);
    }
    struct wifi_vif* v = vif(to_station); bool everybody = group_addr(f + 4);   /* the sender's keys: a device that has them can be bad as well */
    struct wifi_station* peer = to_station ? wifi_station_find(v, station_address) : v->ap.used ? &v->ap : NULL; struct wifi_key* key = everybody ? &v->gtk_tx[1] : peer ? &peer->ptk : NULL;
    if (!chance(20)) f[1] |= 4;
    if (!chance(20)) f[22] |= (uint8_t)chance(16);
    if (chance(2) && key && key->set && (data || !everybody) && n + 32 < sizeof(f)) n = pkt_protect(key, f, n); else if (!chance(4)) f[1] |= 0x40;
    if (n > WIFI_FRAME_MAX) n = WIFI_FRAME_MAX;
    if (!chance(4)) { unsigned rest = chance(3) ? chance(n + 1) : chance(70); if (rest < n) n = rest; }   /* cut off */
    if (!chance(6)) for (unsigned i = 1 + chance(4); i--;) if (n) f[chance(n)] = (uint8_t)chance(256);
    if (n) { note(0xA00U, f, 0); anybody_sends(f, n); }
}
static void old_bytes(uint8_t value) { old_value = value; memset(rx_buffer, value, sizeof(rx_buffer)); memset(eth_buffer, value, sizeof(eth_buffer)); memset(bip_buffer, value, sizeof(bip_buffer)); memset(tx_buffer, value, sizeof(tx_buffer)); memset(monitor_buf, value, sizeof(monitor_buf)); }
static uint32_t this_line;
static uint64_t line(uint32_t seed, uint8_t value) {
    this_line = seed; state = seed * 2654435761U | 1; now_ns = 1000000000ULL; log_sum = 14695981039346656037ULL; next_cookie = 1; sim_serial = serial = 0; bool with_keys = chance(3) != 0, adapter = chance(2); network(with_keys, adapter);
    for (unsigned step = 0; step < 120; step++) {
        old_bytes(value); random_frame(); struct wifi_vif* v = vif(0);
        if (chance(10)) continue;
        switch (chance(9)) {
        case 0: if (v->sme == WIFI_ASSOCIATED) keys(0, chance(2)); break;
        case 1: if (wifi_station_find(vif(1), station_address)) keys(1, chance(2)); break;
        case 2: wifi_del_key(v, point_address, 0, true); break;
        case 3: { uint8_t none[1] = {0}; unsigned freq = 2412; wifi_scan_start(v, &freq, 1, NULL, 0, none, 0); break; }
        case 4: wifi_authenticate(v, point_address, 2412, (const uint8_t*)"Net", 3, 0, NULL, 0, NULL, 0); break;
        case 5: wifi_associate(v, point_address, 2412, (const uint8_t*)"Net", 3, NULL, 0, NULL, true, 0x888E, false, chance(2)); break;
        case 6: wifi_set_authorized(v, point_address, chance(3)); wifi_set_authorized(vif(1), station_address, chance(3)); break;
        case 7: { bool air; talk(chance(2), !chance(3), chance(3) ? 0x0800 : 0x888E, &air); break; }
        default: run(chance(400)); break;
        }
    }
    for (unsigned i = 0; i < 2; i++) {                                      /* what the frames left behind */
        struct wifi_vif* v = vif(i); note(0xB00U + v->sme, v->bssid, 6); note(0xB10U, &v->dev->stats, sizeof(v->dev->stats));
        for (unsigned k = 0; k < WIFI_BSS_MAX; k++) { struct wifi_bss* b = &wifi_radios[i]->bss[k]; if (b->used) { note(0xB20U + b->beacon_int + ((unsigned)b->capability << 16), b->ies, b->ies_len); note(0xB30U, b->beacon_ies, b->beacon_ies_len); note(0xB40U, &b->tsf, 8); } }
        for (unsigned k = 0; k < WIFI_STA_MAX; k++) if (v->stations[k].used) note(0xB50U + v->stations[k].flags, v->stations[k].addr, 6);
    }
    for (unsigned i = 3; i--;) wifi_radio_unregister(wifi_radios[i]);
    wifi_rx_flush(); return log_sum;
}
static int32_t crashed(void* pointers) {                                    /* says where in the kernel's source it happened */
    uint32_t code = **(uint32_t**)pointers; if (code != 0xC0000005U && code != 0xC000001DU && code != 0x80000003U) return 0;
    printf("WIFI HOST: exception 0x%x, line %u\n", code, this_line);
    void* trace[40]; print_places(trace, RtlCaptureStackBackTrace(0, 40, trace, NULL)); fflush(stdout); _Exit(4);
}
int main(int argc, char** argv) {
    AddVectoredExceptionHandler(1, crashed); places_folder(argv[0]);
    uint32_t first = argc > 2 ? (uint32_t)atoi(argv[1]) : 1, count = argc > 2 ? (uint32_t)atoi(argv[2]) : 150; now_ns = 1000000000ULL;
    CHECK(wifi_selftest(), "known answers of the ciphers"); cases(false); cases(true);
    printf("WIFI HOST: cases %s\n", failures ? "FAILED" : "PASSED");
    for (uint32_t seed = first; seed < first + count && failures < 20; seed++) {
        unsigned before = failures; second = differs = false; trail_at = 0; uint64_t a = line(seed, 0x00); second = true; trail_at = 0; uint64_t b = line(seed, 0xA5);
        if (a != b) { printf("WIFI HOST FAIL: line %u depends on old bytes in a buffer\n", seed); failures++; }
        if (blocks) { printf("WIFI HOST FAIL: line %u leaves %u blocks of memory\n", seed, blocks); failures++; blocks = 0; }
        if (failures != before) printf("WIFI HOST: line %u\n", seed);
    }
    printf("WIFI HOST %s: %u lines, %llu events, %u data frames delivered\n", failures ? "FAILED" : "PASSED", count, (unsigned long long)log_events, delivered); return failures != 0;
}
