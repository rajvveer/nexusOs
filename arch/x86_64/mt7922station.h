#ifndef NEXUS_MT7922STATION_H
#define NEXUS_MT7922STATION_H
#include "mt7922mac.h"

struct rz_profile {
    uint16_t interval, basic, supported;
    uint8_t dtim, rate, phy, rcpi, short_slot;
};
struct rz_station {
    struct rz_profile profile;
    struct rz_transport* q;
    struct rz_caps caps;
    unsigned sequence, frequency;
    bool powered, enabled, joined, scanning;
    uint8_t peer[6];
    uint16_t aid;
    unsigned event_size;
    uint8_t event[RZ_PACKET], tx[RZ_PACKET], payload[RZ_PACKET-64];
};
int rz_rate_profile(struct rz_profile*, unsigned interval, unsigned capability, int signal_dbm,
                    const uint8_t* ies, unsigned bytes, const uint8_t* beacon, unsigned beacon_bytes);
int rz_station_profile(struct rz_station*, unsigned interval, unsigned capability, int signal_dbm,
                       const uint8_t* ies, unsigned bytes, const uint8_t* beacon, unsigned beacon_bytes);
int rz_station_start(struct rz_station*, struct rz_transport*, const struct rz_caps*, const uint8_t* ram, unsigned bytes);
int rz_station_tune(struct rz_station*, unsigned frequency, bool scanning);
int rz_station_join(struct rz_station*, const uint8_t* bssid, uint16_t aid);
int rz_station_filter(struct rz_station*, bool scanning);
int rz_station_events(struct rz_station*);
void rz_station_down(struct rz_station*);
#endif
